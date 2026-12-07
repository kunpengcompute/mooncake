// transfer_task_test.cpp
#include "transfer_task.h"

#include <glog/logging.h>
#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <cstring>
#include <future>
#include <vector>

#include "client_metric.h"
#include "client_service.h"
#include "pinned_buffer_pool.h"
#include "test_server_helpers.h"
#include "types.h"
#ifdef USE_NOF
#include "nof/spdk_initiator.h"
#endif
#if defined(USE_CUDA) || defined(MOONCAKE_TEST_CUDA_H2D)
#include <cuda_runtime_api.h>
#endif

namespace mooncake {

// Test fixture for TransferTask tests
// TODO: Currently, this test does not cover TransferSubmitter and
// TransferEngine integration. Will add more tests in the future.
class ScopedEnvVar {
   public:
    ScopedEnvVar(const char* name, const char* value) : name_(name) {
        if (const char* old_value = std::getenv(name)) {
            had_old_value_ = true;
            old_value_ = old_value;
        }
        if (value) {
            setenv(name_.c_str(), value, 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

    ~ScopedEnvVar() {
        if (had_old_value_) {
            setenv(name_.c_str(), old_value_.c_str(), 1);
        } else {
            unsetenv(name_.c_str());
        }
    }

   private:
    std::string name_;
    bool had_old_value_ = false;
    std::string old_value_;
};

class TransferTaskTest : public ::testing::Test {
   protected:
    void SetUp() override {
        // Initialize glog for logging
        google::InitGoogleLogging("TransferTaskTest");
        FLAGS_logtostderr = 1;  // Output logs to stderr
        unsetenv("MC_STORE_MEMCPY");
    }

    void TearDown() override {
        unsetenv("MC_STORE_MEMCPY");
        // Cleanup glog
        google::ShutdownGoogleLogging();
    }
};

TEST(TransferIntentTest, UsesStableNamedValues) {
    EXPECT_EQ(static_cast<int>(TransferIntent::kUnspecified),
              transfer_intent_values::kUnspecified);
    EXPECT_EQ(static_cast<int>(TransferIntent::kForegroundGet),
              transfer_intent_values::kForegroundGet);
    EXPECT_EQ(static_cast<int>(TransferIntent::kBackgroundPrefetch),
              transfer_intent_values::kBackgroundPrefetch);
    EXPECT_EQ(static_cast<int>(TransferIntent::kMigration),
              transfer_intent_values::kMigration);
}

TEST(TransferIntentTest, ParsesLegacyIntegerValues) {
    EXPECT_EQ(TransferIntentFromInt(0), TransferIntent::kUnspecified);
    EXPECT_EQ(TransferIntentFromInt(1), TransferIntent::kForegroundGet);
    EXPECT_EQ(TransferIntentFromInt(2), TransferIntent::kBackgroundPrefetch);
    EXPECT_EQ(TransferIntentFromInt(3), TransferIntent::kMigration);
    EXPECT_FALSE(TransferIntentFromInt(-1).has_value());
    EXPECT_FALSE(TransferIntentFromInt(4).has_value());
}

TEST(TransferScatterApiTest, SubmitterOwnsScatterOperation) {
    using ScatterRanges = std::vector<TransferEngine::ScatterTransferRange>;
    static_assert(std::is_same_v<
                  decltype(std::declval<TransferSubmitter&>().submitScatter(
                      std::declval<const ScatterRanges&>())),
                  TransferEngine::ScatterTransferOperation>);
    static_assert(
        std::is_same_v<
            decltype(std::declval<TransferSubmitter&>().submitNativeScatter(
                std::declval<const ScatterRanges&>(),
                TransferIntent::kForegroundGet)),
            StoreScatterTransferOperation>);
}

// Test MemcpyOperationState functionality
TEST_F(TransferTaskTest, MemcpyOperationState) {
    auto state = std::make_shared<MemcpyOperationState>();

    // Initially not completed
    EXPECT_FALSE(state->is_completed());
    EXPECT_EQ(state->get_strategy(), TransferStrategy::LOCAL_MEMCPY);

    // Set completed with success
    state->set_completed(ErrorCode::OK);
    EXPECT_TRUE(state->is_completed());
    EXPECT_EQ(state->get_result(), ErrorCode::OK);
}

// Test MemcpyWorkerPool basic functionality
TEST_F(TransferTaskTest, MemcpyWorkerPoolBasic) {
    MemcpyWorkerPool pool;

    const size_t data_size = 512;
    std::vector<char> src_data(data_size, 'X');
    std::vector<char> dest_data(data_size, 'Y');

    auto state = std::make_shared<MemcpyOperationState>();

    // Create memcpy operations
    std::vector<MemcpyOperation> operations;
    operations.emplace_back(dest_data.data(), src_data.data(), data_size);

    // Create and submit task
    MemcpyTask task(std::move(operations), state);
    pool.submitTask(std::move(task));

    // Wait for completion
    state->wait_for_completion();

    // Verify completion and result
    EXPECT_TRUE(state->is_completed());
    EXPECT_EQ(state->get_result(), ErrorCode::OK);

    // Verify data was copied correctly
    for (size_t i = 0; i < data_size; ++i) {
        EXPECT_EQ(dest_data[i], 'X');
    }
}

TEST_F(TransferTaskTest, NofFutureDrainsDuringExceptionUnwinding) {
    static_assert(std::is_nothrow_move_constructible_v<TransferFuture>);
    static_assert(std::is_nothrow_move_assignable_v<TransferFuture>);
    for (auto result : {ErrorCode::OK, ErrorCode::TRANSFER_FAIL}) {
        auto state = std::make_shared<NofOperationState>();
        std::promise<void> started;
        auto start = started.get_future();
        auto unwound = std::async(std::launch::async, [&] {
            try {
                TransferFuture future(state);
                started.set_value();
                throw std::runtime_error("later batch allocation failed");
            } catch (const std::runtime_error&) {
                return state->is_completed();
            }
        });
        start.wait();
        EXPECT_EQ(unwound.wait_for(std::chrono::milliseconds(20)),
                  std::future_status::timeout);
        state->set_completed(result);
        EXPECT_TRUE(unwound.get());
    }
}

TEST_F(TransferTaskTest, NofFutureMoveAssignmentDrainsReplacedOperation) {
    auto replaced = std::make_shared<NofOperationState>();
    auto incoming = std::make_shared<NofOperationState>();
    std::promise<void> started;
    auto start = started.get_future();
    auto assigned = std::async(std::launch::async, [&] {
        TransferFuture destination(replaced);
        TransferFuture source(incoming);
        started.set_value();
        destination = std::move(source);
        const bool drained = replaced->is_completed();
        incoming->set_completed(ErrorCode::OK);
        return drained;
    });
    start.wait();
    EXPECT_EQ(assigned.wait_for(std::chrono::milliseconds(20)),
              std::future_status::timeout);
    replaced->set_completed(ErrorCode::TRANSFER_FAIL);
    EXPECT_TRUE(assigned.get());
}

TEST_F(TransferTaskTest,
       MemoryFutureDestructionKeepsExistingNonblockingBehavior) {
    auto state = std::make_shared<MemcpyOperationState>();
    auto destroyed =
        std::async(std::launch::async, [&] { TransferFuture future(state); });
    EXPECT_EQ(destroyed.wait_for(std::chrono::seconds(1)),
              std::future_status::ready);
    state->set_completed(ErrorCode::OK);
    destroyed.get();
}

namespace {

// Emulate a single namespace and drive the real submitter, SGL callbacks and
// completion worker. Complete I/O on the polling thread, as SPDK does.
class StagingMemoryInitiator final : public NVMeoFInitiator {
   public:
    static constexpr uint32_t kBlockSize = 4096;
    std::array<char, 2 * kBlockSize> bytes{};
    bool available = true;
    bool supports_sgl = true;
    bool padding_available = true;
    bool completion_success = true;
    int submit_error = 0;
    uint32_t block_size = kBlockSize;
    std::weak_ptr<void> padding;

    NofSegmentHandle* OpenSegment(const std::string&) override {
        return available ? reinterpret_cast<NofSegmentHandle*>(&handle_)
                         : nullptr;
    }
    bool ProbeSegment(const std::string&, uint32_t, std::string*) override {
        return available;
    }
    uint32_t GetBlockSize(const NofSegmentHandle*) override {
        return block_size;
    }
    NofCapabilities GetCapabilities() const override {
        return {.supports_sgl = supports_sgl,
                .dma_alignment = 4,
                .requires_memory_registration = true};
    }
    ErrorCode RegisterMemory(void*, size_t) override { return ErrorCode::OK; }
    ErrorCode UnregisterMemory(void*) override { return ErrorCode::OK; }

    int AcquirePadding(size_t size, bool for_write, void** ptr,
                       std::shared_ptr<void>* owner) override {
        if (!padding_available) return -ENOMEM;
        auto scratch =
            std::make_shared<std::vector<char>>(size, for_write ? 0 : 'p');
        *ptr = scratch->data();
        *owner = scratch;
        padding = scratch;
        return 0;
    }

    int SubmitIO(NofSegmentHandle*, void* buffer, uint64_t offset,
                 uint64_t length, NofIOOp op, NofIOAdaptor* adaptor) override {
        if (submit_error != 0) return submit_error;
        if (offset > bytes.size() || length > bytes.size() - offset)
            return -EINVAL;
        Copy(buffer, bytes.data() + offset, length, op);
        pending_.push_back(adaptor);
        return 0;
    }

    int SubmitIOV(NofSegmentHandle*, uint64_t offset, uint64_t length,
                  NofIOOp op, NofSglIOAdaptor* adaptor) override {
        if (submit_error != 0) return submit_error;
        if (offset > bytes.size() || length > bytes.size() - offset)
            return -EINVAL;
        adaptor->split_at_registration_page = true;
        adaptor->reset(adaptor->ctx, 0);
        size_t copied = 0;
        while (copied < length) {
            void* address = nullptr;
            uint32_t size = 0;
            if (adaptor->next(adaptor->ctx, &address, &size) != 0 ||
                size == 0 || size > length - copied)
                return -EINVAL;
            Copy(address, bytes.data() + offset + copied, size, op);
            copied += size;
        }
        void* address = nullptr;
        uint32_t size = 0;
        if (adaptor->next(adaptor->ctx, &address, &size) != -EINVAL)
            return -EINVAL;
        pending_.push_back(adaptor);
        return 0;
    }

    int64_t PollCompletion(NofSegmentHandle*, uint32_t) override {
        for (auto* adaptor : pending_) {
            adaptor->cb(adaptor->ctx,
                        {.success = completion_success,
                         .error_string =
                             completion_success ? "" : "injected I/O error"});
        }
        const auto completed = pending_.size();
        pending_.clear();
        return static_cast<int64_t>(completed);
    }

   private:
    static void Copy(void* host, char* storage, size_t size, NofIOOp op) {
        if (op == NofIOOp::kRead) {
            std::memcpy(host, storage, size);
        } else {
            std::memcpy(storage, host, size);
        }
    }

    uint64_t handle_{0};
    std::vector<NofIOAdaptor*> pending_;
};

Replica::Descriptor StagingReplica(
    size_t logical, size_t physical, uintptr_t offset = 0,
    uint32_t block_size = StagingMemoryInitiator::kBlockSize) {
    return {.descriptor_variant =
                NoFDescriptor{.buffer_descriptor = {physical, offset, "",
                                                    "mock-namespace"},
                              .object_size = logical,
                              .block_size = block_size},
            .status = ReplicaStatus::COMPLETE};
}

}  // namespace

TEST_F(TransferTaskTest, NofStagingCoverageTrimsSlicesAndLocatesBoundaries) {
    std::array<char, 32> first{}, second{};
    std::vector<Slice> logical;
    EXPECT_FALSE(BuildNofLogicalSlices({}, 0, &logical));
    EXPECT_FALSE(BuildNofLogicalSlices({}, 1, nullptr));
    EXPECT_FALSE(BuildNofLogicalSlices({{nullptr, 1}}, 1, &logical));
    EXPECT_FALSE(BuildNofLogicalSlices({{first.data(), 0}}, 1, &logical));
    EXPECT_FALSE(
        BuildNofLogicalSlices({{first.data(), first.size()}}, 33, &logical));
    EXPECT_TRUE(logical.empty());
    ASSERT_TRUE(BuildNofLogicalSlices(
        {{first.data(), first.size()}, {second.data(), second.size()}}, 47,
        &logical));
    ASSERT_EQ(logical.size(), 2u);
    EXPECT_EQ(logical[0].size, 32u);
    EXPECT_EQ(logical[1].size, 15u);
    EXPECT_EQ(logical[1].ptr, second.data());

    size_t index = 0;
    size_t offset = 0;
    EXPECT_FALSE(LocateNofSglOffset(logical, 0, &index, nullptr));
    ASSERT_TRUE(LocateNofSglOffset(logical, 31, &index, &offset));
    EXPECT_EQ(index, 0u);
    EXPECT_EQ(offset, 31u);
    ASSERT_TRUE(LocateNofSglOffset(logical, 32, &index, &offset));
    EXPECT_EQ(index, 1u);
    EXPECT_EQ(offset, 0u);
    ASSERT_TRUE(LocateNofSglOffset(logical, 47, &index, &offset));
    EXPECT_EQ(index, logical.size());
    EXPECT_FALSE(LocateNofSglOffset(logical, 48, &index, &offset));
}

TEST_F(TransferTaskTest,
       NofStagingCoverageRoundTripsFragmentedBytesWithPadding) {
    ScopedEnvVar chunk("MC_NOF_SUBMIT_CHUNK_BYTES", "4096");
    ScopedEnvVar inflight("MC_NOF_INFLIGHT_BYTES_LIMIT", "4096");
    TransferEngine engine(false);
    engine.setAutoDiscover({.enabled = false, .protocol = "tcp"});
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:0"), 0);
    auto initiator = std::make_shared<StagingMemoryInitiator>();
    std::shared_ptr<StorageBackend> backend;
#ifdef USE_NOF
    NofMetric metric;
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort(),
                                nullptr, 0, initiator, &metric);
#else
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort(),
                                nullptr, 0, initiator);
#endif

    constexpr size_t kFirstSize = 4100;
    constexpr size_t kLastSize = 19;
    const auto replica = StagingReplica(kFirstSize + kLastSize, 8192);
    alignas(4) std::array<char, kFirstSize> first{};
    alignas(4) std::array<char, 32> last{};
    first.fill('a');
    last.fill('b');
    std::vector<Slice> slices{{first.data(), first.size()},
                              {last.data(), last.size()}};
    auto write = submitter.submit(replica, slices, TransferRequest::WRITE);
    ASSERT_TRUE(write);
    EXPECT_EQ(write->get(), ErrorCode::OK);
    EXPECT_TRUE(initiator->padding.expired());
    EXPECT_TRUE(
        std::equal(first.begin(), first.end(), initiator->bytes.begin()));
    EXPECT_TRUE(std::equal(last.begin(), last.begin() + kLastSize,
                           initiator->bytes.begin() + kFirstSize));
    EXPECT_TRUE(std::all_of(initiator->bytes.begin() + kFirstSize + kLastSize,
                            initiator->bytes.end(),
                            [](char byte) { return byte == 0; }));

    first.fill(0);
    last.fill('x');
    auto read = submitter.submit(replica, slices, TransferRequest::READ);
    ASSERT_TRUE(read);
    auto queue = std::make_shared<NofReadCompletionQueue>(1);
    read->notifyNofCompletion(queue, 7);
    EXPECT_EQ(read->get(), ErrorCode::OK);
    EXPECT_EQ(queue->Wait().index, 7u);
    EXPECT_TRUE(initiator->padding.expired());
    EXPECT_TRUE(std::all_of(first.begin(), first.end(),
                            [](char byte) { return byte == 'a'; }));
    EXPECT_TRUE(std::all_of(last.begin(), last.begin() + kLastSize,
                            [](char byte) { return byte == 'b'; }));
    EXPECT_TRUE(std::all_of(last.begin() + kLastSize, last.end(),
                            [](char byte) { return byte == 'x'; }));
#ifdef USE_NOF
    EXPECT_EQ(metric.nof_read_bytes.value(), 8192);
    EXPECT_EQ(metric.nof_write_bytes.value(), 8192);
#endif
}

TEST_F(TransferTaskTest,
       NofStagingCoverageValidatesGeometryAndReportsIoErrors) {
    TransferEngine engine(false);
    engine.setAutoDiscover({.enabled = false, .protocol = "tcp"});
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:0"), 0);
    auto initiator = std::make_shared<StagingMemoryInitiator>();
    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort(),
                                nullptr, 0, initiator);
    alignas(4096) std::array<char, 4096> buffer{};
    const auto replica = StagingReplica(buffer.size(), buffer.size());
    std::vector<Slice> slices{{buffer.data(), buffer.size()}};

    const auto geometry =
        submitter.GetNofIoRequirements(replica, buffer.size());
    ASSERT_TRUE(geometry);
    EXPECT_EQ(geometry->block_size, 4096u);
    EXPECT_EQ(geometry->buffer_alignment, 4096u);
    EXPECT_NE(geometry->segment, nullptr);
    EXPECT_FALSE(submitter.GetNofIoRequirements(replica, 0));
    EXPECT_FALSE(submitter.GetNofIoRequirements(replica, buffer.size() - 1));
    EXPECT_FALSE(
        submitter.GetNofIoRequirements(StagingReplica(4095, 4095), 4095));
    EXPECT_FALSE(
        submitter.GetNofIoRequirements(StagingReplica(4096, 4096, 1), 4096));
    EXPECT_FALSE(submitter.GetNofIoRequirements(
        StagingReplica(4096, 4096, 0, 512), 4096));
    initiator->available = false;
    auto unavailable = submitter.GetNofIoRequirements(replica, buffer.size());
    ASSERT_FALSE(unavailable);
    EXPECT_EQ(unavailable.error(), ErrorCode::TRANSFER_FAIL);
    initiator->available = true;
    initiator->block_size = kInvalidBlockSize;
    EXPECT_FALSE(submitter.GetNofIoRequirements(replica, buffer.size()));
    initiator->block_size = StagingMemoryInitiator::kBlockSize;

    initiator->padding_available = false;
    EXPECT_FALSE(submitter.submit(StagingReplica(4095, 4096), slices,
                                  TransferRequest::WRITE));
    std::vector<Slice> unaligned{{buffer.data() + 1, buffer.size() - 1}};
    EXPECT_FALSE(submitter.submit(StagingReplica(4095, 4096), unaligned,
                                  TransferRequest::READ));
    EXPECT_FALSE(submitter.submit(replica, slices, TransferRequest::READ,
                                  buffer.data(), buffer.size() - 1));
    initiator->supports_sgl = false;
    auto direct = submitter.submit(replica, slices, TransferRequest::WRITE);
    ASSERT_TRUE(direct);
    EXPECT_EQ(direct->get(), ErrorCode::OK);
    std::vector<Slice> discontiguous{{buffer.data() + 2048, 2048},
                                     {buffer.data(), 2048}};
    EXPECT_FALSE(
        submitter.submit(replica, discontiguous, TransferRequest::WRITE));

    initiator->submit_error = -EIO;
    auto rejected = submitter.submit(replica, slices, TransferRequest::READ);
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected->get(), ErrorCode::TRANSFER_FAIL);
    initiator->submit_error = 0;
    initiator->completion_success = false;
    auto failed = submitter.submit(replica, slices, TransferRequest::READ);
    ASSERT_TRUE(failed);
    EXPECT_EQ(failed->get(), ErrorCode::TRANSFER_FAIL);
}

TEST_F(TransferTaskTest,
       NofStagingCoverageBatchReadRestorationErrorsArePerKey) {
    testing::InProcMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    auto initiator = std::make_shared<StagingMemoryInitiator>();
    initiator->bytes.fill('r');
    auto client = Client::Create("127.0.0.1:0", "P2PHANDSHAKE", "tcp",
                                 std::nullopt, master.master_address(), nullptr,
                                 {}, "default", initiator);
    ASSERT_TRUE(client);

    const std::vector<std::string> keys{"ok",
                                        "expired",
                                        "out-of-memory",
                                        "standard-exception",
                                        "other-exception",
                                        "restore-failed"};
    std::vector<QueryResult> queries;
    std::unordered_map<std::string, std::vector<Slice>> slices;
    alignas(4096) std::array<std::array<char, 4096>, 6> destinations{};
    for (size_t i = 0; i < keys.size(); ++i) {
        queries.emplace_back(
            std::vector<Replica::Descriptor>{StagingReplica(4096, 4096)},
            i == 1 ? std::chrono::steady_clock::time_point::min()
                   : std::chrono::steady_clock::time_point::max());
        slices.emplace(keys[i], std::vector<Slice>{{destinations[i].data(),
                                                    destinations[i].size()}});
    }
    const auto caller = std::this_thread::get_id();
    std::array<unsigned, 6> restore_calls{};
    auto restore = [&](size_t index) -> tl::expected<void, ErrorCode> {
        EXPECT_EQ(std::this_thread::get_id(), caller);
        ++restore_calls.at(index);
        EXPECT_EQ(destinations.at(index).back(), 'r');
        if (index == 2) throw std::bad_alloc();
        if (index == 3) throw std::runtime_error("injected restore error");
        if (index == 4) throw ErrorCode::TRANSFER_FAIL;
        if (index == 5) return tl::unexpected(ErrorCode::TRANSFER_FAIL);
        return {};
    };
    auto results = (*client)->BatchGet(keys, queries, slices, false, restore);
    ASSERT_EQ(results.size(), keys.size());
    EXPECT_TRUE(results[0]);
    const std::array<ErrorCode, 5> expected{
        ErrorCode::LEASE_EXPIRED, ErrorCode::NO_AVAILABLE_HANDLE,
        ErrorCode::INTERNAL_ERROR, ErrorCode::INTERNAL_ERROR,
        ErrorCode::TRANSFER_FAIL};
    for (size_t i = 0; i < expected.size(); ++i) {
        ASSERT_FALSE(results[i + 1]) << keys[i + 1];
        EXPECT_EQ(results[i + 1].error(), expected[i]) << keys[i + 1];
    }
    EXPECT_EQ(restore_calls, (std::array<unsigned, 6>{1, 0, 1, 1, 1, 1}));

    results = (*client)->BatchGet(keys, queries, slices, true, restore);
    ASSERT_EQ(results.size(), keys.size());
    for (const auto& result : results) {
        ASSERT_FALSE(result);
        EXPECT_EQ(result.error(), ErrorCode::INVALID_PARAMS);
    }
    EXPECT_EQ(restore_calls, (std::array<unsigned, 6>{1, 0, 1, 1, 1, 1}));
}

#ifdef USE_NOF
TEST_F(TransferTaskTest, NofStagingCoverageSpdkRejectsInvalidIoBeforeDma) {
    SpdkInitiator initiator;
    auto caps = initiator.GetCapabilities();
    EXPECT_TRUE(caps.supports_sgl);
    EXPECT_EQ(caps.dma_alignment, 4u);

    bool called = false;
    NofSglIOAdaptor adaptor{
        {[](void* ctx, const NofIOCompletion&) {
             *static_cast<bool*>(ctx) = true;
         },
         &called},
        [](void*, uint32_t) { ADD_FAILURE() << "unexpected SGL reset"; },
        [](void*, void**, uint32_t*) {
            ADD_FAILURE() << "unexpected SGL traversal";
            return -EINVAL;
        }};
    EXPECT_EQ(initiator.SubmitIOV(nullptr, 0, 4096, NofIOOp::kRead, &adaptor),
              -EINVAL);
    EXPECT_FALSE(called);

    void* padding = nullptr;
    std::shared_ptr<void> owner;
    EXPECT_EQ(initiator.AcquirePadding(0, true, &padding, &owner), -EINVAL);
    EXPECT_EQ(padding, nullptr);
    EXPECT_FALSE(owner);
}

TEST_F(TransferTaskTest, NofStagingCoverageBatchWriteUsesOriginalSlices) {
    ScopedEnvVar memory_replicas("MC_STORE_REPLICA_NUM", "0");
    ScopedEnvVar nof_replicas("MC_STORE_NOF_REPLICA_NUM", "1");
    testing::InProcMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    NoFSegment segment;
    segment.id = generate_uuid();
    segment.name = "mock-nof-segment";
    segment.base = 0;
    segment.block_size = StagingMemoryInitiator::kBlockSize;
    segment.size = 16 << 20;
    segment.te_endpoint = "mock-namespace";
    ASSERT_TRUE(master.service()->MountNoFSegment(segment, generate_uuid()));
    auto initiator = std::make_shared<StagingMemoryInitiator>();
    auto client = Client::Create("127.0.0.1:0", "P2PHANDSHAKE", "tcp",
                                 std::nullopt, master.master_address(), nullptr,
                                 {}, "default", initiator);
    ASSERT_TRUE(client);

    alignas(4096) std::array<char, 4096> original{}, stage{}, alternate{};
    original.fill('o');
    alternate.fill('a');
    std::vector<std::vector<Slice>> inputs{
        {{original.data(), original.size()}}};
    const auto stage_general = [&](const std::vector<Slice>&)
        -> tl::expected<std::vector<Slice>, ErrorCode> {
        return std::vector<Slice>{{alternate.data(), alternate.size()}};
    };
    unsigned calls = 0;
    const auto stage_nof = [&](const std::vector<Slice>& slices,
                               const Replica::Descriptor& replica)
        -> tl::expected<std::vector<Slice>, ErrorCode> {
        ++calls;
        EXPECT_TRUE(replica.is_nof_replica());
        if (slices.size() != 1 || slices.front().ptr != original.data()) {
            ADD_FAILURE() << "NoF stager did not receive the original payload";
            return tl::unexpected(ErrorCode::INVALID_PARAMS);
        }
        std::memcpy(stage.data(), slices.front().ptr, stage.size());
        return std::vector<Slice>{{stage.data(), stage.size()}};
    };
    auto results =
        (*client)->BatchPut({"ok"}, inputs, {}, stage_general, stage_nof);
    ASSERT_EQ(results.size(), 1u);
    ASSERT_TRUE(results[0]) << results[0].error();
    EXPECT_EQ(calls, 1u);
    const auto query = (*client)->Query("ok");
    ASSERT_TRUE(query);
    ASSERT_EQ(query->replicas.size(), 1u);
    ASSERT_TRUE(query->replicas[0].is_nof_replica());
    const auto& buffer =
        query->replicas[0].get_nof_descriptor().buffer_descriptor;
    ASSERT_LE(buffer.buffer_address_,
              initiator->bytes.size() - original.size());
    EXPECT_TRUE(std::equal(original.begin(), original.end(),
                           initiator->bytes.begin() + buffer.buffer_address_));

    const std::array<ErrorCode, 3> expected{ErrorCode::NO_AVAILABLE_HANDLE,
                                            ErrorCode::INTERNAL_ERROR,
                                            ErrorCode::INTERNAL_ERROR};
    for (size_t i = 0; i < expected.size(); ++i) {
        const std::string key = "bad-stager-" + std::to_string(i);
        results = (*client)->BatchPut(
            {key}, inputs, {}, stage_general,
            [i](const std::vector<Slice>&, const Replica::Descriptor&)
                -> tl::expected<std::vector<Slice>, ErrorCode> {
                if (i == 0) throw std::bad_alloc();
                if (i == 1) throw std::runtime_error("injected staging error");
                throw ErrorCode::TRANSFER_FAIL;
            });
        ASSERT_EQ(results.size(), 1u);
        ASSERT_FALSE(results[0]);
        EXPECT_EQ(results[0].error(), expected[i]);
        EXPECT_FALSE((*client)->Query(key));
    }
}
#endif

// Test multiple memcpy operations in one task
TEST_F(TransferTaskTest, MemcpyWorkerPoolMultipleOperations) {
    MemcpyWorkerPool pool;

    const size_t num_ops = 3;
    const size_t data_size = 256;

    std::vector<std::vector<char>> src_buffers(num_ops);
    std::vector<std::vector<char>> dest_buffers(num_ops);

    // Initialize source buffers with different patterns
    for (size_t i = 0; i < num_ops; ++i) {
        src_buffers[i].resize(data_size, 'A' + i);
        dest_buffers[i].resize(data_size, 'Z');
    }

    auto state = std::make_shared<MemcpyOperationState>();

    // Create multiple memcpy operations
    std::vector<MemcpyOperation> operations;
    for (size_t i = 0; i < num_ops; ++i) {
        operations.emplace_back(dest_buffers[i].data(), src_buffers[i].data(),
                                data_size);
    }

    // Create and submit task
    MemcpyTask task(std::move(operations), state);
    pool.submitTask(std::move(task));

    // Wait for completion
    state->wait_for_completion();

    // Verify completion and result
    EXPECT_TRUE(state->is_completed());
    EXPECT_EQ(state->get_result(), ErrorCode::OK);

    // Verify all data was copied correctly
    for (size_t i = 0; i < num_ops; ++i) {
        for (size_t j = 0; j < data_size; ++j) {
            EXPECT_EQ(dest_buffers[i][j], 'A' + i);
        }
    }
}

TEST_F(TransferTaskTest, TransferScatterHandlesFragmentedCpuBuffers) {
    constexpr size_t kBufferSize = 512;
    constexpr size_t kFragmentCount = 128;
    std::vector<char> source(kBufferSize), destination(kBufferSize, 0);
    std::iota(source.begin(), source.end(), 0);
    std::vector<size_t> completions(kFragmentCount, 0);
    std::vector<size_t> destination_offsets, source_offsets,
        lengths(kFragmentCount, 1);
    for (size_t i = 0; i < kFragmentCount; ++i) {
        destination_offsets.push_back(i * 2);
        source_offsets.push_back(i * 3);
    }

    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17931"), 0);
    if (!engine.isUsingTent()) {
        ASSERT_NE(engine.installTransport("tcp", nullptr), nullptr);
    }
    ASSERT_EQ(engine.registerLocalMemory(source.data(), source.size(), "cpu:0"),
              0);
    ASSERT_EQ(engine.registerLocalMemory(destination.data(), destination.size(),
                                         "cpu:0"),
              0);

    ASSERT_TRUE(engine
                    .transferScatter({{
                        .opcode = TransferRequest::READ,
                        .remote_segment = engine.getLocalIpAndPort(),
                        .remote_base_offset =
                            reinterpret_cast<uintptr_t>(source.data()),
                        .remote_size = source.size(),
                        .local_buffer = destination.data(),
                        .local_capacity = destination.size(),
                        .local_offsets = destination_offsets,
                        .remote_offsets = source_offsets,
                        .lengths = lengths,
                        .on_fragment_complete =
                            [&](size_t i, const Status& status) {
                                EXPECT_TRUE(status.ok());
                                ++completions[i];
                            },
                    }})
                    .ok());
    for (size_t i = 0; i < kFragmentCount; ++i) {
        EXPECT_EQ(destination[destination_offsets[i]],
                  source[source_offsets[i]]);
        EXPECT_EQ(completions[i], 1u);
    }
}

#ifdef USE_TENT
TEST_F(TransferTaskTest, TransferSubmitterScatterUsesTentDataPath) {
    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17934"), 0);
    if (!engine.isUsingTent()) GTEST_SKIP() << "TENT is unavailable";

    constexpr size_t kSize = 128;
    std::vector<char> source(kSize, 'T'), destination(kSize, 0);
    std::vector<size_t> offsets{0};
    std::vector<size_t> lengths{kSize};
    ASSERT_EQ(engine.registerLocalMemory(source.data(), kSize, "cpu:0"), 0);
    ASSERT_EQ(engine.registerLocalMemory(destination.data(), kSize, "cpu:0"),
              0);

    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort());
    auto operation = submitter.submitNativeScatter(
        {{.opcode = TransferRequest::READ,
          .remote_segment = engine.getLocalIpAndPort(),
          .remote_base_offset = reinterpret_cast<uintptr_t>(source.data()),
          .remote_size = kSize,
          .local_buffer = destination.data(),
          .local_capacity = kSize,
          .local_offsets = offsets,
          .remote_offsets = offsets,
          .lengths = lengths}},
        TransferIntent::kForegroundGet);
    ASSERT_TRUE(operation.wait().ok());
    EXPECT_EQ(destination, source);
    EXPECT_EQ(engine.freeEngine(), 0);
}

TEST_F(TransferTaskTest, TransferSubmitterScatterContainsCallbackFailure) {
    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17935"), 0);
    if (!engine.isUsingTent()) GTEST_SKIP() << "TENT is unavailable";

    std::vector<char> source(8, 'T'), destination(8, 0);
    std::vector<size_t> offsets{0};
    std::vector<size_t> lengths{8};
    ASSERT_EQ(engine.registerLocalMemory(source.data(), source.size(), "cpu:0"),
              0);
    ASSERT_EQ(engine.registerLocalMemory(destination.data(), destination.size(),
                                         "cpu:0"),
              0);

    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort());
    auto operation = submitter.submitNativeScatter(
        {{.opcode = TransferRequest::READ,
          .remote_segment = engine.getLocalIpAndPort(),
          .remote_base_offset = reinterpret_cast<uintptr_t>(source.data()),
          .remote_size = source.size(),
          .local_buffer = destination.data(),
          .local_capacity = destination.size(),
          .local_offsets = offsets,
          .remote_offsets = {},
          .lengths = lengths,
          .on_fragment_complete =
              [](size_t, const Status&) {
                  throw std::runtime_error("callback failure");
              }}},
        TransferIntent::kForegroundGet);
    EXPECT_FALSE(operation.wait().ok());
    EXPECT_EQ(engine.freeEngine(), 0);
}

TEST_F(TransferTaskTest, TransferSubmitterScatterRejectsInvalidRangeIntent) {
    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17936"), 0);
    if (!engine.isUsingTent()) GTEST_SKIP() << "TENT is unavailable";

    std::vector<char> source(8, 'T'), destination(8, 0);
    std::vector<size_t> offsets{0};
    std::vector<size_t> lengths{8};
    ASSERT_EQ(engine.registerLocalMemory(source.data(), source.size(), "cpu:0"),
              0);
    ASSERT_EQ(engine.registerLocalMemory(destination.data(), destination.size(),
                                         "cpu:0"),
              0);

    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(engine, backend, engine.getLocalIpAndPort());
    auto operation = submitter.submitNativeScatter(
        {{.opcode = TransferRequest::READ,
          .remote_segment = engine.getLocalIpAndPort(),
          .remote_base_offset = reinterpret_cast<uintptr_t>(source.data()),
          .remote_size = source.size(),
          .local_buffer = destination.data(),
          .local_capacity = destination.size(),
          .local_offsets = offsets,
          .remote_offsets = offsets,
          .lengths = lengths,
          .intent_type = 4}},
        TransferIntent::kForegroundGet);

    const auto status = operation.wait();
    EXPECT_TRUE(status.IsInvalidArgument()) << status.ToString();
    EXPECT_EQ(destination, std::vector<char>(destination.size(), 0));
    EXPECT_EQ(engine.unregisterLocalMemory(source.data()), 0);
    EXPECT_EQ(engine.unregisterLocalMemory(destination.data()), 0);
    EXPECT_EQ(engine.freeEngine(), 0);
}
#endif

#ifdef USE_CUDA
TEST_F(TransferTaskTest, TransferScatterHandlesFragmentedGpuBuffers) {
    int device_count = 0;
    if (cudaGetDeviceCount(&device_count) != cudaSuccess || device_count == 0) {
        GTEST_SKIP() << "CUDA device is unavailable";
    }

    constexpr size_t kBufferSize = 512;
    constexpr size_t kFragmentCount = 128;
    std::vector<char> source(kBufferSize), cpu_destination(kBufferSize, 0);
    std::iota(source.begin(), source.end(), 0);
    void *gpu_source = nullptr, *gpu_destination = nullptr;
    ASSERT_EQ(cudaMalloc(&gpu_source, kBufferSize), cudaSuccess);
    ASSERT_EQ(cudaMalloc(&gpu_destination, kBufferSize), cudaSuccess);
    ASSERT_EQ(cudaMemcpy(gpu_source, source.data(), kBufferSize,
                         cudaMemcpyHostToDevice),
              cudaSuccess);

    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17932"), 0);
    if (!engine.isUsingTent()) {
        ASSERT_NE(engine.installTransport("tcp", nullptr), nullptr);
    }
    ASSERT_EQ(engine.registerLocalMemory(source.data(), source.size(), "cpu:0"),
              0);
    ASSERT_EQ(engine.registerLocalMemory(cpu_destination.data(),
                                         cpu_destination.size(), "cpu:0"),
              0);
    ASSERT_EQ(engine.registerLocalMemory(gpu_source, kBufferSize, "cuda:0"), 0);
    ASSERT_EQ(
        engine.registerLocalMemory(gpu_destination, kBufferSize, "cuda:0"), 0);

    std::vector<size_t> destination_offsets, source_offsets,
        lengths(kFragmentCount, 1);
    std::vector<char> expected(kBufferSize, 0), actual(kBufferSize);
    for (size_t i = 0; i < kFragmentCount; ++i) {
        destination_offsets.push_back(i * 2);
        source_offsets.push_back(i * 3);
        expected[i * 2] = source[i * 3];
    }
    auto make_transfer = [&](void* remote_source, void* local_destination) {
        return TransferEngine::ScatterTransferRange{
            .opcode = TransferRequest::READ,
            .remote_segment = engine.getLocalIpAndPort(),
            .remote_base_offset = reinterpret_cast<uintptr_t>(remote_source),
            .remote_size = kBufferSize,
            .local_buffer = local_destination,
            .local_capacity = kBufferSize,
            .local_offsets = destination_offsets,
            .remote_offsets = source_offsets,
            .lengths = lengths,
            .on_fragment_complete = {},
        };
    };

    auto invalid_transfer = make_transfer(source.data(), gpu_destination);
    invalid_transfer.remote_offsets = {};
    EXPECT_TRUE(engine.transferScatter({invalid_transfer}).IsInvalidArgument());

    ASSERT_EQ(cudaMemset(gpu_destination, 0, kBufferSize), cudaSuccess);
    ASSERT_TRUE(
        engine.transferScatter({make_transfer(source.data(), gpu_destination)})
            .ok());
    ASSERT_EQ(cudaMemcpy(actual.data(), gpu_destination, kBufferSize,
                         cudaMemcpyDeviceToHost),
              cudaSuccess);
    EXPECT_EQ(actual, expected);

    ASSERT_TRUE(engine
                    .transferScatter(
                        {make_transfer(gpu_source, cpu_destination.data())})
                    .ok());
    EXPECT_EQ(cpu_destination, expected);

    ASSERT_EQ(cudaMemset(gpu_destination, 0, kBufferSize), cudaSuccess);
    auto operation =
        engine.submitScatter({make_transfer(gpu_source, gpu_destination)});
    ASSERT_EQ(engine.freeEngine(), 0);
    ASSERT_TRUE(operation.wait().ok());
    ASSERT_EQ(cudaMemcpy(actual.data(), gpu_destination, kBufferSize,
                         cudaMemcpyDeviceToHost),
              cudaSuccess);
    EXPECT_EQ(actual, expected);

    EXPECT_EQ(cudaFree(gpu_source), cudaSuccess);
    EXPECT_EQ(cudaFree(gpu_destination), cudaSuccess);
}
#endif

// Same-host endpoints from different processes are not locally addressable.
TEST_F(TransferTaskTest, IsSameProcessEndpoint) {
    // Empty inputs -> not same-process (cannot prove locality).
    EXPECT_FALSE(TransferSubmitter::isSameProcessEndpoint("", ""));
    EXPECT_FALSE(
        TransferSubmitter::isSameProcessEndpoint("", "192.168.1.10:12345"));
    EXPECT_FALSE(
        TransferSubmitter::isSameProcessEndpoint("192.168.1.10:12345", ""));

    // Identical ip:port -> same process.
    EXPECT_TRUE(TransferSubmitter::isSameProcessEndpoint("192.168.1.10:12345",
                                                         "192.168.1.10:12345"));

    // Same host, different port -> different process, NOT local.
    // This is the regression case fixed by this change.
    EXPECT_FALSE(TransferSubmitter::isSameProcessEndpoint(
        "192.168.1.10:12345", "192.168.1.10:12346"));

    // Different hosts -> not local.
    EXPECT_FALSE(TransferSubmitter::isSameProcessEndpoint(
        "192.168.1.10:12345", "192.168.1.11:12345"));

    // Hostname endpoints (non-P2P metadata mode) compare as full strings.
    EXPECT_TRUE(TransferSubmitter::isSameProcessEndpoint("host-a", "host-a"));
    EXPECT_FALSE(TransferSubmitter::isSameProcessEndpoint("host-a", "host-b"));
}

TEST_F(TransferTaskTest, BatchGetOffloadObjectHonorsLocalMemcpySetting) {
    setenv("MC_STORE_MEMCPY", "1", 1);
    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17933"), 0);
    const std::string endpoint = engine.getLocalIpAndPort();

    std::vector<char> source(512, 'A');
    std::vector<char> destination(512, 0);
    const std::vector<std::string> keys{"key"};
    const std::vector<uint64_t> pointers{
        reinterpret_cast<uintptr_t>(source.data())};
    const std::unordered_map<std::string, std::vector<Slice>> slices{
        {"key", {{nullptr, 0}, {destination.data(), destination.size()}}}};

    {
        std::shared_ptr<StorageBackend> backend;
        TransferSubmitter submitter(engine, backend, endpoint);
        auto future = submitter.submit_batch_get_offload_object(
            endpoint, keys, pointers, slices,
            OffloadBufferAccess::kLocalAddress,
            TransferIntent::kBackgroundPrefetch);
        ASSERT_TRUE(future);
        EXPECT_EQ(future->strategy(), TransferStrategy::LOCAL_MEMCPY);
        EXPECT_EQ(future->get(), ErrorCode::OK);
        EXPECT_FALSE(submitter.submit_batch_get_offload_object(
            endpoint, keys, {std::numeric_limits<uint64_t>::max() - 7},
            {{"key", {{destination.data(), 16}}}},
            OffloadBufferAccess::kLocalAddress,
            TransferIntent::kBackgroundPrefetch));
    }
    EXPECT_EQ(destination, source);

    setenv("MC_STORE_MEMCPY", "0", 1);
    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(engine, backend, endpoint);
    EXPECT_FALSE(submitter.submit_batch_get_offload_object(
        endpoint, keys, pointers, slices, OffloadBufferAccess::kLocalAddress,
        TransferIntent::kBackgroundPrefetch));
    EXPECT_EQ(engine.freeEngine(), 0);
}

#ifdef MOONCAKE_TEST_CUDA_H2D
TEST_F(TransferTaskTest, BatchGetOffloadObjectCopiesPinnedHostToGpu) {
    int device_count = 0;
    if (cudaGetDeviceCount(&device_count) != cudaSuccess || device_count == 0) {
        GTEST_SKIP() << "CUDA device is unavailable";
    }

    setenv("MC_STORE_MEMCPY", "1", 1);
    constexpr size_t kSourceOffset = 128;
    constexpr size_t kSize = 4096;
    auto pinned_buffer =
        PinnedBufferPool::AllocatePinned(kSourceOffset + kSize);
    ASSERT_NE(pinned_buffer.pinned_host.addr, nullptr);
    void* pinned_source = pinned_buffer.data;
    void* gpu_destination = nullptr;
    ASSERT_EQ(cudaMalloc(&gpu_destination, kSize), cudaSuccess);
    std::memset(static_cast<char*>(pinned_source) + kSourceOffset, 0x5a, kSize);

    TransferEngine engine(false);
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "localhost:17934"), 0);
    const std::string endpoint = engine.getLocalIpAndPort();
    {
        std::shared_ptr<StorageBackend> backend;
        TransferSubmitter submitter(engine, backend, endpoint);
        auto future = submitter.submit_batch_get_offload_object(
            endpoint, {"gpu"},
            {reinterpret_cast<uintptr_t>(static_cast<char*>(pinned_source) +
                                         kSourceOffset)},
            {{"gpu", {{gpu_destination, kSize}}}},
            OffloadBufferAccess::kLocalAddress,
            TransferIntent::kBackgroundPrefetch);
        ASSERT_TRUE(future);
        EXPECT_EQ(future->get(), ErrorCode::OK);
    }

    std::vector<unsigned char> actual(kSize);
    EXPECT_EQ(cudaMemcpy(actual.data(), gpu_destination, kSize,
                         cudaMemcpyDeviceToHost),
              cudaSuccess);
    EXPECT_EQ(actual, std::vector<unsigned char>(kSize, 0x5a));
    EXPECT_EQ(engine.freeEngine(), 0);
    EXPECT_EQ(cudaFree(gpu_destination), cudaSuccess);
}
#endif
TEST_F(TransferTaskTest, CanUseLocalMemcpyRequiresSameProcessEndpoint) {
    ScopedEnvVar memcpy_enabled("MC_STORE_MEMCPY", "1");

    TransferEngine engine(false);
    ASSERT_EQ(
        engine.init("P2PHANDSHAKE", "127.0.0.1:30991", "127.0.0.1", 30991), 0);
    ASSERT_NE(engine.installTransport("tcp", nullptr), nullptr);

    std::shared_ptr<StorageBackend> storage_backend;
    TransferSubmitter submitter(engine, storage_backend, "127.0.0.1:30991");

    const auto local_endpoint = engine.getLocalIpAndPort();
    ASSERT_FALSE(local_endpoint.empty());
    EXPECT_TRUE(submitter.canUseLocalMemcpy(local_endpoint));

    EXPECT_FALSE(submitter.canUseLocalMemcpy("127.0.0.1:30992"));
    EXPECT_FALSE(submitter.canUseLocalMemcpy(""));
}

TEST_F(TransferTaskTest, CanUseLocalMemcpyHonorsMemcpyEnv) {
    ScopedEnvVar memcpy_disabled("MC_STORE_MEMCPY", "0");

    TransferEngine engine(false);
    ASSERT_EQ(
        engine.init("P2PHANDSHAKE", "127.0.0.1:30993", "127.0.0.1", 30993), 0);
    ASSERT_NE(engine.installTransport("tcp", nullptr), nullptr);

    std::shared_ptr<StorageBackend> storage_backend;
    TransferSubmitter submitter(engine, storage_backend, "127.0.0.1:30993");

    EXPECT_FALSE(submitter.canUseLocalMemcpy(engine.getLocalIpAndPort()));
}

TEST_F(TransferTaskTest, BatchWriteHonorsLocalMemcpySetting) {
    ScopedEnvVar memcpy_enabled("MC_STORE_MEMCPY", "1");

    TransferEngine engine(false);
    ASSERT_EQ(
        engine.init("P2PHANDSHAKE", "127.0.0.1:30995", "127.0.0.1", 30995), 0);

    std::vector<char> source(512, 'A');
    std::vector<char> destination(source.size(), 0);
    MemoryDescriptor memory;
    memory.buffer_descriptor.buffer_address_ =
        reinterpret_cast<uintptr_t>(destination.data());
    memory.buffer_descriptor.size_ = destination.size();
    memory.buffer_descriptor.transport_endpoint_ = engine.getLocalIpAndPort();
    memory.buffer_descriptor.protocol_ = "tcp";
    Replica::Descriptor replica;
    replica.descriptor_variant = memory;
    replica.status = ReplicaStatus::PROCESSING;

    std::shared_ptr<StorageBackend> storage_backend;
    {
        TransferSubmitter submitter(engine, storage_backend,
                                    engine.getLocalIpAndPort());
        std::vector<std::vector<Slice>> slices{
            {{source.data(), source.size()}}};
        auto future =
            submitter.submit_batch({replica}, slices, TransferRequest::WRITE,
                                   TransferIntent::kUnspecified);

        ASSERT_TRUE(future);
        EXPECT_EQ(future->strategy(), TransferStrategy::LOCAL_MEMCPY);
        EXPECT_EQ(future->get(), ErrorCode::OK);
    }
    EXPECT_EQ(destination, source);
    EXPECT_EQ(engine.freeEngine(), 0);
}

TEST_F(TransferTaskTest, RemoteTransferWaitCompletesCorrectly) {
    ScopedEnvVar memcpy_disabled("MC_STORE_MEMCPY", "0");
    ScopedEnvVar tent_config("MC_TENT_CONF", nullptr);
    constexpr size_t kSize = 16 * 1024 * 1024;
    std::vector<char> local(kSize, 0), remote(kSize, 'A');
    TransferEngine client(false), server(false);
    ASSERT_EQ(client.init("P2PHANDSHAKE", "127.0.0.1:0", "", 0, "tcp"), 0);
    ASSERT_EQ(server.init("P2PHANDSHAKE", "127.0.0.1:0", "", 0, "tcp"), 0);
    if (!client.isUsingTent()) {
        ASSERT_NE(client.installTransport("tcp", nullptr), nullptr);
        ASSERT_NE(server.installTransport("tcp", nullptr), nullptr);
    }
    ASSERT_EQ(client.registerLocalMemory(local.data(), local.size(), "cpu:0"),
              0);
    ASSERT_EQ(server.registerLocalMemory(remote.data(), remote.size(), "cpu:0"),
              0);

    MemoryDescriptor memory;
    memory.buffer_descriptor.buffer_address_ =
        reinterpret_cast<uintptr_t>(remote.data());
    memory.buffer_descriptor.size_ = remote.size();
    memory.buffer_descriptor.transport_endpoint_ = server.getLocalIpAndPort();
    memory.buffer_descriptor.protocol_ = "tcp";
    Replica::Descriptor replica;
    replica.descriptor_variant = memory;
    replica.status = ReplicaStatus::COMPLETE;
    std::shared_ptr<StorageBackend> backend;
    TransferSubmitter submitter(client, backend, client.getLocalIpAndPort());
    std::vector<Slice> slices{{local.data(), local.size()}};

    for (auto opcode : {TransferRequest::READ, TransferRequest::WRITE}) {
        if (opcode == TransferRequest::WRITE) {
            std::fill(local.begin(), local.end(), 'B');
        }
        auto future = submitter.submit(replica, slices, opcode);
        ASSERT_TRUE(future);
        EXPECT_EQ(future->strategy(), TransferStrategy::TRANSFER_ENGINE);
        ASSERT_EQ(future->get(), ErrorCode::OK);
        EXPECT_EQ(local, remote);
    }
    EXPECT_EQ(client.unregisterLocalMemory(local.data()), 0);
    EXPECT_EQ(server.unregisterLocalMemory(remote.data()), 0);
}

// Test TransferStrategy enum and stream operator
TEST_F(TransferTaskTest, TransferStrategyEnum) {
    // Test enum values
    EXPECT_EQ(static_cast<int>(TransferStrategy::LOCAL_MEMCPY), 0);
    EXPECT_EQ(static_cast<int>(TransferStrategy::TRANSFER_ENGINE), 1);
    EXPECT_EQ(static_cast<int>(TransferStrategy::FILE_READ), 2);
    EXPECT_EQ(static_cast<int>(TransferStrategy::EMPTY), 3);
    EXPECT_EQ(static_cast<int>(TransferStrategy::SPDK_NVMF), 4);

    // Test stream operator
    std::ostringstream oss;
    oss << TransferStrategy::LOCAL_MEMCPY;
    EXPECT_EQ(oss.str(), "LOCAL_MEMCPY");

    oss.str("");
    oss << TransferStrategy::TRANSFER_ENGINE;
    EXPECT_EQ(oss.str(), "TRANSFER_ENGINE");

    oss.str("");
    oss << TransferStrategy::SPDK_NVMF;
    EXPECT_EQ(oss.str(), "SPDK_NVMF");

    oss.str("");
    oss << TransferStrategy::FILE_READ;
    EXPECT_EQ(oss.str(), "FILE_READ");

    oss.str("");
    oss << TransferStrategy::EMPTY;
    EXPECT_EQ(oss.str(), "EMPTY");
}

}  // namespace mooncake

int main(int argc, char** argv) {
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}

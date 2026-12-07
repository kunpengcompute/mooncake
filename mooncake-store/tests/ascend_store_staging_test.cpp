#include <glog/logging.h>
#include <gtest/gtest.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cstdlib>
#include <cstring>
#include <future>
#include <mutex>
#include "real_client.h"
#include "device/accelerator_registry.h"
#include "test_server_helpers.h"
#include "transfer_task.h"

namespace mooncake {
class AscendStoreTestPeer {
   public:
    static void EnableStaging(RealClient &client) {
        client.ascend_data_staging_ = true;
        client.ascend_parameter_direct_ = false;
    }
    static void EnableNofHostBuffers(RealClient &client) {
        EnableStaging(client);
        client.ascend_nof_host_buffers_ = true;
    }
    static void EnableDirect(RealClient &client,
                             std::shared_ptr<NVMeoFInitiator> initiator) {
        client.ascend_data_staging_ = false;
        client.ascend_parameter_direct_ = true;
        client.nof_runtime_.initiator = std::move(initiator);
    }
    static bool PoolIsFree(RealClient &client) {
        return ReserveEntirePool(client).has_value();
    }
    static std::optional<BufferHandle> ReserveEntirePool(RealClient &client) {
        return client.client_buffer_allocator_->allocate(
            client.client_buffer_allocator_->size());
    }
    static std::optional<BufferHandle> AllocatePoolBuffer(RealClient &client,
                                                          size_t size) {
        return client.client_buffer_allocator_->allocateAligned(size, 4096);
    }
    static tl::expected<int64_t, ErrorCode> ReadRange(
        RealClient &client, void *buffer, size_t dst_offset, size_t src_offset,
        size_t size, bool capacity) {
        return client.get_into_range_internal("range", buffer, dst_offset,
                                              src_offset, size, capacity, true);
    }
    static ErrorCode CleanupNoFRegistrations(RealClient &client) {
        return client.CleanupNofRegisteredBuffers();
    }
    static ErrorCode RegisterLocalPoolForNoF(RealClient &client) {
        auto &pool = *client.client_buffer_allocator_;
        const auto result =
            client.nof_runtime_.initiator->RegisterHostPool(pool.getBase(),
                                                           pool.size());
        client.local_buffer_nof_registered_ = result == ErrorCode::OK;
        return result;
    }
    static std::weak_ptr<ClientBufferAllocator> LocalPoolLifetime(
        RealClient &client) {
        return client.client_buffer_allocator_;
    }
    static bool CanReadMemoryDirectly(RealClient &client, void *buffer,
                                      size_t size) {
        Replica::Descriptor replica{};
        MemoryDescriptor memory{};
        memory.buffer_descriptor.protocol_ = "nvlink";
        replica.descriptor_variant = std::move(memory);
        return client.can_use_direct_memory_read(replica, buffer, size);
    }
};
namespace {
class FakeAscend final : public device::AcceleratorDevice {
   public:
    std::vector<std::pair<void *, size_t>> ranges;
    mutable std::atomic<size_t> d2h{0}, h2d{0};
    mutable std::atomic<bool> fail{false};
    int pointer_device_id{-1};
    mutable std::promise<void> *copy_entered{nullptr};
    mutable std::shared_future<void> copy_release;
    device::AcceleratorVendor Vendor() const override {
        return device::AcceleratorVendor::kAscend;
    }
    bool Available(bool = false) const override { return true; }
    device::PointerInfo QueryPointer(const void *ptr) const override {
        auto address = reinterpret_cast<uintptr_t>(ptr);
        for (auto [base, size] : ranges) {
            auto start = reinterpret_cast<uintptr_t>(base);
            if (address >= start && address - start < size)
                return {.kind = device::MemoryKind::kDevice,
                        .device_id = pointer_device_id};
        }
        return {.kind = device::MemoryKind::kHost, .device_id = -1};
    }
    bool ValidateRange(const void *ptr, size_t length) const override {
        auto address = reinterpret_cast<uintptr_t>(ptr);
        for (auto [base, size] : ranges) {
            auto start = reinterpret_cast<uintptr_t>(base);
            if (address >= start && length <= size &&
                address - start <= size - length)
                return true;
        }
        return false;
    }
    int32_t CurrentDeviceId() const override { return -1; }
    void SetContext(int32_t) const override {}
    bool Copy(void *dst, const void *src, size_t size,
              device::CopyDirection direction) const override {
        if (direction == device::CopyDirection::kDeviceToHost) d2h += size;
        if (direction == device::CopyDirection::kHostToDevice) h2d += size;
        if (copy_entered) {
            copy_entered->set_value();
            copy_release.wait();
        }
        if (fail) return false;
        std::memcpy(dst, src, size);
        return true;
    }
    PinnedHostBuffer AllocatePinnedHost(size_t) const override { return {}; }
};
class RegistrationProbe : public NVMeoFInitiator {
   public:
    int host_registrations{0}, device_registrations{0}, unregisters{0};
    int host_pool_registrations{0};
    bool fail_register{false}, fail_unregister{false};
    bool fail_host_register{false};
    bool stuck_host_registration{false};
    NofSegmentHandle *OpenSegment(const std::string &) override {
        return nullptr;
    }
    bool ProbeSegment(const std::string &, uint32_t, std::string *) override {
        return false;
    }
    uint32_t GetBlockSize(const NofSegmentHandle *) override { return 4096; }
    int SubmitIO(NofSegmentHandle *, void *, uint64_t, uint64_t, NofIOOp,
                 NofIOAdaptor *) override {
        return -ENOTSUP;
    }
    int64_t PollCompletion(NofSegmentHandle *, uint32_t) override { return 0; }
    ErrorCode RegisterMemory(void *, size_t) override {
        ++host_registrations;
        if (stuck_host_registration) return ErrorCode::NOF_REGISTRATION_STUCK;
        return fail_host_register ? ErrorCode::INVALID_PARAMS : ErrorCode::OK;
    }
    ErrorCode RegisterDeviceMemory(void *, size_t) override {
        ++device_registrations;
        return fail_register ? ErrorCode::INVALID_PARAMS : ErrorCode::OK;
    }
    ErrorCode RegisterHostPool(void *ptr, size_t size) override {
        ++host_pool_registrations;
        return RegisterMemory(ptr, size);
    }
    ErrorCode UnregisterMemory(void *) override {
        ++unregisters;
        return fail_unregister ? ErrorCode::INTERNAL_ERROR : ErrorCode::OK;
    }
    NofCapabilities GetCapabilities() const override { return {}; }
};
FakeAscend fake;
device::AcceleratorDeviceRegistrar registration(fake);

#if GTEST_HAS_DEATH_TEST
TEST(AscendStoreSetupDeathTest, RejectsMalformedRouteBeforeConnecting) {
    EXPECT_EXIT(
        {
            if (setenv("MOONCAKE_CONFIG_PATH", "/dev/null", 1) != 0 ||
                setenv("MC_STORE_NOF_HOST_STAGING", "0", 1) != 0)
                std::exit(1);
            auto client = RealClient::create();
            const int result = client->setup_real(
                "127.0.0.1", "P2PHANDSHAKE", 0, 0, "rdma", "", "127.0.0.1:1");
            client.reset();
            std::exit(result == static_cast<int>(ErrorCode::INVALID_PARAMS) ? 0
                                                                           : 1);
        },
        ::testing::ExitedWithCode(0), "Cannot read Mooncake config");
}

TEST(AscendStoreSetupDeathTest, RejectsInvalidNoFStagingFlagBeforeConnecting) {
    EXPECT_EXIT(
        {
            if (setenv("MC_STORE_NOF_HOST_STAGING", "invalid", 1) != 0)
                std::exit(1);
            auto client = RealClient::create();
            const int result = client->setup_real(
                "127.0.0.1", "P2PHANDSHAKE", 0, 0, "tcp", "", "127.0.0.1:1");
            client.reset();
            std::exit(result == static_cast<int>(ErrorCode::INVALID_PARAMS) ? 0
                                                                           : 1);
        },
        ::testing::ExitedWithCode(0), "MC_STORE_NOF_HOST_STAGING must be 0 or 1");
}

TEST(AscendStoreSetupDeathTest, FailedNoFPoolCleanupRetainsAllocation) {
    // The production contract retains this mapping until process exit.
    EXPECT_EXIT(
        {
            testing::InProcMaster master;
            if (!master.Start(InProcMasterConfigBuilder().build())) std::exit(1);
            auto client = RealClient::create();
            if (client->setup_real("127.0.0.1", "P2PHANDSHAKE", 0, 64 << 10,
                                  "tcp", "", master.master_address()) != 0)
                std::exit(1);
            auto probe = std::make_shared<RegistrationProbe>();
            AscendStoreTestPeer::EnableDirect(*client, probe);
            if (AscendStoreTestPeer::RegisterLocalPoolForNoF(*client) !=
                ErrorCode::OK)
                std::exit(1);
            const auto pool = AscendStoreTestPeer::LocalPoolLifetime(*client);
            probe->fail_unregister = true;
            const int teardown = client->tearDownAll();
            const int setup_retry = client->setup_real(
                "127.0.0.1", "P2PHANDSHAKE", 0, 64 << 10, "tcp", "",
                master.master_address());
            client.reset();
            master.Stop();
            const int error = static_cast<int>(ErrorCode::INTERNAL_ERROR);
            std::exit(teardown == error && setup_retry == error &&
                              probe->unregisters == 1 && !pool.expired()
                          ? 0
                          : 1);
        },
        ::testing::ExitedWithCode(0), "");
}
#endif

class AscendStoreStagingTest : public ::testing::Test {
   protected:
    void SetUp() override {
        fake.d2h = 0;
        fake.h2d = 0;
        fake.fail = false;
        fake.pointer_device_id = -1;
        fake.copy_entered = nullptr;
        source.resize(8192);
        destination.resize(8192);
        second.resize(8192);
        fake.ranges = {{source.data(), source.size()},
                       {destination.data(), destination.size()},
                       {second.data(), second.size()}};
        ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
        receiver = RealClient::create();
        sender = RealClient::create();
        ASSERT_EQ(
            receiver->setup_real("127.0.0.1", "P2PHANDSHAKE", 16 << 20, 1 << 20,
                                 "tcp", "", master.master_address()),
            0);
        ASSERT_EQ(sender->setup_real("127.0.0.1", "P2PHANDSHAKE", 0, 64 << 10,
                                     "tcp", "", master.master_address()),
                  0);
        AscendStoreTestPeer::EnableStaging(*sender);
        ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
        ASSERT_EQ(
            sender->register_buffer(destination.data(), destination.size()), 0);
        ASSERT_EQ(sender->register_buffer(second.data(), second.size()), 0);
        for (size_t i = 0; i < source.size(); ++i)
            source[i] = static_cast<char>(i % 127);
    }
    void TearDown() override {
        fake.copy_entered = nullptr;
        if (sender) sender->tearDownAll();
        if (receiver) receiver->tearDownAll();
        sender.reset();
        receiver.reset();
        master.Stop();
        fake.ranges.clear();
    }
    testing::InProcMaster master;
    std::shared_ptr<RealClient> sender, receiver;
    std::vector<char> source, destination, second;
};
TEST_F(AscendStoreStagingTest, RemoteMultiSliceRoundTripAndDuplicateRead) {
    auto put = sender->batch_put_from_multi_buffers(
        {"kv"}, {{source.data(), source.data() + 4096}}, {{4096, 4096}});
    ASSERT_EQ(put, std::vector<int>{0});
    EXPECT_EQ(fake.d2h, 8192);
    auto get = sender->batch_get_into_multi_buffers(
        {"kv", "kv"},
        {{destination.data(), destination.data() + 3072}, {second.data()}},
        {{3072, 5120}, {8192}}, false);
    ASSERT_EQ(get.size(), 2);
    EXPECT_EQ(get[0], 8192);
    EXPECT_EQ(get[1], 8192);
    EXPECT_EQ(source, destination);
    EXPECT_EQ(source, second);
    EXPECT_GE(fake.h2d, 16384);
    EXPECT_TRUE(AscendStoreTestPeer::PoolIsFree(*sender));
}
TEST_F(AscendStoreStagingTest,
       CopyFailureReturnsBufferAndRejectsInvalidRanges) {
    EXPECT_NE(sender->register_buffer(source.data() + 4096, 8192), 0);
    auto bad = sender->batch_put_from_multi_buffers(
        {"bad-range"}, {{source.data() + 4096}}, {{8192}});
    ASSERT_EQ(bad.size(), 1);
    EXPECT_NE(bad[0], 0);
    fake.fail = true;
    auto failed = sender->batch_put_from_multi_buffers(
        {"failed-copy"}, {{source.data()}}, {{8192}});
    ASSERT_EQ(failed.size(), 1);
    EXPECT_NE(failed[0], 0);
    EXPECT_TRUE(AscendStoreTestPeer::PoolIsFree(*sender));
    fake.fail = false;
    auto success = sender->batch_put_from_multi_buffers(
        {"retry"}, {{source.data()}}, {{8192}});
    EXPECT_EQ(success, std::vector<int>{0});
}
TEST_F(AscendStoreStagingTest, FailedReadCopyReleasesStagingBuffer) {
    ASSERT_EQ(sender->batch_put_from_multi_buffers(
                  {"read-copy"}, {{source.data()}}, {{source.size()}}),
              std::vector<int>{0});

    fake.fail = true;
    EXPECT_EQ(sender->batch_get_into_multi_buffers(
                  {"read-copy"}, {{destination.data()}},
                  {{destination.size()}}, false),
              std::vector<int>{static_cast<int>(ErrorCode::TRANSFER_FAIL)});
    EXPECT_TRUE(AscendStoreTestPeer::PoolIsFree(*sender));

    fake.fail = false;
    EXPECT_EQ(sender->get_into("read-copy", destination.data(),
                               destination.size()),
              static_cast<int64_t>(source.size()));
    EXPECT_EQ(source, destination);
}

TEST_F(AscendStoreStagingTest, MemcpyWorkerReportsAcceleratorCopyFailure) {
    MemcpyWorkerPool pool;
    const auto copy = [&] {
        auto state = std::make_shared<MemcpyOperationState>();
        pool.submitTask(MemcpyTask(
            {{destination.data(), source.data(), source.size()}}, state));
        state->wait_for_completion();
        return state->get_result();
    };

    fake.fail = true;
    EXPECT_EQ(copy(), ErrorCode::TRANSFER_FAIL);
    EXPECT_TRUE(std::all_of(destination.begin(), destination.end(),
                            [](char byte) { return byte == 0; }));
    fake.fail = false;
    ASSERT_EQ(copy(), ErrorCode::OK);
    EXPECT_EQ(destination, source);
}

TEST_F(AscendStoreStagingTest, SingleBufferWritesAndUpsertUseStaging) {
    const ReplicateConfig config;
    ASSERT_EQ(sender->put_from("single", source.data(), source.size(), config),
              0);
    ASSERT_EQ(sender->batch_put_from({"batched"}, {source.data()},
                                     {source.size()}, config),
              std::vector<int>{0});
    ASSERT_EQ(sender->get_into("single", destination.data(), destination.size()),
              static_cast<int64_t>(source.size()));
    EXPECT_EQ(destination, source);

    std::fill(second.begin(), second.end(), 'x');
    ASSERT_EQ(sender->batch_upsert_from_multi_buffers(
                  {"batched"}, {{second.data()}}, {{second.size()}}, config),
              std::vector<int>{0});
    ASSERT_EQ(sender->get_into("batched", destination.data(), destination.size()),
              static_cast<int64_t>(second.size()));
    EXPECT_EQ(destination, second);
    EXPECT_TRUE(AscendStoreTestPeer::PoolIsFree(*sender));
}

TEST_F(AscendStoreStagingTest, NoFHostModeRejectsMemoryOnlyReplicas) {
    ASSERT_EQ(sender->put_from("memory-only", source.data(), source.size(), {}),
              0);
    AscendStoreTestPeer::EnableNofHostBuffers(*sender);
    EXPECT_EQ(sender->batch_get_into({"memory-only"}, {destination.data()},
                                     {destination.size()}),
              std::vector<int64_t>{static_cast<int>(ErrorCode::INVALID_REPLICA)});
    EXPECT_EQ(sender->batch_upsert_from_multi_buffers(
                  {"memory-only"}, {{source.data()}}, {{source.size()}}, {}),
              std::vector<int>{static_cast<int>(ErrorCode::INVALID_PARAMS)});
}

TEST_F(AscendStoreStagingTest, NoFHostModeRequiresOnlyNoFReplicasForWrites) {
    alignas(4096) std::array<char, 4096> host{};
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    AscendStoreTestPeer::EnableNofHostBuffers(*sender);
    ASSERT_EQ(sender->register_host_pool(host.data(), host.size()), 0);

    const auto check_rejected = [&](const ReplicateConfig &config) {
        const std::vector<int> invalid{static_cast<int>(ErrorCode::INVALID_PARAMS)};
        EXPECT_EQ(sender->batch_put_from_multi_buffers(
                      {"invalid-policy"}, {{host.data()}}, {{host.size()}}, config),
                  invalid);
        EXPECT_EQ(sender->batch_upsert_from_multi_buffers(
                      {"invalid-policy"}, {{host.data()}}, {{host.size()}}, config),
                  invalid);
    };
    ReplicateConfig config;
    config.replica_counts_explicit = true;
    config.replica_num = 1;
    config.nof_replica_num = 1;
    check_rejected(config);
    config.replica_num = 0;
    config.nof_replica_num = 0;
    check_rejected(config);
    config.nof_replica_num = 1;
    config.dfs_replica_num = 1;
    check_rejected(config);

    EXPECT_EQ(sender->unregister_buffer(host.data()), 0);
}

TEST_F(AscendStoreStagingTest, RejectsInvalidAndOverlappingRegistrations) {
    const auto invalid = static_cast<int>(ErrorCode::INVALID_PARAMS);
    EXPECT_EQ(sender->register_buffer(nullptr, source.size()), invalid);
    EXPECT_EQ(sender->register_buffer(source.data(), 0), invalid);
    EXPECT_EQ(sender->register_buffer(source.data(), source.size() - 1),
              invalid);
    EXPECT_EQ(sender->register_buffer(source.data() + 1, source.size() - 1),
              invalid);
    EXPECT_EQ(sender->register_buffer(source.data(), SIZE_MAX), invalid);

    EXPECT_EQ(sender->batch_put_from_multi_buffers(
                  {"original-range"}, {{source.data()}}, {{source.size()}}),
              std::vector<int>{0});
}

TEST_F(AscendStoreStagingTest, ReadReportsPoolExhaustionAndSucceedsAfterRelease) {
    ASSERT_EQ(sender->put_from("pool-full", source.data(), source.size(), {}),
              0);
    {
        auto reservation = AscendStoreTestPeer::ReserveEntirePool(*sender);
        ASSERT_TRUE(reservation.has_value());
        EXPECT_EQ(sender->get_into("pool-full", destination.data(),
                                   destination.size()),
                  static_cast<int>(ErrorCode::NO_AVAILABLE_HANDLE));
        EXPECT_EQ(fake.h2d, 0);
    }
    ASSERT_EQ(sender->get_into("pool-full", destination.data(),
                               destination.size()),
              static_cast<int64_t>(source.size()));
    EXPECT_EQ(destination, source);
}

TEST_F(AscendStoreStagingTest, ExhaustedWriteStagingDoesNotPublishObject) {
    {
        auto reservation = AscendStoreTestPeer::ReserveEntirePool(*sender);
        ASSERT_TRUE(reservation.has_value());
        EXPECT_EQ(sender->put_from("write-pool-full", source.data(),
                                   source.size(), {}),
                  static_cast<int>(ErrorCode::NO_AVAILABLE_HANDLE));
        EXPECT_EQ(fake.d2h, 0u);
    }
    EXPECT_EQ(sender->get_into("write-pool-full", destination.data(),
                               destination.size()),
              static_cast<int>(ErrorCode::OBJECT_NOT_FOUND));
    ASSERT_EQ(sender->put_from("write-pool-full", source.data(), source.size(),
                               {}),
              0);
    EXPECT_EQ(sender->get_into("write-pool-full", destination.data(),
                               destination.size()),
              static_cast<int64_t>(source.size()));
    EXPECT_EQ(destination, source);
}

TEST_F(AscendStoreStagingTest, UpsertRejectsMissingBufferGroupWithoutWriting) {
    const std::vector<std::string> keys{"first-upsert", "second-upsert"};
    const std::vector<int> invalid(keys.size(),
                                   static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(sender->batch_upsert_from_multi_buffers(
                  keys, {{source.data()}}, {{source.size()}}, {}),
              invalid);
    EXPECT_EQ(fake.d2h, 0u);
    for (const auto &key : keys) {
        EXPECT_EQ(sender->get_into(key, destination.data(), destination.size()),
                  static_cast<int>(ErrorCode::OBJECT_NOT_FOUND));
    }
}

TEST_F(AscendStoreStagingTest, RejectsSessionAndPartialRangeOperations) {
    const std::vector<std::string> keys{"first", "second"};
    const std::vector<int> invalid(keys.size(),
                                   static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(sender->batch_get_session_start(keys), invalid);
    EXPECT_EQ(sender->batch_put_session_start(keys, {4096, 4096}, {}), invalid);
    EXPECT_EQ(sender->batch_get_into_multi_buffer_ranges(
                  keys, {{destination.data()}, {second.data()}},
                  {{4096}, {4096}}, {{1}, {0}}),
              invalid);
}

TEST_F(AscendStoreStagingTest, BatchReadRejectsMalformedSliceLists) {
    const std::vector<int> invalid{static_cast<int>(ErrorCode::INVALID_PARAMS)};
    EXPECT_EQ(sender->batch_get_into_multi_buffers(
                  {"bad"}, {{destination.data(), second.data()}}, {{4096}}, false),
              invalid);
    EXPECT_EQ(sender->batch_get_into_multi_buffers(
                  {"bad"}, {{nullptr}}, {{4096}}, false),
              invalid);
    EXPECT_EQ(sender->batch_get_into_multi_buffers(
                  {"bad"}, {{destination.data()}}, {{0}}, false),
              invalid);
    EXPECT_EQ(sender->batch_get_into_multi_buffers(
                  {"bad"}, {{destination.data()}}, {{SIZE_MAX}}, false),
              invalid);
    EXPECT_EQ(fake.h2d, 0);
}

TEST_F(AscendStoreStagingTest, LocalPoolSlicesNeedNoUserRegistration) {
    auto pool = AscendStoreTestPeer::AllocatePoolBuffer(*sender, source.size());
    ASSERT_TRUE(pool.has_value());
    std::memcpy(pool->ptr(), source.data(), source.size());
    ASSERT_EQ(sender->put_from("pool-slice", pool->ptr(), source.size(), {}), 0);
    EXPECT_EQ(sender->get_into("pool-slice", destination.data(),
                               destination.size()),
              static_cast<int64_t>(source.size()));
    EXPECT_EQ(destination, source);
}

TEST_F(AscendStoreStagingTest, AlignedAllocationRejectsInvalidGeometry) {
    EXPECT_FALSE(AscendStoreTestPeer::AllocatePoolBuffer(*sender, 0));
    EXPECT_FALSE(AscendStoreTestPeer::AllocatePoolBuffer(*sender, SIZE_MAX));
    {
        auto handle = AscendStoreTestPeer::AllocatePoolBuffer(*sender, 17);
        ASSERT_TRUE(handle.has_value());
        EXPECT_EQ(reinterpret_cast<uintptr_t>(handle->ptr()) % 4096, 0u);
        std::memset(handle->ptr(), 0x5a, 17);
    }
    EXPECT_TRUE(AscendStoreTestPeer::PoolIsFree(*sender));
}

TEST_F(AscendStoreStagingTest, BatchReadSeparatesSmallAndValidDestinations) {
    ASSERT_EQ(sender->batch_put_from({"left", "right"},
                                     {source.data(), source.data()},
                                     {source.size(), source.size()}, {}),
              (std::vector<int>{0, 0}));
    auto results = sender->batch_get_into_multi_buffers(
        {"left", "right"}, {{destination.data()}, {second.data()}},
        {{destination.size() - 1}, {second.size()}}, false);
    EXPECT_EQ(results, (std::vector<int>{
                           static_cast<int>(ErrorCode::INVALID_PARAMS),
                           static_cast<int>(source.size())}));
    EXPECT_TRUE(std::all_of(destination.begin(), destination.end(),
                            [](char byte) { return byte == 0; }));
    EXPECT_EQ(second, source);
}

TEST_F(AscendStoreStagingTest, StagingWithoutNoFRejectsHostPoolRegistration) {
    alignas(4096) std::array<char, 4096> host{};
    RealClient::SetNofRuntimeFactoryForTesting([] { return NofRuntime{}; });
    auto client = RealClient::create();
    const auto result = client->setup_real("127.0.0.1", "P2PHANDSHAKE", 0,
                                           64 << 10, "tcp", "",
                                           master.master_address());
    RealClient::SetNofRuntimeFactoryForTesting(nullptr);
    ASSERT_EQ(result, 0);
    AscendStoreTestPeer::EnableStaging(*client);
    EXPECT_EQ(client->register_host_pool(host.data(), host.size()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    ASSERT_EQ(client->register_buffer(host.data(), host.size()), 0);
    EXPECT_EQ(client->unregister_buffer(host.data()), 0);
}

TEST_F(AscendStoreStagingTest, RangeReadRequiresWholeObjectAtZeroOffsets) {
    ASSERT_EQ(sender->put_from("range", source.data(), source.size(), {}), 0);
    const auto verify_rejected = [&](size_t dst, size_t src, bool capacity) {
        auto result = AscendStoreTestPeer::ReadRange(
            *sender, destination.data(), dst, src, destination.size(), capacity);
        ASSERT_FALSE(result.has_value());
        EXPECT_EQ(result.error(), ErrorCode::INVALID_PARAMS);
    };
    verify_rejected(1, 0, true);
    verify_rejected(0, 1, true);
    verify_rejected(0, 0, false);
    EXPECT_EQ(fake.h2d, 0);

    auto full = AscendStoreTestPeer::ReadRange(
        *sender, destination.data(), 0, 0, destination.size(), true);
    ASSERT_TRUE(full.has_value());
    EXPECT_EQ(full.value(), static_cast<int64_t>(source.size()));
    EXPECT_EQ(destination, source);
}

TEST_F(AscendStoreStagingTest, StagingDisablesOtherwiseDirectMemoryReads) {
    EXPECT_TRUE(AscendStoreTestPeer::CanReadMemoryDirectly(
        *receiver, destination.data(), destination.size()));
    EXPECT_FALSE(AscendStoreTestPeer::CanReadMemoryDirectly(
        *sender, destination.data(), destination.size()));
}

TEST_F(AscendStoreStagingTest, UnregisterWaitsForActiveWrite) {
    std::promise<void> entered, release;
    fake.copy_release = release.get_future().share();
    fake.copy_entered = &entered;
    auto writing = std::async(std::launch::async, [&] {
        return sender->batch_put_from_multi_buffers({"busy"}, {{source.data()}},
                                                    {{8192}});
    });
    ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(10)),
              std::future_status::ready);
    auto unregistering = std::async(std::launch::async, [&] {
        return sender->unregister_buffer(source.data());
    });
    EXPECT_EQ(unregistering.wait_for(std::chrono::milliseconds(30)),
              std::future_status::timeout);
    release.set_value();
    EXPECT_EQ(writing.get(), std::vector<int>{0});
    EXPECT_EQ(unregistering.get(), 0);
    fake.copy_entered = nullptr;
}
TEST_F(AscendStoreStagingTest, RepeatedRegistrationNeedsMatchingUnregisters) {
    ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    ASSERT_EQ(sender->unregister_buffer(source.data()), 0);
    EXPECT_EQ(sender->batch_put_from_multi_buffers(
                  {"still-registered"}, {{source.data()}}, {{source.size()}}),
              std::vector<int>{0});
    ASSERT_EQ(sender->unregister_buffer(source.data()), 0);
    EXPECT_NE(sender->batch_put_from_multi_buffers(
                  {"unregistered"}, {{source.data()}}, {{source.size()}})[0],
              0);
}
TEST_F(AscendStoreStagingTest,
       NoFUsesDeviceRegistrationAndRetainsFailedCleanup) {
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    EXPECT_EQ(probe->device_registrations, 1);
    EXPECT_EQ(probe->host_registrations, 0);
    probe->fail_unregister = true;
    EXPECT_NE(sender->unregister_buffer(source.data()), 0);
    EXPECT_NE(sender->batch_put_from_multi_buffers(
                  {"cleanup-pending"}, {{source.data()}}, {{source.size()}})[0],
              0);
    probe->fail_unregister = false;
    EXPECT_EQ(sender->unregister_buffer(source.data()), 0);
    EXPECT_EQ(probe->unregisters, 2);
}
TEST_F(AscendStoreStagingTest, FailedDeviceRegistrationCanBeRetried) {
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);
    auto probe = std::make_shared<RegistrationProbe>();
    probe->fail_register = true;
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    EXPECT_NE(sender->register_buffer(source.data(), source.size()), 0);
    probe->fail_register = false;
    EXPECT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    EXPECT_EQ(probe->device_registrations, 2);
    EXPECT_EQ(sender->unregister_buffer(source.data()), 0);
}

TEST_F(AscendStoreStagingTest, TeardownDropsAllReferencesToRegisteredDevice) {
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    ASSERT_EQ(probe->device_registrations, 1);

    EXPECT_EQ(sender->tearDownAll(), 0);
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->tearDownAll(), 0);
    EXPECT_EQ(probe->unregisters, 1);
}

TEST_F(AscendStoreStagingTest, TeUnregisterFailureDefersNoFCleanup) {
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    alignas(4096) std::array<char, 4096> host{};
    ASSERT_EQ(sender->register_host_pool(host.data(), host.size()), 0);

    RealClient::SetTeUnregisterHookForTesting(
        [&](void *buffer) -> tl::expected<void, ErrorCode> {
            EXPECT_EQ(buffer, host.data());
            return tl::unexpected(ErrorCode::INTERNAL_ERROR);
        });
    const auto result = sender->unregister_buffer(host.data());
    RealClient::SetTeUnregisterHookForTesting(nullptr);

    EXPECT_EQ(result, static_cast<int>(ErrorCode::INTERNAL_ERROR));
    EXPECT_EQ(probe->unregisters, 0);
    EXPECT_EQ(sender->register_host_pool(host.data(), host.size()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(sender->unregister_buffer(host.data()), 0);
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->unregister_buffer(host.data()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
}

TEST_F(AscendStoreStagingTest, ParameterPlaneUsesPoolRegistrationOnlyForDdr) {
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    std::array<char, 4096> host{};
    probe->fail_host_register = true;
    EXPECT_NE(sender->register_host_pool(host.data(), host.size()), 0);
    probe->fail_host_register = false;
    ASSERT_EQ(sender->register_host_pool(host.data(), host.size()), 0);
    ASSERT_EQ(sender->register_host_pool(host.data(), host.size()), 0);
    EXPECT_EQ(probe->host_pool_registrations, 2);
    EXPECT_NE(sender->register_host_pool(source.data(), source.size()), 0);
    ASSERT_EQ(sender->unregister_buffer(host.data()), 0);
    ASSERT_EQ(sender->unregister_buffer(host.data()), 0);
}

TEST_F(AscendStoreStagingTest, DeviceRegistrationChecksDeviceAndRange) {
    alignas(4096) std::array<char, 4096> device_buffer{};
    fake.ranges.emplace_back(device_buffer.data(), device_buffer.size());
    const int invalid = static_cast<int>(ErrorCode::INVALID_PARAMS);

    fake.pointer_device_id = 7;
    EXPECT_EQ(sender->register_buffer(device_buffer.data(), device_buffer.size()),
              invalid);
    fake.pointer_device_id = -1;
    EXPECT_EQ(sender->register_buffer(device_buffer.data(), device_buffer.size() + 1),
              invalid);
    ASSERT_EQ(sender->register_buffer(device_buffer.data(), device_buffer.size()),
              0);
    EXPECT_EQ(sender->unregister_buffer(device_buffer.data()), 0);
}

TEST_F(AscendStoreStagingTest, HostRegistrationFailureIsOptionalInParameterMode) {
    alignas(4096) std::array<char, 4096> host{};
    auto probe = std::make_shared<RegistrationProbe>();
    probe->fail_host_register = true;
    AscendStoreTestPeer::EnableDirect(*sender, probe);

    ASSERT_EQ(sender->register_buffer(host.data(), host.size()), 0);
    EXPECT_EQ(probe->host_registrations, 1);
    EXPECT_EQ(probe->host_pool_registrations, 0);
    EXPECT_EQ(sender->unregister_buffer(host.data()), 0);
    EXPECT_EQ(probe->unregisters, 1);
}

TEST_F(AscendStoreStagingTest, StuckHostRegistrationBlocksUseUntilCleanup) {
    alignas(4096) std::array<char, 4096> host{};
    auto probe = std::make_shared<RegistrationProbe>();
    probe->stuck_host_registration = true;
    probe->fail_unregister = true;
    AscendStoreTestPeer::EnableDirect(*sender, probe);

    EXPECT_EQ(sender->register_buffer(host.data(), host.size()),
              static_cast<int>(ErrorCode::NOF_REGISTRATION_STUCK));
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->put_from("quarantined", host.data(), host.size(), {}),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(sender->register_buffer(host.data(), host.size()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(probe->host_registrations, 1);

    probe->fail_unregister = false;
    ASSERT_EQ(sender->unregister_buffer(host.data()), 0);
    EXPECT_EQ(probe->unregisters, 2);
    probe->stuck_host_registration = false;
    ASSERT_EQ(sender->register_buffer(host.data(), host.size()), 0);
    EXPECT_EQ(sender->unregister_buffer(host.data()), 0);
}

TEST_F(AscendStoreStagingTest, ParameterModeCanSkipTransferEngineHbmRegistration) {
    constexpr const char *name = "MC_NOF_SKIP_TE_HBM_MR";
    const char *value = std::getenv(name);
    const auto previous = value ? std::make_optional(std::string(value))
                                : std::nullopt;
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);

    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(setenv(name, "1", 1), 0);
    const int registration_result =
        sender->register_buffer(source.data(), source.size());
    if (previous) {
        EXPECT_EQ(setenv(name, previous->c_str(), 1), 0);
    } else {
        EXPECT_EQ(unsetenv(name), 0);
    }
    ASSERT_EQ(registration_result, 0);

    int te_unregisters = 0;
    RealClient::SetTeUnregisterHookForTesting(
        [&](void *) -> tl::expected<void, ErrorCode> {
            ++te_unregisters;
            return {};
        });
    const int unregister_result = sender->unregister_buffer(source.data());
    RealClient::SetTeUnregisterHookForTesting(nullptr);
    EXPECT_EQ(unregister_result, 0);
    EXPECT_EQ(te_unregisters, 0);
    EXPECT_EQ(probe->device_registrations, 1);
    EXPECT_EQ(probe->unregisters, 1);
}

TEST_F(AscendStoreStagingTest, NoFCleanupDoesNotSkipAscendRegistrationProtocol) {
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    EXPECT_EQ(AscendStoreTestPeer::CleanupNoFRegistrations(*sender),
              ErrorCode::INTERNAL_ERROR);
    EXPECT_EQ(probe->unregisters, 0);

    ASSERT_EQ(sender->tearDownAll(), 0);
    EXPECT_EQ(probe->unregisters, 3);
    EXPECT_EQ(AscendStoreTestPeer::CleanupNoFRegistrations(*sender), ErrorCode::OK);
}

TEST_F(AscendStoreStagingTest, TeardownReportsUnconfirmedNoFCleanup) {
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(sender->register_buffer(source.data(), source.size()), 0);
    probe->fail_unregister = true;

    EXPECT_EQ(sender->tearDownAll(), static_cast<int>(ErrorCode::INTERNAL_ERROR));
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->tearDownAll(), static_cast<int>(ErrorCode::INTERNAL_ERROR));
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->setup_real("127.0.0.1", "P2PHANDSHAKE", 0, 64 << 10,
                                 "tcp", "", master.master_address()),
              static_cast<int>(ErrorCode::INTERNAL_ERROR));
}

TEST_F(AscendStoreStagingTest, TeardownReleasesRegisteredLocalNoFPool) {
    for (auto *ptr : {source.data(), destination.data(), second.data()})
        ASSERT_EQ(sender->unregister_buffer(ptr), 0);
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(AscendStoreTestPeer::RegisterLocalPoolForNoF(*sender),
              ErrorCode::OK);
    ASSERT_EQ(probe->host_pool_registrations, 1);

    EXPECT_EQ(sender->tearDownAll(), 0);
    EXPECT_EQ(probe->unregisters, 1);
    EXPECT_EQ(sender->tearDownAll(), 0);
    EXPECT_EQ(probe->unregisters, 1);
}

TEST_F(AscendStoreStagingTest, NoFHostModeRejectsUnregisteredDeviceBuffers) {
    auto probe = std::make_shared<RegistrationProbe>();
    AscendStoreTestPeer::EnableDirect(*sender, probe);
    ASSERT_EQ(sender->unregister_buffer(destination.data()), 0);
    const int prior_registrations = probe->device_registrations;
    AscendStoreTestPeer::EnableNofHostBuffers(*sender);

    EXPECT_EQ(sender->register_buffer(destination.data(), destination.size()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(sender->register_host_pool(destination.data(), destination.size()),
              static_cast<int>(ErrorCode::INVALID_PARAMS));
    EXPECT_EQ(probe->device_registrations, prior_registrations);
    EXPECT_EQ(probe->host_registrations, 0);
}

#ifdef USE_NOF
class HostRoundTripInitiator final : public RegistrationProbe {
   public:
    void *source{nullptr}, *destination{nullptr};
    std::array<char, 4096> storage{};
    bool vector_io{false};
    int vector_writes{0};
    bool fail_open{false};
    bool fail_read{false};

    NofCapabilities GetCapabilities() const override {
        return {.supports_sgl = vector_io};
    }

    NofSegmentHandle *OpenSegment(const std::string &) override {
        return fail_open ? nullptr
                         : reinterpret_cast<NofSegmentHandle *>(&handle_);
    }
    int SubmitIO(NofSegmentHandle *, void *buffer, uint64_t, uint64_t bytes,
                 NofIOOp op, NofIOAdaptor *adaptor) override {
        if (bytes != storage.size() || pending_) return -EINVAL;
        if (op == NofIOOp::kWrite && buffer == source) {
            std::memcpy(storage.data(), buffer, bytes);
        } else if (op == NofIOOp::kRead && buffer == destination) {
            if (fail_read) return -ENOMEM;
            std::memcpy(buffer, storage.data(), bytes);
        } else {
            return -EINVAL;
        }
        pending_ = adaptor;
        return 0;
    }
    int SubmitIOV(NofSegmentHandle *, const std::shared_ptr<const NofSgl> &sgl,
                  uint64_t, uint64_t bytes, NofIOOp op, NofIOAdaptor *adaptor,
                  size_t buffer_offset) override {
        if (!vector_io || pending_ || op != NofIOOp::kWrite ||
            bytes != storage.size() || buffer_offset != 0 ||
            !sgl || sgl->BufferCount() != 2)
            return -EINVAL;
        NofSglCursor cursor(sgl, buffer_offset, bytes);
        cursor.Reset(0);
        void *first = nullptr, *second = nullptr;
        uint32_t first_size = 0, second_size = 0;
        if (cursor.Next(&first, &first_size) != 0 || first_size != bytes / 2 ||
            cursor.Next(&second, &second_size) != 0 || second_size != bytes / 2)
            return -EINVAL;
        std::memcpy(storage.data(), first, first_size);
        std::memcpy(storage.data() + first_size, second, second_size);
        ++vector_writes;
        pending_ = adaptor;
        return 0;
    }
    int64_t PollCompletion(NofSegmentHandle *, uint32_t) override {
        if (!pending_) return 0;
        auto *adaptor = pending_;
        pending_ = nullptr;
        adaptor->cb(adaptor->ctx, NofIOCompletion{.success = true});
        return 1;
    }

   private:
    uint64_t handle_{0};
    NofIOAdaptor *pending_{nullptr};
};

TEST_F(AscendStoreStagingTest, NoFDeviceSlicesUseVectorIoForDisjointBuffers) {
    constexpr size_t block = 4096;
    alignas(block) std::array<char, 3 * block> device_buffer{};
    alignas(block) std::array<char, block> host_buffer{};
    fake.ranges.emplace_back(device_buffer.data(), device_buffer.size());
    std::fill_n(device_buffer.begin(), block, 'a');

    TransferEngine engine;
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "127.0.0.1", "127.0.0.1", 0), 0);
    std::shared_ptr<StorageBackend> backend;
    auto initiator = std::make_shared<HostRoundTripInitiator>();
    initiator->source = device_buffer.data();
    TransferSubmitter submitter(engine, backend, "127.0.0.1", nullptr, 0,
                                initiator);
    Replica::Descriptor replica{};
    replica.status = ReplicaStatus::COMPLETE;
    replica.descriptor_variant = NoFDescriptor{
        {block, 0, "nof", "mock-nof-endpoint"}, block, block};

    std::vector<Slice> mixed{{device_buffer.data(), block / 2},
                             {host_buffer.data(), block / 2}};
    EXPECT_FALSE(submitter.submit(replica, mixed, TransferRequest::WRITE));

    std::vector<Slice> disjoint{{device_buffer.data(), block / 2},
                                {device_buffer.data() + block, block / 2}};
    EXPECT_FALSE(submitter.submit(replica, disjoint, TransferRequest::WRITE));

    std::vector<Slice> unaligned{{device_buffer.data() + 1, block}};
    EXPECT_FALSE(submitter.submit(replica, unaligned, TransferRequest::WRITE));
    EXPECT_EQ(initiator->storage.front(), '\0');

    std::vector<Slice> contiguous{{device_buffer.data(), block / 2},
                                  {device_buffer.data() + block / 2, block / 2}};
    auto write = submitter.submit(replica, contiguous, TransferRequest::WRITE);
    ASSERT_TRUE(write.has_value());
    ASSERT_EQ(write->get(), ErrorCode::OK);
    EXPECT_TRUE(std::equal(initiator->storage.begin(), initiator->storage.end(),
                           device_buffer.begin()));

    initiator->vector_io = true;
    std::vector<Slice> unaligned_vector{
        {device_buffer.data(), block / 2},
        {device_buffer.data() + block + 1, block / 2}};
    EXPECT_FALSE(
        submitter.submit(replica, unaligned_vector, TransferRequest::WRITE));
    EXPECT_EQ(initiator->vector_writes, 0);

    std::fill_n(device_buffer.begin() + block, block / 2, 'b');
    auto vector_write =
        submitter.submit(replica, disjoint, TransferRequest::WRITE);
    ASSERT_TRUE(vector_write.has_value());
    ASSERT_EQ(vector_write->get(), ErrorCode::OK);
    EXPECT_EQ(initiator->vector_writes, 1);
    EXPECT_TRUE(std::all_of(initiator->storage.begin(),
                            initiator->storage.begin() + block / 2,
                            [](char byte) { return byte == 'a'; }));
    EXPECT_TRUE(std::all_of(initiator->storage.begin() + block / 2,
                            initiator->storage.end(),
                            [](char byte) { return byte == 'b'; }));
}

TEST(AscendNofHostBuffersTest, ChecksReplicaGeometryBeforeNoFSubmission) {
    constexpr size_t block = 4096;
    TransferEngine engine;
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "127.0.0.1", "127.0.0.1", 0), 0);
    std::shared_ptr<StorageBackend> backend;
    auto initiator = std::make_shared<HostRoundTripInitiator>();
    TransferSubmitter submitter(engine, backend, "127.0.0.1", nullptr, 0,
                                initiator);

    Replica::Descriptor replica{};
    replica.status = ReplicaStatus::COMPLETE;
    replica.descriptor_variant = NoFDescriptor{
        {block, 0, "nof", "mock-nof-endpoint"}, block - 1, block};
    auto &nof = replica.get_nof_descriptor();
    auto result = submitter.GetNofIoRequirements(replica, block - 1);
    ASSERT_TRUE(result.has_value());
    EXPECT_EQ(result->block_size, block);
    EXPECT_EQ(result->buffer_alignment, block);
    EXPECT_NE(result->segment, nullptr);

    const auto expect_error = [&](size_t size, ErrorCode error) {
        const auto rejected = submitter.GetNofIoRequirements(replica, size);
        ASSERT_FALSE(rejected.has_value());
        EXPECT_EQ(rejected.error(), error);
    };
    expect_error(0, ErrorCode::INVALID_PARAMS);
    expect_error(block, ErrorCode::INVALID_PARAMS);
    initiator->fail_open = true;
    expect_error(block - 1, ErrorCode::TRANSFER_FAIL);
    initiator->fail_open = false;
    nof.block_size = block / 2;
    expect_error(block - 1, ErrorCode::INVALID_PARAMS);
    nof.block_size = block;
    nof.buffer_descriptor.buffer_address_ = 1;
    expect_error(block - 1, ErrorCode::INVALID_PARAMS);
    nof.buffer_descriptor.buffer_address_ = 0;
    nof.buffer_descriptor.size_ = block - 1;
    expect_error(block - 1, ErrorCode::INVALID_PARAMS);

    nof.buffer_descriptor.size_ = block;
    initiator->vector_io = true;
    alignas(block) std::array<char, block> host{};
    std::vector<Slice> unaligned{{host.data() + 1, block - 1}};
    EXPECT_FALSE(submitter.submit(replica, unaligned, TransferRequest::WRITE));
    // This initiator cannot supply padding for a partial final block.
    std::vector<Slice> short_write{{host.data(), block - 1}};
    EXPECT_FALSE(submitter.submit(replica, short_write, TransferRequest::WRITE));
    EXPECT_EQ(initiator->vector_writes, 0);
    EXPECT_EQ(initiator->storage.front(), '\0');
}

TEST(AscendNofHostBuffersTest, NonSglBackendRequiresContiguousHostSlices) {
    constexpr size_t block = 4096;
    alignas(block) std::array<char, 2 * block> host{};
    std::fill_n(host.begin(), block, 'h');
    TransferEngine engine;
    ASSERT_EQ(engine.init("P2PHANDSHAKE", "127.0.0.1", "127.0.0.1", 0), 0);
    std::shared_ptr<StorageBackend> backend;
    auto initiator = std::make_shared<HostRoundTripInitiator>();
    initiator->source = host.data();
    TransferSubmitter submitter(engine, backend, "127.0.0.1", nullptr, 0,
                                initiator);
    Replica::Descriptor replica{};
    replica.status = ReplicaStatus::COMPLETE;
    replica.descriptor_variant = NoFDescriptor{
        {block, 0, "nof", "mock-nof-endpoint"}, block, block};

    std::vector<Slice> too_short{{host.data(), block / 2}};
    EXPECT_FALSE(submitter.submit(replica, too_short, TransferRequest::WRITE));
    std::vector<Slice> disjoint{{host.data(), block / 2},
                               {host.data() + block, block / 2}};
    EXPECT_FALSE(submitter.submit(replica, disjoint, TransferRequest::WRITE));
    EXPECT_EQ(initiator->storage.front(), '\0');

    std::vector<Slice> contiguous{{host.data(), block / 2},
                                 {host.data() + block / 2, block / 2}};
    auto write = submitter.submit(replica, contiguous, TransferRequest::WRITE);
    ASSERT_TRUE(write.has_value());
    ASSERT_EQ(write->get(), ErrorCode::OK);
    EXPECT_TRUE(std::equal(initiator->storage.begin(), initiator->storage.end(),
                           host.begin()));
    EXPECT_EQ(initiator->vector_writes, 0);
}

void CheckNoFHostBufferRoundTrip() {
    testing::InProcMaster master;
    ASSERT_TRUE(master.Start(InProcMasterConfigBuilder().build()));
    auto initiator = std::make_shared<HostRoundTripInitiator>();
    NoFSegment segment;
    segment.id = generate_uuid();
    segment.name = "mock-ssd";
    segment.base = 0;
    segment.size = 16 << 20;
    segment.te_endpoint = "mock-nof-endpoint";
    segment.block_size = initiator->GetBlockSize(nullptr);
    ASSERT_TRUE(master.service()
                    ->MountNoFSegment(segment, generate_uuid())
                    .has_value());

    alignas(4096) std::array<char, 4096> source{}, destination{};
    source.fill('x');
    initiator->source = source.data();
    initiator->destination = destination.data();
    struct FactoryReset {
        ~FactoryReset() { RealClient::SetNofRuntimeFactoryForTesting(nullptr); }
    } factory_reset;
    RealClient::SetNofRuntimeFactoryForTesting([initiator] {
        return NofRuntime{initiator, std::make_shared<SystemDmaAllocator>()};
    });
    auto client = RealClient::create();
    ASSERT_EQ(client->setup_real("127.0.0.1", "P2PHANDSHAKE", 0, 0, "tcp", "",
                                 master.master_address()),
              0);
    AscendStoreTestPeer::EnableNofHostBuffers(*client);

    initiator->fail_host_register = true;
    ASSERT_NE(client->register_buffer(source.data(), source.size()), 0);
    initiator->fail_host_register = false;
    ASSERT_EQ(client->register_host_pool(source.data(), source.size()), 0);
    EXPECT_EQ(initiator->host_pool_registrations, 1);
    ASSERT_EQ(client->register_buffer(destination.data(), destination.size()),
              0);
    EXPECT_NE(client->put_from("memory", source.data(), source.size(), {}), 0);

    ReplicateConfig config;
    config.replica_num = 0;
    config.nof_replica_num = 1;
    config.replica_counts_explicit = true;
    ASSERT_EQ(client->batch_put_from({"kv"}, {source.data()}, {source.size()},
                                     config),
              std::vector<int>{0});
    initiator->fail_read = true;
    auto failed = client->batch_get_into({"kv"}, {destination.data()},
                                         {destination.size()});
    ASSERT_EQ(failed.size(), 1u);
    EXPECT_LT(failed.front(), 0);
    EXPECT_EQ(destination.front(), '\0');
    initiator->fail_read = false;
    ASSERT_EQ(client->batch_get_into({"kv"}, {destination.data()},
                                     {destination.size()}),
              std::vector<int64_t>{4096});
    EXPECT_EQ(source, destination);
    EXPECT_EQ(client->get_into("kv", destination.data(), destination.size()),
              4096);
    EXPECT_LT(
        client->get_into("kv", destination.data() + 1, destination.size()), 0);
    ASSERT_EQ(client->unregister_buffer(destination.data()), 0);
    EXPECT_LT(client->get_into("kv", destination.data(), destination.size()),
              0);
    EXPECT_EQ(client->tearDownAll(), 0);
}

TEST(AscendNofHostBuffersTest, ReusesRegisteredBuffersWithoutStaging) {
    CheckNoFHostBufferRoundTrip();
}

#if GTEST_HAS_DEATH_TEST
TEST(AscendNofHostBuffersDeathTest, DebugModeReportsCompletedHostRead) {
    EXPECT_EXIT(
        {
            if (setenv("MC_NOF_DEBUG", "1", 1) != 0 ||
                setenv("MC_STORE_NOF_HOST_STAGING", "0", 1) != 0)
                std::exit(1);
            FLAGS_logtostderr = true;
            CheckNoFHostBufferRoundTrip();
            std::exit(::testing::Test::HasFailure() ? 1 : 0);
        },
        ::testing::ExitedWithCode(0), "NoF host read completed");
}
#endif
#endif
}  // namespace
}  // namespace mooncake

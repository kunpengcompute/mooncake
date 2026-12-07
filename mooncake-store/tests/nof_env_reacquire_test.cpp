// Regression test for the SpdkEnvGuard reacquire failure: SPDK v23.01.1
// rejects a non-NULL-opts spdk_env_init after spdk_env_fini with -EINVAL, so
// finalizing the env on last release broke every later Acquire() in the
// process. The env must stay pinned until process exit.
//
// This sequence never calls RegisterMemory, so the NofRegistryBundle env pin
// cannot mask the failure. Requires a working SPDK env (hugepages); skips
// when the first acquisition already fails (e.g. CI containers).

#include <gtest/gtest.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>

#include "nof/spdk_initiator.h"

namespace mooncake {
namespace {

TEST(SpdkInitiatorTest, InvalidArgumentsDoNotRequireAnSpdkEnvironment) {
    SpdkInitiator initiator;
    std::array<char, 4096> buffer{};
    EXPECT_EQ(initiator.RegisterMemory(nullptr, buffer.size()),
              ErrorCode::INVALID_PARAMS);
    EXPECT_EQ(initiator.RegisterHostPool(buffer.data(), 0),
              ErrorCode::INVALID_PARAMS);
    EXPECT_EQ(initiator.RegisterDeviceMemory(nullptr, buffer.size()),
              ErrorCode::INVALID_PARAMS);

    NofIOAdaptor adaptor{};
    NofSglIOAdaptor sgl_adaptor{};
    EXPECT_EQ(initiator.SubmitIO(nullptr, buffer.data(), 0, buffer.size(),
                                 NofIOOp::kRead, &adaptor),
              -EINVAL);
    EXPECT_EQ(initiator.SubmitIOV(nullptr, 0, buffer.size(), NofIOOp::kRead,
                                  &sgl_adaptor),
              -EINVAL);
    const NofBuffer buffers[] = {{buffer.data(), buffer.size()}};
    auto sgl = initiator.PrepareIOV(buffers);
    ASSERT_TRUE(sgl);
    EXPECT_EQ(initiator.SubmitIOV(nullptr, sgl, 0,
                                  buffer.size(), NofIOOp::kWrite, &adaptor),
              -EINVAL);
    EXPECT_EQ(initiator.PollCompletion(nullptr, 1), -EINVAL);

    void* padding = nullptr;
    std::shared_ptr<void> owner;
    EXPECT_EQ(initiator.AcquirePadding(0, true, &padding, &owner), -EINVAL);
    EXPECT_EQ(padding, nullptr);
    EXPECT_FALSE(owner);
    const auto capabilities = initiator.GetCapabilities();
    EXPECT_TRUE(capabilities.supports_sgl);
    EXPECT_EQ(capabilities.dma_alignment, 4u);
}

TEST(SpdkInitiatorTest, ControllerKeySeparatesSourceAddressesButNotNamespaces) {
    const std::string endpoint =
        "trtype:RDMA adrfam:IPv4 traddr:192.0.2.10 trsvcid:4420 "
        "subnqn:nqn.2016-06.io.spdk:cnode1";
    SpdkInitiator automatic;
    SpdkInitiator first("192.0.2.11");
    SpdkInitiator second("192.0.2.12");
    const auto first_key = first.GetControllerKey(endpoint + " ns:1");
    const auto second_key = second.GetControllerKey(endpoint + " ns:1");
    ASSERT_FALSE(first_key.empty());
    ASSERT_FALSE(second_key.empty());
    EXPECT_EQ(first_key, first.GetControllerKey(endpoint + " ns:2"));
    EXPECT_NE(first_key, second_key);
    EXPECT_NE(first_key, automatic.GetControllerKey(endpoint + " ns:1"));
    EXPECT_TRUE(first.GetControllerKey(endpoint + " ns:invalid").empty());
}

TEST(SpdkInitiatorTest, UnknownControllerAndMissingHandleAreSafe) {
    SpdkInitiator initiator("192.0.2.11");
    const std::string endpoint =
        "trtype:RDMA adrfam:IPv4 traddr:192.0.2.10 trsvcid:4420 "
        "subnqn:nqn.2016-06.io.spdk:cnode1 ns:1";
    ASSERT_FALSE(initiator.GetControllerKey(endpoint).empty());
    EXPECT_TRUE(initiator.GetActiveNamespaces(endpoint).empty());
    initiator.InvalidateController(endpoint);
    initiator.CloseSegment(endpoint);
    EXPECT_TRUE(initiator.GetActiveNamespaces(endpoint).empty());
    EXPECT_EQ(initiator.PollAdminCompletions(nullptr), -ENXIO);
    EXPECT_TRUE(initiator.AbortSegment(nullptr));
}

TEST(SpdkInitiatorTest, ProbeRejectsMalformedNamespaceBeforeConnecting) {
    SpdkInitiator initiator;
    std::string reason;
    const std::string endpoint =
        "trtype:RDMA adrfam:IPv4 traddr:192.0.2.10 trsvcid:4420 "
        "subnqn:nqn.2016-06.io.spdk:cnode1 ns:invalid";
    EXPECT_FALSE(initiator.ProbeSegment(endpoint, 10, &reason));
    if (reason == "spdk_env_init_fail") GTEST_SKIP() << "SPDK env unavailable";
    EXPECT_EQ(reason, "open_fail");
}

TEST(SpdkInitiatorTest, RejectsOddHostPoolRegistrationSpan) {
    SpdkInitiator initiator;
    if (!initiator.GetCapabilities().requires_memory_registration)
        GTEST_SKIP() << "SPDK build has no Host MR support";

    SpdkDmaAllocator allocator;
    void* buffer = allocator.Alloc(4096, 4096);
    if (!buffer) GTEST_SKIP() << "SPDK DMA allocation unavailable";
    const auto release = [&allocator](void* ptr) { allocator.Free(ptr); };
    std::unique_ptr<void, decltype(release)> owner(buffer, release);

    constexpr const char* name = "MC_NOF_HOST_MR_SIZE_MB";
    const char* value = std::getenv(name);
    const auto previous = value ? std::make_optional(std::string(value))
                                : std::nullopt;
    ASSERT_EQ(setenv(name, "3", 1), 0);
    const auto result = initiator.RegisterHostPool(buffer, 4096);
    if (previous) {
        EXPECT_EQ(setenv(name, previous->c_str(), 1), 0);
    } else {
        EXPECT_EQ(unsetenv(name), 0);
    }
    EXPECT_EQ(result, ErrorCode::INVALID_PARAMS);
    if (result == ErrorCode::OK || result == ErrorCode::NOF_REGISTRATION_STUCK) {
        const auto cleanup = initiator.UnregisterMemory(buffer);
        EXPECT_EQ(cleanup, ErrorCode::OK);
        if (cleanup != ErrorCode::OK) (void)owner.release();
    }
}

TEST(SpdkInitiatorTest, WritePaddingIsZeroAndReadSlotsAreExclusive) {
    SpdkInitiator initiator;
    void *write = nullptr, *first_read = nullptr, *second_read = nullptr;
    std::shared_ptr<void> write_owner, first_read_owner, second_read_owner;
    const int rc = initiator.AcquirePadding(4096, true, &write, &write_owner);
    if (rc == -ENOMEM) GTEST_SKIP() << "SPDK DMA allocation unavailable";
    ASSERT_EQ(rc, 0);
    ASSERT_NE(write, nullptr);
    const auto* bytes = static_cast<const unsigned char*>(write);
    EXPECT_TRUE(std::all_of(bytes, bytes + 4096,
                            [](unsigned char byte) { return byte == 0; }));
    ASSERT_EQ(initiator.AcquirePadding(17, false, &first_read, &first_read_owner),
              0);
    ASSERT_EQ(initiator.AcquirePadding(17, false, &second_read,
                                       &second_read_owner),
              0);
    EXPECT_NE(first_read, second_read);
    EXPECT_NE(first_read, write);
    EXPECT_NE(second_read, write);
    first_read_owner.reset();
    void* reused = nullptr;
    std::shared_ptr<void> reused_owner;
    ASSERT_EQ(initiator.AcquirePadding(17, false, &reused, &reused_owner), 0);
    EXPECT_EQ(reused, first_read);
    EXPECT_EQ(initiator.AcquirePadding(4097, true, &reused, &reused_owner),
              -E2BIG);
}

TEST(NofEnvReacquireTest, DmaAllocatorReacquiresEnvAfterLastRelease) {
    {
        SpdkDmaAllocator first;
        void* p = first.Alloc(4096, 4096);
        if (p == nullptr) {
            GTEST_SKIP() << "SPDK env unavailable (no hugepages?); skipping";
        }
        first.Free(p);
    }  // last env reference released here, no registration pin exists

    SpdkDmaAllocator second;
    void* p = second.Alloc(4096, 4096);
    EXPECT_NE(p, nullptr)
        << "SPDK env could not be reacquired after the last reference was "
           "released";
    if (p != nullptr) {
        second.Free(p);
    }
}

TEST(NofEnvReacquireTest, ConcurrentAllocatorsShareOneEnv) {
    SpdkDmaAllocator first;
    void* p = first.Alloc(4096, 4096);
    if (p == nullptr) {
        GTEST_SKIP() << "SPDK env unavailable (no hugepages?); skipping";
    }

    // A second allocator created while the first is alive must reuse the same
    // process-global env, and freeing through one must not disturb the other.
    SpdkDmaAllocator second;
    void* q = second.Alloc(4096, 4096);
    EXPECT_NE(q, nullptr);
    first.Free(p);
    if (q != nullptr) {
        second.Free(q);
    }
}

}  // namespace
}  // namespace mooncake

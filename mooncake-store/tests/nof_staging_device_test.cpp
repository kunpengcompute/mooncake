#include "nof_staging_device.h"

#include <gtest/gtest.h>

#include <array>
#include <chrono>
#include <limits>
#include <thread>

#ifndef _WIN32
#include <algorithm>
#include <cerrno>
#include <memory>
#include <new>
#include <unordered_set>
#include <vector>

#include "nof/padding_buffer_pool.h"
#endif
#include "nof_read_completion.h"
#include "nof_staging_layout.h"

namespace mooncake::nof_staging {
namespace {

const void* Address(uintptr_t value) {
    return reinterpret_cast<const void*>(value);
}

TEST(NofStagingDeviceTest, StrictSwitchParsing) {
    ASSERT_EQ(ParseEnableFlag(nullptr), false);
    ASSERT_EQ(ParseEnableFlag("0"), false);
    ASSERT_EQ(ParseEnableFlag("1"), true);
    EXPECT_FALSE(ParseEnableFlag("").has_value());
    EXPECT_FALSE(ParseEnableFlag("true").has_value());
    EXPECT_FALSE(ParseEnableFlag("01").has_value());
    EXPECT_FALSE(ParseEnableFlag(" 1").has_value());
}

TEST(NofStagingDeviceTest, RegistryExactIdempotenceAndConflicts) {
    RegionRegistry registry;
    Device device{Backend::Cuda, 2};
    ASSERT_TRUE(registry.Insert(Address(4096), 1024, device));
    EXPECT_TRUE(registry.Insert(Address(4096), 1024, device));
    EXPECT_TRUE(registry.HasExact(Address(4096), 1024, device));
    EXPECT_EQ(registry.size(), 1u);
    EXPECT_FALSE(registry.Insert(Address(4096), 512, device));
    EXPECT_FALSE(registry.Insert(Address(4096), 1024, {Backend::Cuda, 3}));
    EXPECT_FALSE(registry.Insert(Address(4096), 1024, {Backend::Ascend, 2}));
    EXPECT_FALSE(registry.Insert(Address(4000), 128, device));
    EXPECT_FALSE(registry.Insert(Address(5000), 128, device));
    EXPECT_FALSE(registry.Insert(Address(3000), 3000, device));
    EXPECT_TRUE(registry.Insert(Address(5120), 256, device));
    EXPECT_TRUE(registry.Insert(Address(3072), 1024, device));
    EXPECT_EQ(registry.size(), 3u);
}

TEST(NofStagingDeviceTest, RegistryContainsWholeSliceInOneRegion) {
    RegionRegistry registry;
    Device device{Backend::Ascend, 1};
    ASSERT_TRUE(registry.Insert(Address(4096), 1024, device));
    ASSERT_TRUE(registry.Insert(Address(5120), 1024, device));
    ASSERT_TRUE(registry.Find(Address(4096), 1024));
    EXPECT_EQ(registry.Find(Address(4096), 1024)->id, 1);
    EXPECT_TRUE(registry.Find(Address(4097), 1023));
    EXPECT_TRUE(registry.Find(Address(5119), 1));
    EXPECT_FALSE(registry.Find(Address(5119), 2));
    EXPECT_FALSE(registry.Find(Address(4095), 2));
    EXPECT_FALSE(registry.Find(Address(4096), 1025));
    EXPECT_FALSE(registry.Find(Address(4096), 0));
    EXPECT_FALSE(registry.Erase(Address(4097)));
    EXPECT_TRUE(registry.Erase(Address(4096)));
    EXPECT_FALSE(registry.Find(Address(4096), 1));
    EXPECT_TRUE(registry.Find(Address(5120), 1));
    registry.Clear();
    EXPECT_EQ(registry.size(), 0u);
}

TEST(NofStagingDeviceTest, AscendIdentityIncludesApplicationContext) {
    RegionRegistry registry;
    Device original{Backend::Ascend, 1, reinterpret_cast<void*>(16), 7};
    ASSERT_TRUE(registry.Insert(Address(4096), 1024, original));
    EXPECT_TRUE(registry.Insert(Address(4096), 1024, original));
    Device other_context = original;
    other_context.context = reinterpret_cast<void*>(32);
    EXPECT_FALSE(registry.Insert(Address(4096), 1024, other_context));
    EXPECT_FALSE(registry.HasExact(Address(4096), 1024, other_context));
    Device other_location = original;
    other_location.memory_location_id = 8;
    EXPECT_FALSE(registry.Insert(Address(4096), 1024, other_location));
    ASSERT_TRUE(registry.Find(Address(4096), 1024));
    EXPECT_TRUE(*registry.Find(Address(4096), 1024) == original);
}

TEST(NofStagingDeviceTest, InvalidAndOverflowingRanges) {
    RegionRegistry registry;
    Device device{Backend::Cuda, 0};
    constexpr auto max = std::numeric_limits<uintptr_t>::max();
    EXPECT_FALSE(registry.Insert(nullptr, 1, device));
    EXPECT_FALSE(registry.Insert(Address(1024), 0, device));
    EXPECT_FALSE(registry.Insert(Address(max - 8), 9, device));
    EXPECT_FALSE(registry.Insert(Address(1024), 1, {}));
    EXPECT_FALSE(registry.Insert(Address(1024), 1, {Backend::Cuda, -1}));
    EXPECT_TRUE(registry.Insert(Address(max - 8), 8, device));
    EXPECT_TRUE(registry.Find(Address(max - 1), 1));
    EXPECT_FALSE(registry.Find(Address(max - 1), 2));
    EXPECT_FALSE(DetectDeviceRange(nullptr, 64));
    EXPECT_FALSE(DetectDeviceRange(Address(max - 8), 9));
}

TEST(NofStagingDeviceTest, HostCopiesWorkButUnsupportedDevicesFail) {
    constexpr size_t kCopySize = 64;
    std::array<unsigned char, kCopySize> source{};
    std::array<unsigned char, kCopySize> destination{};
    source.fill(42);
    CopySlice host{destination.data(), source.data(), source.size(),
                   std::nullopt};
    EXPECT_TRUE(Copy(&host, 1, true));
    EXPECT_EQ(destination, source);
    destination.fill(0);
    Device unsupported;
    EXPECT_FALSE(DetectDeviceRange(source.data(), source.size()));
    EXPECT_FALSE(CopyToHost(destination.data(), source.data(), source.size(),
                            unsupported));
    EXPECT_FALSE(CopyFromHost(destination.data(), source.data(), source.size(),
                              unsupported));
    EXPECT_EQ(destination[0], 0);
    EXPECT_FALSE(
        CopyToHost(nullptr, source.data(), source.size(), unsupported));
}

TEST(NofStagingCoverageTest, HostLayoutKeepsLogicalPayloadSeparateFromGaps) {
    HostLayout layout;
    EXPECT_EQ(layout.Append(17, 1), 0u);
    EXPECT_EQ(layout.Append(23, 64), 64u);
    EXPECT_EQ(layout.Append(5, 1), 87u);
    EXPECT_EQ(layout.span(), 92u);
    EXPECT_FALSE(layout.Append(9, 0));
    EXPECT_FALSE(layout.Append(0, 64));
    EXPECT_EQ(layout.span(), 92u);

    constexpr auto max_size = std::numeric_limits<size_t>::max();
    HostLayout padding_overflow;
    ASSERT_EQ(padding_overflow.Append(max_size, 1), 0u);
    EXPECT_FALSE(padding_overflow.Append(1, 64));
    EXPECT_EQ(padding_overflow.span(), max_size);

    HostLayout payload_overflow;
    ASSERT_EQ(payload_overflow.Append(64, 64), 0u);
    EXPECT_FALSE(payload_overflow.Append(max_size, 64));
    EXPECT_EQ(payload_overflow.span(), 64u);

    EXPECT_EQ(CommonAlignment(4096, 64), 4096u);
    EXPECT_EQ(CommonAlignment(192, 128), 384u);
    EXPECT_FALSE(CommonAlignment(0, 64));
    EXPECT_FALSE(CommonAlignment(128, 0));
    EXPECT_FALSE(CommonAlignment(max_size, 2));
}

#ifndef _WIN32
class PaddingTestAllocator final : public DmaBufferAllocator {
   public:
    void* Alloc(size_t size, size_t alignment, int /*socket_id*/) override {
        ++allocations;
        if (fail_allocation) return nullptr;
        EXPECT_EQ(alignment, 4096u);
        void* ptr = ::operator new(size, std::align_val_t{4096}, std::nothrow);
        // The zero slot must be initialized by the pool, rather than relying
        // on an allocator that returns freshly zeroed DMA memory.
        if (ptr != nullptr) {
            std::fill_n(static_cast<unsigned char*>(ptr), size, 0xa5);
        }
        return ptr;
    }

    void Free(void* ptr) override {
        if (ptr != nullptr) {
            ++frees;
            ::operator delete(ptr, std::align_val_t{4096});
        }
    }

    bool fail_allocation = false;
    size_t allocations = 0;
    size_t frees = 0;
};

TEST(NofStagingCoverageTest, WritePaddingSharesZeroSlotAndRetainsAllocator) {
    auto allocator = std::make_shared<PaddingTestAllocator>();
    auto pool = std::make_shared<NofPaddingPool>(allocator);
    void* ptr = nullptr;
    std::shared_ptr<void> write_owner;
    EXPECT_EQ(pool->Acquire(1, true, nullptr, &write_owner), -EINVAL);
    EXPECT_EQ(pool->Acquire(1, true, &ptr, nullptr), -EINVAL);
    EXPECT_EQ(pool->Acquire(0, true, &ptr, &write_owner), -EINVAL);
    EXPECT_EQ(allocator->allocations, 0u);

    allocator->fail_allocation = true;
    EXPECT_EQ(pool->Acquire(4, true, &ptr, &write_owner), -ENOMEM);
    EXPECT_EQ(ptr, nullptr);
    EXPECT_FALSE(write_owner);
    allocator->fail_allocation = false;
    EXPECT_EQ(pool->Acquire(4097, true, &ptr, &write_owner), -E2BIG);
    ASSERT_EQ(pool->Acquire(4096, true, &ptr, &write_owner), 0);
    const auto* zeroes = static_cast<const unsigned char*>(ptr);
    ASSERT_NE(zeroes, nullptr);
    EXPECT_TRUE(
        std::all_of(zeroes, zeroes + 4096, [](auto c) { return c == 0; }));

    std::shared_ptr<void> second_owner;
    void* second_ptr = nullptr;
    ASSERT_EQ(pool->Acquire(512, true, &second_ptr, &second_owner), 0);
    EXPECT_EQ(second_ptr, ptr);
    EXPECT_EQ(second_owner.get(), write_owner.get());
    EXPECT_EQ(allocator->allocations, 2u);
    pool.reset();
    write_owner.reset();
    EXPECT_EQ(allocator->frees, 0u);
    second_owner.reset();
    EXPECT_EQ(allocator->frees, 1u);
}

TEST(NofStagingCoverageTest, ReadPaddingSlotsAreExclusiveAndRecycled) {
    constexpr size_t read_slots = 1024;
    auto allocator = std::make_shared<PaddingTestAllocator>();
    auto pool = std::make_shared<NofPaddingPool>(allocator);
    void* zero_slot = nullptr;
    std::shared_ptr<void> write_owner;
    ASSERT_EQ(pool->Acquire(512, true, &zero_slot, &write_owner), 0);

    std::vector<std::shared_ptr<void>> owners(read_slots);
    std::unordered_set<void*> slots;
    for (auto& owner : owners) {
        void* slot = nullptr;
        ASSERT_EQ(pool->Acquire(512, false, &slot, &owner), 0);
        ASSERT_NE(slot, zero_slot);
        EXPECT_EQ(owner.get(), slot);
        EXPECT_TRUE(slots.insert(slot).second);
    }
    void* next = nullptr;
    std::shared_ptr<void> next_owner;
    EXPECT_EQ(pool->Acquire(512, false, &next, &next_owner), -EAGAIN);
    EXPECT_EQ(next, nullptr);
    EXPECT_FALSE(next_owner);
    const auto* released = owners.back().get();
    owners.pop_back();
    ASSERT_EQ(pool->Acquire(512, false, &next, &next_owner), 0);
    EXPECT_EQ(next, released);
    EXPECT_EQ(allocator->allocations, 1u);
}
#endif

TEST(NofStagingCoverageTest, CompletionQueuePreservesArrivalOrderAndTime) {
    using Clock = std::chrono::steady_clock;
    using std::chrono::milliseconds;
    const auto first = Clock::time_point{milliseconds{101}};
    const auto second = Clock::time_point{milliseconds{201}};
    NofReadCompletionQueue queue(2);
    std::jthread submitter([&] {
        queue.Push(7, first);
        queue.Push(2, second);
    });
    const auto completion = queue.Wait();
    EXPECT_EQ(completion.index, 7u);
    EXPECT_EQ(completion.completed_at, first);
    const auto next = queue.Wait();
    EXPECT_EQ(next.index, 2u);
    EXPECT_EQ(next.completed_at, second);
}

}  // namespace
}  // namespace mooncake::nof_staging

#include "nof_staging_device.h"

#include <acl/acl_rt.h>
#include <gtest/gtest.h>

#include <array>
#include <cstring>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr aclError kError = 1;

struct MockCopy {
    void* dst;
    const void* src;
    size_t size;
};

struct MockStream {
    aclrtContext context;
    std::vector<MockCopy> pending;

    void Complete() {
        for (const auto& copy : pending) {
            std::memcpy(copy.dst, copy.src, copy.size);
        }
        pending.clear();
    }
};

struct MockAcl {
    struct Pointer {
        bool on_device = true;
        uint32_t device_id = 0;
    };

    int caller_context = 0;
    int first_context = 0;
    int second_context = 0;
    aclrtContext current = &caller_context;
    std::unordered_map<const void*, Pointer> pointers;
    std::unordered_map<aclrtStream, std::unique_ptr<MockStream>> streams;
    std::vector<aclrtMemcpyKind> directions;
    aclrtContext reject_context = nullptr;
    int rejected_context_calls = 0;
    int contexts = 0;
    int creates = 0;
    int destroys = 0;
    int synchronizes = 0;
    int32_t device_id = 0;
    bool fail_get_context = false;
    bool fail_get_device = false;
    bool fail_create = false;
    bool fail_destroy = false;
    bool fail_sync = false;
    bool fail_enqueue = false;
};

// The executable compiles the production NoF copy translation unit with the
// real ACL declarations and provides only the runtime calls used by that unit.
MockAcl* mock;

}  // namespace

extern "C" {

aclError aclrtGetCurrentContext(aclrtContext* context) {
    if (mock->fail_get_context) return kError;
    *context = mock->current;
    return ACL_SUCCESS;
}

aclError aclrtSetCurrentContext(aclrtContext context) {
    ++mock->contexts;
    if (context == mock->reject_context && mock->rejected_context_calls > 0) {
        --mock->rejected_context_calls;
        return kError;
    }
    mock->current = context;
    return ACL_SUCCESS;
}

aclError aclrtGetDevice(int32_t* device_id) {
    if (mock->fail_get_device) return kError;
    *device_id = mock->device_id;
    return ACL_SUCCESS;
}

aclError aclrtPointerGetAttributes(const void* ptr, aclrtPtrAttributes* attr) {
    auto it = mock->pointers.find(ptr);
    if (it == mock->pointers.end()) return kError;
    attr->location.type = it->second.on_device ? ACL_MEM_LOCATION_TYPE_DEVICE
                                               : ACL_MEM_LOCATION_TYPE_HOST;
    attr->location.id = it->second.device_id;
    return ACL_SUCCESS;
}

aclError aclrtCreateStream(aclrtStream* handle) {
    ++mock->creates;
    if (mock->fail_create) return kError;
    auto stream = std::make_unique<MockStream>();
    stream->context = mock->current;
    auto raw = reinterpret_cast<aclrtStream>(stream.get());
    mock->streams.emplace(raw, std::move(stream));
    *handle = raw;
    return ACL_SUCCESS;
}

aclError aclrtDestroyStream(aclrtStream handle) {
    ++mock->destroys;
    auto& stream = *mock->streams.at(handle);
    EXPECT_EQ(stream.context, mock->current);
    if (mock->fail_destroy) return kError;
    stream.Complete();
    mock->streams.erase(handle);
    return ACL_SUCCESS;
}

aclError aclrtMemcpyAsync(void* dst, size_t dst_size, const void* src,
                          size_t count, aclrtMemcpyKind kind,
                          aclrtStream handle) {
    auto& stream = *mock->streams.at(handle);
    EXPECT_EQ(stream.context, mock->current);
    EXPECT_GE(dst_size, count);
    mock->directions.push_back(kind);
    // A failed enqueue can already have started using a prefix of the buffer.
    stream.pending.push_back({dst, src, mock->fail_enqueue ? 1 : count});
    return mock->fail_enqueue ? kError : ACL_SUCCESS;
}

aclError aclrtSynchronizeStream(aclrtStream handle) {
    ++mock->synchronizes;
    auto& stream = *mock->streams.at(handle);
    EXPECT_EQ(stream.context, mock->current);
    if (mock->fail_sync) return kError;
    stream.Complete();
    return ACL_SUCCESS;
}

}  // extern "C"

namespace mooncake::nof_staging {
namespace {

class NofStagingCoverageAclTest : public testing::Test {
   protected:
    void SetUp() override { mock = &acl_; }
    void TearDown() override { mock = nullptr; }

    Device First() { return {Backend::Ascend, 0, &acl_.first_context, 0}; }
    Device Second() { return {Backend::Ascend, 1, &acl_.second_context, 1}; }
    CopySlice FirstSlice() {
        return {destination_.data(), source_.data(), source_.size(), First()};
    }

    void ExpectClean() {
        EXPECT_TRUE(acl_.streams.empty());
        EXPECT_EQ(acl_.current, &acl_.caller_context);
    }

    MockAcl acl_;
    alignas(64) std::array<unsigned char, 64> source_{1, 2};
    alignas(64) std::array<unsigned char, 64> destination_{};
};

TEST_F(NofStagingCoverageAclTest,
       DeviceRangeRequiresMatchingEndpointsAndContext) {
    auto* first = source_.data();
    auto* last = &source_.back();
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.pointers[first] = {};
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.pointers[last] = {false, 0};
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.pointers[last] = {true, 1};
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.pointers[last] = {};
    acl_.fail_get_device = true;
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.fail_get_device = false;
    acl_.device_id = -1;
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.device_id = 1;
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.device_id = 0;
    acl_.fail_get_context = true;
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.fail_get_context = false;
    acl_.current = nullptr;
    EXPECT_FALSE(DetectDeviceRange(first, source_.size()));
    acl_.current = &acl_.first_context;
    EXPECT_EQ(DetectDeviceRange(first, source_.size()), First());
}

TEST_F(NofStagingCoverageAclTest, ValidatesWholeBatchBeforeCopying) {
    unsigned char host_byte = 0;
    auto valid = FirstSlice();
    CopySlice slices[] = {
        {&host_byte, source_.data(), 1, std::nullopt},
        {destination_.data(), source_.data() + 1, 1, valid.device},
    };
    CopySession session;
    EXPECT_TRUE(session.Copy(nullptr, 0, true));
    EXPECT_FALSE(session.Copy(nullptr, 1, true));
    EXPECT_FALSE(session.Copy(slices, 2, true));
    slices[1] = {destination_.data() + 1, source_.data(), 1, valid.device};
    EXPECT_FALSE(session.Copy(slices, 2, false));
    slices[1] = {destination_.data(), nullptr, 1, valid.device};
    EXPECT_FALSE(session.Copy(slices, 2, false));
    EXPECT_EQ(host_byte, 0);
    EXPECT_EQ(destination_[0], 0);
    EXPECT_EQ(acl_.contexts, 0);
    EXPECT_EQ(acl_.creates, 0);
    EXPECT_TRUE(session.Finish());
    EXPECT_TRUE(session.Finish());
    EXPECT_FALSE(session.Copy(&valid, 1, true));
}

TEST_F(NofStagingCoverageAclTest, BatchesReuseStreamsAndFenceBeforeHostCopy) {
    unsigned char host_byte = 0;
    alignas(64) std::array<unsigned char, 64> second_dst{};
    CopySlice slices[] = {
        FirstSlice(),
        {&host_byte, destination_.data(), 1, std::nullopt},
        {second_dst.data(), source_.data(), source_.size(), Second()},
    };
    CopySession session;
    EXPECT_TRUE(session.Copy(slices, 3, true));
    EXPECT_EQ(host_byte, source_[0]);
    EXPECT_EQ(destination_, source_);
    EXPECT_EQ(second_dst, source_);
    EXPECT_EQ(acl_.current, &acl_.caller_context);

    destination_.fill(0);
    EXPECT_TRUE(session.Copy(slices, 1, false));
    EXPECT_EQ(destination_, source_);
    EXPECT_EQ(acl_.creates, 2);
    EXPECT_EQ(acl_.synchronizes, 3);
    EXPECT_EQ(acl_.directions,
              (std::vector<aclrtMemcpyKind>{ACL_MEMCPY_DEVICE_TO_HOST,
                                            ACL_MEMCPY_DEVICE_TO_HOST,
                                            ACL_MEMCPY_HOST_TO_DEVICE}));
    EXPECT_TRUE(session.Finish());
    EXPECT_EQ(acl_.destroys, 2);
    ExpectClean();
}

TEST_F(NofStagingCoverageAclTest, SelectsDeviceOnlyWithAUsableCallerContext) {
    auto slice = FirstSlice();
    acl_.fail_get_context = true;
    EXPECT_FALSE(Copy(&slice, 1, true));
    acl_.fail_get_context = false;
    acl_.current = nullptr;
    EXPECT_FALSE(Copy(&slice, 1, true));
    acl_.current = &acl_.caller_context;
    acl_.reject_context = &acl_.first_context;
    acl_.rejected_context_calls = 1;
    EXPECT_FALSE(Copy(&slice, 1, true));
    EXPECT_EQ(acl_.creates, 0);
    EXPECT_EQ(destination_[0], 0);
    ExpectClean();
}

TEST_F(NofStagingCoverageAclTest, RetriesStreamCreationWithinTheSameSession) {
    auto slice = FirstSlice();
    CopySession session;
    acl_.fail_create = true;
    EXPECT_FALSE(session.Copy(&slice, 1, true));
    EXPECT_EQ(acl_.creates, 1);
    EXPECT_EQ(acl_.destroys, 0);
    EXPECT_EQ(destination_[0], 0);
    ExpectClean();

    acl_.fail_create = false;
    EXPECT_TRUE(session.Copy(&slice, 1, true));
    EXPECT_EQ(destination_, source_);
    EXPECT_TRUE(session.Finish());
    EXPECT_EQ(acl_.creates, 2);
    EXPECT_EQ(acl_.destroys, 1);
    ExpectClean();
}

TEST_F(NofStagingCoverageAclTest, DrainsAndRetiresPartiallyEnqueuedCopy) {
    auto slice = FirstSlice();
    CopySession session;
    acl_.fail_enqueue = true;
    EXPECT_FALSE(session.Copy(&slice, 1, true));
    EXPECT_EQ(destination_[0], source_[0]);
    EXPECT_EQ(destination_[1], 0);
    EXPECT_EQ(acl_.destroys, 1);
    ExpectClean();

    acl_.fail_enqueue = false;
    EXPECT_TRUE(session.Copy(&slice, 1, true));
    EXPECT_EQ(destination_, source_);
    EXPECT_EQ(acl_.creates, 2);
    EXPECT_TRUE(session.Finish());
    ExpectClean();
}

TEST_F(NofStagingCoverageAclTest, DrainsFailedSynchronizationBeforeReturning) {
    unsigned char host_byte = 0;
    CopySlice slices[] = {
        FirstSlice(),
        {&host_byte, destination_.data(), 1, std::nullopt},
    };
    acl_.fail_sync = true;
    EXPECT_FALSE(Copy(slices, 2, true));
    EXPECT_EQ(host_byte, 0);
    EXPECT_EQ(destination_, source_);
    EXPECT_EQ(acl_.destroys, 1);
    ExpectClean();
}

TEST_F(NofStagingCoverageAclTest, ReportsCleanupErrorAfterCompletedCopy) {
    auto slice = FirstSlice();
    CopySession session;
    ASSERT_TRUE(session.Copy(&slice, 1, false));
    EXPECT_EQ(destination_, source_);
    acl_.fail_destroy = true;
    EXPECT_FALSE(session.Finish());
    EXPECT_FALSE(session.Finish());
    EXPECT_FALSE(session.Copy(&slice, 1, false));
    EXPECT_EQ(acl_.destroys, 1);
    EXPECT_EQ(acl_.current, &acl_.caller_context);
    ASSERT_EQ(acl_.streams.size(), 1u);
    EXPECT_TRUE(acl_.streams.begin()->second->pending.empty());
}

TEST_F(NofStagingCoverageAclTest, ReportsIdleStreamWhenTeardownContextIsGone) {
    auto slice = FirstSlice();
    CopySession session;
    ASSERT_TRUE(session.Copy(&slice, 1, false));
    acl_.reject_context = &acl_.first_context;
    acl_.rejected_context_calls = 1;
    EXPECT_FALSE(session.Finish());
    EXPECT_EQ(acl_.destroys, 0);
    EXPECT_EQ(acl_.current, &acl_.caller_context);
    ASSERT_EQ(acl_.streams.size(), 1u);
    EXPECT_TRUE(acl_.streams.begin()->second->pending.empty());
}

TEST_F(NofStagingCoverageAclTest, FailedRestoreReportsErrorAndRetriesOnExit) {
    auto slice = FirstSlice();
    acl_.reject_context = &acl_.caller_context;
    acl_.rejected_context_calls = 1;
    EXPECT_FALSE(Copy(&slice, 1, true));
    EXPECT_EQ(destination_, source_);
    ExpectClean();
}

}  // namespace
}  // namespace mooncake::nof_staging

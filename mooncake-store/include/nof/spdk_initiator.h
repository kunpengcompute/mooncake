#pragma once

#include <memory>
#include <mutex>
#include <string>

#include "nof/dma_buffer_allocator.h"
#include "nof/nvmeof_initiator.h"

namespace mooncake {

// Concrete SPDK-backed initiator. All SPDK headers and types are confined
// to the .cpp (pimpl). Construction is cheap; the SPDK environment is
// acquired lazily on first OpenSegment / ProbeSegment.
class SpdkInitiator : public NVMeoFInitiator {
   public:
    explicit SpdkInitiator(std::string source_ip = {});
    ~SpdkInitiator() override;

    SpdkInitiator(const SpdkInitiator&) = delete;
    SpdkInitiator& operator=(const SpdkInitiator&) = delete;

    NofSegmentHandle* OpenSegment(const std::string& transport_str) override;
    bool ProbeSegment(const std::string& transport_str, uint32_t timeout_ms,
                      std::string* error_reason) override;
    std::string GetControllerKey(const std::string&) override;
    std::vector<uint32_t> GetActiveNamespaces(const std::string&) override;
    uint64_t GetNamespaceCapacityBytes(const NofSegmentHandle*) override;
    std::vector<std::string> ConsumeNamespaceAttributeChangedControllers()
        override;
    void InvalidateController(const std::string&) override;
    void InvalidateController(NofSegmentHandle*) override;
    void CloseSegment(const std::string&) override;
    int32_t PollAdminCompletions(NofSegmentHandle*) override;
    bool AbortSegment(NofSegmentHandle*) override;
    uint32_t GetBlockSize(const NofSegmentHandle* handle) override;
    int SubmitIO(NofSegmentHandle* handle, void* buffer, uint64_t byte_offset,
                 uint64_t byte_length, NofIOOp op,
                 NofIOAdaptor* adaptor) override;
    int SubmitIOV(NofSegmentHandle* handle, uint64_t byte_offset,
                  uint64_t byte_length, NofIOOp op,
                  NofSglIOAdaptor* adaptor) override;
    int AcquirePadding(size_t size, bool for_write, void** ptr,
                       std::shared_ptr<void>* owner) override;
    std::shared_ptr<const NofSgl> PrepareIOV(
        std::span<const NofBuffer> buffers) override;
    int SubmitIOV(NofSegmentHandle* handle,
                  const std::shared_ptr<const NofSgl>& sgl,
                  uint64_t byte_offset, uint64_t byte_length, NofIOOp op,
                  NofIOAdaptor* adaptor, size_t buffer_offset = 0) override;
    ErrorCode RegisterDeviceMemory(void* ptr, size_t size) override;
    int64_t PollCompletion(NofSegmentHandle* handle,
                           uint32_t max_completions) override;
    ErrorCode RegisterMemory(void* ptr, size_t size) override;
    ErrorCode RegisterHostPool(void* ptr, size_t size) override;
    ErrorCode UnregisterMemory(void* ptr) override;
    NofCapabilities GetCapabilities() const override;

   private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

// SPDK hugepage-pool DMA allocator (spdk_zmalloc / spdk_free). The SPDK
// environment is acquired lazily on the first Alloc and kept alive by an
// internal env-guard reference, so buffers stay valid as long as the
// allocator object lives.
class SpdkDmaAllocator : public DmaBufferAllocator {
   public:
    SpdkDmaAllocator();
    ~SpdkDmaAllocator() override;
    bool IsSpdkHostDma() const override { return true; }

    void* Alloc(size_t size, size_t align, int socket_id = -1) override;
    void Free(void* ptr) override;

   private:
    // Type-erased SpdkEnvGuard reference; keeps the SPDK env alive.
    std::shared_ptr<void> env_guard_;
    // Guards lazy env acquisition: the Python-ABI path
    // (hugepage_memory_alloc) can call Alloc concurrently.
    std::mutex env_mutex_;
};

}  // namespace mooncake

#pragma once
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace mooncake {

// Keep host I/O inside a registration page even for coalesced pool MRs.
inline constexpr uintptr_t kNofRegistrationPageSize = 2ULL << 20;

inline size_t NofBytesToRegistrationPageEnd(const void *address) {
    return kNofRegistrationPageSize -
           reinterpret_cast<uintptr_t>(address) % kNofRegistrationPageSize;
}

struct NofBuffer {
    void *data;
    size_t size;
};

// An object's immutable DMA descriptors, shared by its in-flight sub-I/Os.
// The caller still owns the payload at these addresses.
class NofSgl {
   public:
    static std::shared_ptr<const NofSgl> Create(
        std::span<const NofBuffer> buffers, bool device_memory = false) {
        if (buffers.empty()) return nullptr;
        std::vector<Entry> entries;
        entries.reserve(buffers.size());
        size_t end = 0;
        for (const auto &buffer : buffers) {
            if (!buffer.data || !buffer.size || buffer.size > SIZE_MAX - end)
                return nullptr;
            end += buffer.size;
            entries.push_back({buffer, end});
        }
        return std::shared_ptr<const NofSgl>(
            new NofSgl(std::move(entries), device_memory));
    }

    size_t ByteLength() const { return entries_.back().end; }
    size_t BufferCount() const { return entries_.size(); }
    const NofBuffer &FirstBuffer() const { return entries_.front().buffer; }
    bool IsDeviceMemory() const { return device_memory_; }

   private:
    struct Entry {
        NofBuffer buffer;
        size_t end;
    };

    NofSgl(std::vector<Entry> entries, bool device_memory)
        : entries_(std::move(entries)), device_memory_(device_memory) {}

    friend class NofSglCursor;
    const std::vector<Entry> entries_;
    const bool device_memory_;
};

class NofSglCursor {
   public:
    NofSglCursor(std::shared_ptr<const NofSgl> sgl, size_t start, size_t length,
                 bool split_at_registration_page = false)
        : sgl_(std::move(sgl)),
          start_(start),
          length_(length),
          split_at_registration_page_(split_at_registration_page) {}

    size_t ByteLength() const { return length_; }

    void Reset(uint32_t offset) {
        remaining_ = 0;
        if (!sgl_ || offset >= length_ || start_ > sgl_->ByteLength() ||
            length_ > sgl_->ByteLength() - start_)
            return;

        const size_t absolute = start_ + offset;
        const auto &entries = sgl_->entries_;
        const auto it =
            std::upper_bound(entries.begin(), entries.end(), absolute,
                             [](size_t position, const auto &entry) {
                                 return position < entry.end;
                             });
        index_ = it - entries.begin();
        offset_in_buffer_ = absolute - (it->end - it->buffer.size);
        remaining_ = length_ - offset;
    }

    int Next(void **address, uint32_t *size) {
        if (!address || !size || !remaining_) return -EINVAL;
        const auto &buffer = sgl_->entries_[index_].buffer;
        size_t take = std::min({buffer.size - offset_in_buffer_, remaining_,
                                static_cast<size_t>(UINT32_MAX)});
        *address = static_cast<char *>(buffer.data) + offset_in_buffer_;
        if (split_at_registration_page_) {
            take = std::min(take, NofBytesToRegistrationPageEnd(*address));
        }
        *size = static_cast<uint32_t>(take);
        remaining_ -= take;
        offset_in_buffer_ += take;
        if (offset_in_buffer_ == buffer.size) {
            ++index_;
            offset_in_buffer_ = 0;
        }
        return 0;
    }

   private:
    std::shared_ptr<const NofSgl> sgl_;
    size_t start_;
    size_t length_;
    bool split_at_registration_page_;
    size_t index_{0};
    size_t offset_in_buffer_{0};
    size_t remaining_{0};
};
}  // namespace mooncake

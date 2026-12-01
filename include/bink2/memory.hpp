#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace bink2 {

// Custom allocator callbacks matching BinkSetMemory(BINKMEMALLOC, BINKMEMFREE).
using AllocFn = void* (*)(uint64_t bytes);
using FreeFn  = void (*)(void* ptr);

void set_memory_callbacks(AllocFn alloc_fn, FreeFn free_fn) noexcept;

// 32-byte aligned allocation/deallocation backed by custom hooks or std::aligned_alloc.
[[nodiscard]] void* util_malloc(uint64_t bytes) noexcept;
void util_free(void* ptr) noexcept;

struct AlignedDeleter {
    void operator()(void* ptr) const noexcept { util_free(ptr); }
};

template <typename T>
using AlignedUniquePtr = std::unique_ptr<T[], AlignedDeleter>;

template <typename T>
[[nodiscard]] AlignedUniquePtr<T> make_aligned_array(size_t count) noexcept {
    if (count == 0) return nullptr;
    void* p = util_malloc(static_cast<uint64_t>(count) * sizeof(T));
    return AlignedUniquePtr<T>(static_cast<T*>(p));
}

// Coalesced batch allocator mirroring RAD's pushmalloc / popmalloc / popmalloctotal
// with 32-byte alignment and cache-set stagger padding.
class BatchAllocator {
public:
    explicit BatchAllocator(size_t reserve_entries = 16) {
        entries_.reserve(reserve_entries);
    }

    // Queue a sub-allocation whose resolved pointer will be written into *out_ptr on commit().
    void push(void** out_ptr, uint64_t size) {
        const uint64_t aligned = (size + 31u) & ~uint64_t{31u};
        // Exact cache-line stagger formula from popmal.c (pushmalloc):
        const uint64_t stagger =
            32ull * (((static_cast<uint8_t>(total_ >> 5) - static_cast<uint8_t>(aligned >> 5) + 1u) & 0x1Fu));
        const uint64_t block_size = aligned + stagger;
        total_ += block_size;
        entries_.push_back(Entry{out_ptr, block_size});
    }

    [[nodiscard]] uint64_t queued_bytes() const noexcept { return total_; }

    // Allocate one contiguous buffer for `header_bytes` + all queued blocks,
    // populate every registered pointer, and return an owning pointer to the base.
    [[nodiscard]] std::unique_ptr<uint8_t, AlignedDeleter> commit(uint64_t header_bytes) noexcept {
        const uint64_t aligned_hdr = (header_bytes + 31u) & ~uint64_t{31u};
        const uint64_t alloc_size  = aligned_hdr + total_;
        auto* base = static_cast<uint8_t*>(util_malloc(alloc_size));
        if (!base) {
            total_ = 0;
            entries_.clear();
            return nullptr;
        }
        uint8_t* cursor = base + aligned_hdr;
        for (const auto& e : entries_) {
            if (e.out_ptr) {
                *e.out_ptr = cursor;
            }
            cursor += e.size;
        }
        total_ = 0;
        entries_.clear();
        return std::unique_ptr<uint8_t, AlignedDeleter>(base);
    }

private:
    struct Entry {
        void** out_ptr;
        uint64_t size;
    };
    std::vector<Entry> entries_;
    uint64_t total_{0};
};

} // namespace bink2

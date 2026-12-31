#include "bink2/core/memory.hpp"

#include <atomic>
#include <cstdlib>
#include <cstring>

namespace bink2 {

namespace {

std::atomic<AllocFn> g_alloc_fn{nullptr};
std::atomic<FreeFn> g_free_fn{nullptr};

constexpr uintptr_t kAlign = 32;

}  // namespace

void set_memory_callbacks(AllocFn alloc_fn, FreeFn free_fn) noexcept {
    g_alloc_fn.store(alloc_fn, std::memory_order_release);
    g_free_fn.store(free_fn, std::memory_order_release);
}

void* util_malloc(uint64_t bytes) noexcept {
    if (bytes == 0) {
        return nullptr;
    }

    const auto user_alloc = g_alloc_fn.load(std::memory_order_acquire);
    const auto user_free = g_free_fn.load(std::memory_order_acquire);
    const uint64_t total = bytes + kAlign + sizeof(void*) + sizeof(FreeFn);

    void* raw = user_alloc ? user_alloc(total) : std::malloc(static_cast<size_t>(total));
    if (!raw) {
        return nullptr;
    }

    const uintptr_t start = reinterpret_cast<uintptr_t>(raw) + sizeof(void*) + sizeof(FreeFn);
    const uintptr_t aligned = (start + (kAlign - 1)) & ~(kAlign - 1);

    auto* slot_raw = reinterpret_cast<void**>(aligned - sizeof(void*));
    auto* slot_free = reinterpret_cast<FreeFn*>(aligned - sizeof(void*) - sizeof(FreeFn));

    *slot_raw = raw;
    *slot_free = user_alloc ? user_free : nullptr;

    return reinterpret_cast<void*>(aligned);
}

void util_free(void* ptr) noexcept {
    if (!ptr) {
        return;
    }

    const uintptr_t aligned = reinterpret_cast<uintptr_t>(ptr);
    void* raw = *reinterpret_cast<void**>(aligned - sizeof(void*));
    FreeFn free_cb = *reinterpret_cast<FreeFn*>(aligned - sizeof(void*) - sizeof(FreeFn));

    if (free_cb) {
        free_cb(raw);
    } else {
        std::free(raw);
    }
}

}  // namespace bink2

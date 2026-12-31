#pragma once

#include "bink2/core/memory.hpp"
#include "bink2/core/types.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string_view>

namespace bink2 {

// Low-level OS file callbacks matching BinkSetOSFileCallbacks.
struct OSFileCallbacks {
    using OpenFn = bool (*)(uintptr_t* out_handle, const char* path, uint64_t* out_file_size);
    using ReadFn = uint64_t (*)(uintptr_t* handle, void* dest, uint64_t bytes);
    using SeekFn = void (*)(uintptr_t* handle, uint64_t pos);
    using CloseFn = void (*)(uintptr_t* handle);

    OpenFn open{nullptr};
    ReadFn read{nullptr};
    SeekFn seek{nullptr};
    CloseFn close{nullptr};
};

void set_os_file_callbacks(const OSFileCallbacks& callbacks) noexcept;
[[nodiscard]] OSFileCallbacks get_os_file_callbacks() noexcept;

// High-level pluggable I/O interface mirroring BINKIO.
class IBinkIO {
public:
    virtual ~IBinkIO() = default;

    [[nodiscard]] virtual uint64_t read_header(int64_t offset, void* dest, uint64_t size) = 0;
    [[nodiscard]] virtual uint64_t read_frame(
        uint32_t frame_num,
        int64_t orig_offset,
        void* dest,
        uint64_t size) = 0;
    [[nodiscard]] virtual uint64_t get_buffer_size(uint64_t requested_size) const noexcept = 0;
    virtual void set_info(void* buf, uint64_t size, uint64_t file_size, uint32_t simulate_kbps) = 0;
    virtual uint64_t idle() = 0;
    virtual void close() = 0;
    virtual int32_t bg_control(BGIOControl control) = 0;

    // Runtime I/O metrics (mirrors BINKIO volatile counters).
    std::atomic<uint64_t> bytes_read{0};
    std::atomic<uint64_t> buf_size{0};
    std::atomic<uint64_t> buf_high_used{0};
    std::atomic<uint64_t> cur_buf_size{0};
    std::atomic<uint64_t> cur_buf_used{0};
    std::atomic<uint32_t> read_error{0};
    std::atomic<uint32_t> doing_a_read{0};
    std::atomic<uint32_t> working{0};
    std::atomic<uint32_t> total_time_ms{0};
    std::atomic<uint32_t> foreground_time_ms{0};
    std::atomic<uint32_t> idle_time_ms{0};
    std::atomic<uint32_t> thread_time_ms{0};
    std::atomic<uint32_t> suspended{0};
};

// Default ring-buffered FileIO mirroring BinkFileOpen / BinkFileReadFrame / BinkFileIdle /
// BinkFileBGControl.
class FileIO final : public IBinkIO {
public:
    FileIO() = default;

    ~FileIO() override {
        close();
    }

    FileIO(const FileIO&) = delete;
    FileIO& operator=(const FileIO&) = delete;

    [[nodiscard]] Expected<void> open(std::string_view path, uint64_t file_offset, OpenFlags flags);
    [[nodiscard]] Expected<void> open_handle(
        uintptr_t handle,
        uint64_t file_offset,
        OpenFlags flags);

    [[nodiscard]] uint64_t read_header(int64_t offset, void* dest, uint64_t size) override;
    [[nodiscard]] uint64_t read_frame(
        uint32_t frame_num,
        int64_t orig_offset,
        void* dest,
        uint64_t size) override;
    [[nodiscard]] uint64_t get_buffer_size(uint64_t requested_size) const noexcept override;
    void set_info(void* buf, uint64_t size, uint64_t file_size, uint32_t simulate_kbps) override;
    uint64_t idle() override;
    void close() override;
    int32_t bg_control(BGIOControl control) override;

    void set_will_loop(bool loop, uint64_t first_frame_offset) noexcept {
        will_loop_.store(loop, std::memory_order_release);
        first_frame_offset_ = first_frame_offset;
    }

    // Synchronization helpers mirroring bink_suspend_io / bink_try_suspend_io / bink_resume_io.
    void suspend_io() {
        if (!no_threaded_io_) {
            io_mutex_.lock();
        }
    }

    [[nodiscard]] bool try_suspend_io() {
        if (no_threaded_io_) {
            return true;
        }

        return io_mutex_.try_lock();
    }

    void resume_io() {
        if (!no_threaded_io_) {
            io_mutex_.unlock();
        }
    }

private:
    static constexpr uint64_t kReadChunkBytes = 0x20000u;  // 128 KB
    static constexpr uint64_t kMinBufferBytes = 0x41000u;  // 260 KB
    static constexpr uint64_t kRingAlign = 0x1000u;        // 4 KB

    uint64_t perform_io(uint64_t min_needed_bytes);
    void simulate_throttle(uint64_t bytes_transferred, uint32_t start_ms);

    OSFileCallbacks cbs_{};
    uintptr_t handle_{0};
    bool owns_handle_{false};
    bool is_open_{false};
    bool no_threaded_io_{false};

    uint64_t base_file_offset_{0};
    uint64_t file_size_{0};
    uint64_t file_pos_{0};       // Current OS read position relative to base_file_offset_
    uint64_t ring_file_pos_{0};  // File offset corresponding to ring read head

    uint8_t* ring_buf_{nullptr};
    uint64_t ring_capacity_{0};
    uint64_t ring_read_idx_{0};
    uint64_t ring_write_idx_{0};
    uint64_t ring_used_{0};

    int32_t simulate_kbps_{0};
    int32_t simulate_debt_ms_{0};

    std::atomic<bool> will_loop_{false};
    uint64_t first_frame_offset_{0};

    std::mutex io_mutex_;
};

// Zero-copy in-memory IBinkIO for BINKFROMMEMORY streams.
class MemoryIO final : public IBinkIO {
public:
    explicit MemoryIO(std::span<const uint8_t> data, uint64_t file_offset = 0) noexcept
        : data_(data)
        , base_offset_(file_offset) {
    }

    [[nodiscard]] uint64_t read_header(int64_t offset, void* dest, uint64_t size) override;
    [[nodiscard]] uint64_t read_frame(
        uint32_t frame_num,
        int64_t orig_offset,
        void* dest,
        uint64_t size) override;

    [[nodiscard]] uint64_t get_buffer_size(uint64_t requested_size) const noexcept override {
        (void)requested_size;

        return 0;
    }

    void set_info(void*, uint64_t, uint64_t, uint32_t) override {
    }

    uint64_t idle() override {
        return 0;
    }

    void close() override {
    }

    int32_t bg_control(BGIOControl) override {
        return 0;
    }

    [[nodiscard]] std::span<const uint8_t> slice_at(uint64_t offset, size_t size) const noexcept {
        const uint64_t pos = base_offset_ + offset;
        if (pos >= data_.size()) {
            return {};
        }

        const size_t avail = std::min<size_t>(size, static_cast<size_t>(data_.size() - pos));

        return data_.subspan(static_cast<size_t>(pos), avail);
    }

private:
    std::span<const uint8_t> data_;
    uint64_t base_offset_{0};
    uint64_t cur_offset_{0};
};

}  // namespace bink2

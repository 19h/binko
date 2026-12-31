#include "bink2/core/io.hpp"
#include "bink2/core/cpu_features.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>

namespace bink2 {

namespace {

bool default_os_open(uintptr_t* out_handle, const char* path, uint64_t* out_size) {
    if (!out_handle || !path) {
        return false;
    }

    std::FILE* fp = std::fopen(path, "rb");
    if (!fp) {
        return false;
    }

    if (out_size) {
        if (std::fseek(fp, 0, SEEK_END) != 0) {
            std::fclose(fp);
            return false;
        }

        const long sz = std::ftell(fp);
        if (sz < 0) {
            std::fclose(fp);
            return false;
        }

        std::fseek(fp, 0, SEEK_SET);
        *out_size = static_cast<uint64_t>(sz);
    }

    *out_handle = reinterpret_cast<uintptr_t>(fp);

    return true;
}

uint64_t default_os_read(uintptr_t* handle, void* dest, uint64_t bytes) {
    if (!handle || !*handle || !dest || bytes == 0) {
        return 0;
    }

    auto* fp = reinterpret_cast<std::FILE*>(*handle);

    return static_cast<uint64_t>(std::fread(dest, 1, static_cast<size_t>(bytes), fp));
}

void default_os_seek(uintptr_t* handle, uint64_t pos) {
    if (!handle || !*handle) {
        return;
    }

    auto* fp = reinterpret_cast<std::FILE*>(*handle);
#if defined(_WIN32)
    _fseeki64(fp, static_cast<long long>(pos), SEEK_SET);
#else
    fseeko(fp, static_cast<off_t>(pos), SEEK_SET);
#endif
}

void default_os_close(uintptr_t* handle) {
    if (!handle || !*handle) {
        return;
    }

    auto* fp = reinterpret_cast<std::FILE*>(*handle);
    std::fclose(fp);
    *handle = 0;
}

std::mutex g_os_cb_mutex;
OSFileCallbacks g_os_cbs{default_os_open, default_os_read, default_os_seek, default_os_close};

}  // namespace

void set_os_file_callbacks(const OSFileCallbacks& callbacks) noexcept {
    std::scoped_lock lk(g_os_cb_mutex);

    if (!callbacks.open || !callbacks.read || !callbacks.seek || !callbacks.close) {
        g_os_cbs =
            OSFileCallbacks{default_os_open, default_os_read, default_os_seek, default_os_close};
    } else {
        g_os_cbs = callbacks;
    }
}

OSFileCallbacks get_os_file_callbacks() noexcept {
    std::scoped_lock lk(g_os_cb_mutex);

    return g_os_cbs;
}

// ---------------------------------------------------------------------------
// FileIO
// ---------------------------------------------------------------------------
Expected<void> FileIO::open(std::string_view path, uint64_t file_offset, OpenFlags flags) {
    close();

    cbs_ = get_os_file_callbacks();
    no_threaded_io_ = has_flag(flags, OpenFlags::NoThreadedIO);
    base_file_offset_ = has_flag(flags, OpenFlags::FileOffset) ? file_offset : 0;

    std::string path_str(path);
    uint64_t detected_size = 0;

    if (!cbs_.open(&handle_, path_str.c_str(), &detected_size)) {
        return std::unexpected(Error{ErrorCode::IOError, "Error opening file."});
    }

    owns_handle_ = true;
    is_open_ = true;
    file_size_ = detected_size > base_file_offset_ ? (detected_size - base_file_offset_) : 0;
    file_pos_ = 0;

    if (base_file_offset_ != 0) {
        cbs_.seek(&handle_, base_file_offset_);
    }

    return {};
}

Expected<void> FileIO::open_handle(uintptr_t handle, uint64_t file_offset, OpenFlags flags) {
    close();

    cbs_ = get_os_file_callbacks();
    no_threaded_io_ = has_flag(flags, OpenFlags::NoThreadedIO);
    base_file_offset_ = has_flag(flags, OpenFlags::FileOffset) ? file_offset : 0;
    handle_ = handle;
    owns_handle_ = false;
    is_open_ = true;
    file_pos_ = 0;

    if (base_file_offset_ != 0) {
        cbs_.seek(&handle_, base_file_offset_);
    }

    return {};
}

uint64_t FileIO::get_buffer_size(uint64_t requested_size) const noexcept {
    const uint64_t rounded =
        ((requested_size + (kReadChunkBytes - 1u)) & ~(kReadChunkBytes - 1u)) + kRingAlign;

    return rounded < kMinBufferBytes ? kMinBufferBytes : rounded;
}

void FileIO::set_info(void* buf, uint64_t size, uint64_t file_size, uint32_t simulate_kbps) {
    std::scoped_lock lk(io_mutex_);

    if (buf && size >= kRingAlign * 2) {
        const uintptr_t raw = reinterpret_cast<uintptr_t>(buf);
        const uintptr_t aligned = (raw + (kRingAlign - 1u)) & ~(kRingAlign - 1u);
        const uintptr_t end = raw + static_cast<uintptr_t>(size);

        ring_buf_ = reinterpret_cast<uint8_t*>(aligned);
        ring_capacity_ = (end > aligned) ? ((end - aligned) & ~(kRingAlign - 1u)) : 0;
    } else {
        ring_buf_ = nullptr;
        ring_capacity_ = 0;
    }

    ring_read_idx_ = 0;
    ring_write_idx_ = 0;
    ring_used_ = 0;
    ring_file_pos_ = file_pos_;

    if (file_size != 0) {
        file_size_ = file_size;
    }

    simulate_kbps_ = static_cast<int32_t>(simulate_kbps);
    simulate_debt_ms_ = 0;

    buf_size.store(ring_capacity_, std::memory_order_relaxed);
    cur_buf_size.store(ring_capacity_, std::memory_order_relaxed);
    cur_buf_used.store(0, std::memory_order_relaxed);
}

uint64_t FileIO::read_header(int64_t offset, void* dest, uint64_t size) {
    if (!is_open_ || !dest || size == 0) {
        return 0;
    }

    std::scoped_lock lk(io_mutex_);
    const uint32_t t0 = timer_read_ms();

    if (offset >= 0) {
        const uint64_t uoff = static_cast<uint64_t>(offset);
        if (uoff != file_pos_) {
            cbs_.seek(&handle_, base_file_offset_ + uoff);
            file_pos_ = uoff;
        }
    }

    const uint64_t got = cbs_.read(&handle_, dest, size);
    file_pos_ += got;
    if (ring_used_ == 0) {
        ring_file_pos_ = file_pos_;
        ring_read_idx_ = 0;
        ring_write_idx_ = 0;
    }

    bytes_read.fetch_add(got, std::memory_order_relaxed);

    const uint32_t dt = timer_read_ms() - t0;
    total_time_ms.fetch_add(dt, std::memory_order_relaxed);
    foreground_time_ms.fetch_add(dt, std::memory_order_relaxed);

    return got;
}

void FileIO::simulate_throttle(uint64_t bytes_transferred, uint32_t start_ms) {
    if (simulate_kbps_ <= 0 || bytes_transferred == 0) {
        return;
    }

    const uint64_t rate_bps = static_cast<uint64_t>(simulate_kbps_);
    const uint64_t expected_ms =
        std::min<uint64_t>(0xFFFFFFFFu, (1000ull * bytes_transferred) / rate_bps);
    uint32_t now = timer_read_ms();
    simulate_debt_ms_ += static_cast<int32_t>(start_ms + expected_ms - now);

    while (simulate_debt_ms_ > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));

        const uint32_t next = timer_read_ms();
        if (next != now) {
            simulate_debt_ms_ -= static_cast<int32_t>(next - now);
            now = next;
        }
    }
}

uint64_t FileIO::perform_io(uint64_t min_needed_bytes) {
    if (!is_open_ || !ring_buf_ || ring_capacity_ <= kRingAlign) {
        return 0;
    }
    if (suspended.load(std::memory_order_acquire) != 0 && min_needed_bytes == 0) {
        return 0;
    }

    const uint64_t max_fill = ring_capacity_ - kRingAlign;
    if (ring_used_ >= max_fill) {
        return 0;
    }
    if (ring_used_ == 0) {
        ring_file_pos_ = file_pos_;
        ring_read_idx_ = 0;
        ring_write_idx_ = 0;
    }

    uint64_t to_read =
        (min_needed_bytes > 0) ? std::max(min_needed_bytes, kReadChunkBytes) : kReadChunkBytes;
    to_read = std::min(to_read, max_fill - ring_used_);

    if (file_size_ > 0 && file_pos_ >= file_size_) {
        if (will_loop_.load(std::memory_order_acquire)) {
            // Prime/rewind file stream on looping hint as in BinkFileReadFrame.
            cbs_.seek(&handle_, base_file_offset_ + first_frame_offset_);
            uint8_t dummy[32];
            (void)cbs_.read(&handle_, dummy, sizeof(dummy));
            cbs_.seek(&handle_, base_file_offset_ + file_pos_);
        }

        return 0;
    }

    if (file_size_ > 0 && file_pos_ + to_read > file_size_) {
        to_read = file_size_ - file_pos_;
    }
    if (to_read == 0) {
        return 0;
    }

    doing_a_read.store(1, std::memory_order_relaxed);
    working.store(1, std::memory_order_relaxed);
    const uint32_t t0 = timer_read_ms();

    uint64_t total_got = 0;
    while (total_got < to_read) {
        const uint64_t contig = std::min(to_read - total_got, ring_capacity_ - ring_write_idx_);
        const uint64_t got = cbs_.read(&handle_, ring_buf_ + ring_write_idx_, contig);
        if (got == 0) {
            break;
        }

        ring_write_idx_ = (ring_write_idx_ + got) % ring_capacity_;
        ring_used_ += got;
        file_pos_ += got;
        total_got += got;

        if (got < contig) {
            break;
        }
    }

    simulate_throttle(total_got, t0);

    const uint32_t dt = timer_read_ms() - t0;
    doing_a_read.store(0, std::memory_order_relaxed);
    working.store(0, std::memory_order_relaxed);

    bytes_read.fetch_add(total_got, std::memory_order_relaxed);
    cur_buf_used.store(ring_used_, std::memory_order_relaxed);
    uint64_t prev_hi = buf_high_used.load(std::memory_order_relaxed);
    while (ring_used_ > prev_hi && !buf_high_used.compare_exchange_weak(prev_hi, ring_used_)) {
    }

    total_time_ms.fetch_add(dt, std::memory_order_relaxed);
    if (min_needed_bytes == 0) {
        idle_time_ms.fetch_add(dt, std::memory_order_relaxed);
    } else {
        foreground_time_ms.fetch_add(dt, std::memory_order_relaxed);
    }

    return total_got;
}

uint64_t FileIO::read_frame(
    uint32_t /*frame_num*/,
    int64_t orig_offset,
    void* dest,
    uint64_t size) {
    if (!is_open_ || !dest || size == 0) {
        return 0;
    }

    std::scoped_lock lk(io_mutex_);

    const uint64_t target = orig_offset >= 0 ? static_cast<uint64_t>(orig_offset) : ring_file_pos_;

    // Direct unbuffered fallback if no ring buffer was configured or frame exceeds ring capacity.
    if (!ring_buf_ || size > ring_capacity_ - kRingAlign) {
        const uint32_t t0 = timer_read_ms();
        cbs_.seek(&handle_, base_file_offset_ + target);
        file_pos_ = target;

        const uint64_t got = cbs_.read(&handle_, dest, size);
        file_pos_ += got;

        ring_used_ = 0;
        ring_read_idx_ = ring_write_idx_ = 0;
        ring_file_pos_ = file_pos_;
        cur_buf_used.store(0, std::memory_order_relaxed);
        bytes_read.fetch_add(got, std::memory_order_relaxed);
        simulate_throttle(got, t0);

        const uint32_t dt = timer_read_ms() - t0;
        total_time_ms.fetch_add(dt, std::memory_order_relaxed);
        foreground_time_ms.fetch_add(dt, std::memory_order_relaxed);

        if (got < size) {
            read_error.store(1, std::memory_order_relaxed);
        }

        return got;
    }

    // Check whether [target, target + size) starts inside the currently buffered ring window.
    if (target >= ring_file_pos_ && target <= ring_file_pos_ + ring_used_) {
        const uint64_t advance = target - ring_file_pos_;
        ring_read_idx_ = (ring_read_idx_ + advance) % ring_capacity_;
        ring_used_ -= advance;
        ring_file_pos_ = target;
    } else {
        // Cache miss: flush ring and seek to 4KB-aligned offset <= target.
        const uint64_t aligned_pos = target & ~(kRingAlign - 1u);
        cbs_.seek(&handle_, base_file_offset_ + aligned_pos);
        file_pos_ = aligned_pos;
        ring_file_pos_ = aligned_pos;
        ring_read_idx_ = 0;
        ring_write_idx_ = 0;
        ring_used_ = 0;

        // Read enough to cover prefix + requested frame.
        const uint64_t prefix = target - aligned_pos;
        while (ring_used_ < prefix + size) {
            if (perform_io(prefix + size - ring_used_) == 0) {
                break;
            }
        }

        const uint64_t skip = std::min(prefix, ring_used_);
        ring_read_idx_ = (ring_read_idx_ + skip) % ring_capacity_;
        ring_used_ -= skip;
        ring_file_pos_ += skip;
    }

    // Top up synchronously if partial frame is in ring.
    while (ring_used_ < size) {
        if (perform_io(size - ring_used_) == 0) {
            break;
        }
    }

    const uint64_t avail = std::min(size, ring_used_);
    auto* out = static_cast<uint8_t*>(dest);
    uint64_t copied = 0;
    while (copied < avail) {
        const uint64_t chunk = std::min(avail - copied, ring_capacity_ - ring_read_idx_);
        std::memcpy(out + copied, ring_buf_ + ring_read_idx_, static_cast<size_t>(chunk));
        ring_read_idx_ = (ring_read_idx_ + chunk) % ring_capacity_;
        copied += chunk;
    }

    ring_used_ -= avail;
    ring_file_pos_ += avail;
    cur_buf_used.store(ring_used_, std::memory_order_relaxed);
    if (avail < size) {
        read_error.store(1, std::memory_order_relaxed);
    }

    return avail;
}

uint64_t FileIO::idle() {
    if (!is_open_ || suspended.load(std::memory_order_acquire) != 0) {
        return 0;
    }

    std::unique_lock lk(io_mutex_, std::try_to_lock);
    if (!lk.owns_lock()) {
        return 0;
    }

    return perform_io(0);
}

void FileIO::close() {
    std::scoped_lock lk(io_mutex_);

    if (is_open_ && owns_handle_ && cbs_.close) {
        cbs_.close(&handle_);
    }

    handle_ = 0;
    owns_handle_ = false;
    is_open_ = false;
    ring_buf_ = nullptr;
    ring_capacity_ = 0;
    ring_used_ = 0;
}

int32_t FileIO::bg_control(BGIOControl control) {
    if (has_flag(control, BGIOControl::Suspend)) {
        suspended.store(1, std::memory_order_release);
        if (has_flag(control, BGIOControl::Wait)) {
            suspend_io();
            resume_io();
        }
    } else if (has_flag(control, BGIOControl::Resume)) {
        suspended.store(0, std::memory_order_release);
        if (has_flag(control, BGIOControl::Wait)) {
            idle();
        }
    }

    if (has_flag(control, BGIOControl::TryWait)) {
        if (!try_suspend_io()) {
            return 0;
        }
        resume_io();

        return 1;
    }

    return static_cast<int32_t>(suspended.load(std::memory_order_acquire));
}

// ---------------------------------------------------------------------------
// MemoryIO
// ---------------------------------------------------------------------------
uint64_t MemoryIO::read_header(int64_t offset, void* dest, uint64_t size) {
    if (!dest || size == 0) {
        return 0;
    }

    if (offset >= 0) {
        cur_offset_ = static_cast<uint64_t>(offset);
    }

    const uint64_t pos = base_offset_ + cur_offset_;
    if (pos >= data_.size()) {
        return 0;
    }

    const uint64_t avail = std::min<uint64_t>(size, data_.size() - pos);
    std::memcpy(dest, data_.data() + pos, static_cast<size_t>(avail));
    cur_offset_ += avail;
    bytes_read.fetch_add(avail, std::memory_order_relaxed);

    return avail;
}

uint64_t MemoryIO::read_frame(
    uint32_t /*frame_num*/,
    int64_t orig_offset,
    void* dest,
    uint64_t size) {
    if (!dest || size == 0) {
        return 0;
    }

    const uint64_t rel = orig_offset >= 0 ? static_cast<uint64_t>(orig_offset) : cur_offset_;
    const uint64_t pos = base_offset_ + rel;
    if (pos >= data_.size()) {
        read_error.store(1, std::memory_order_relaxed);
        return 0;
    }

    const uint64_t avail = std::min<uint64_t>(size, data_.size() - pos);
    std::memcpy(dest, data_.data() + pos, static_cast<size_t>(avail));
    cur_offset_ = rel + avail;
    bytes_read.fetch_add(avail, std::memory_order_relaxed);

    if (avail < size) {
        read_error.store(1, std::memory_order_relaxed);
    }

    return avail;
}

}  // namespace bink2

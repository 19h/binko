#pragma once

#include <array>
#include <bit>
#include <cstdint>
#include <expected>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>

namespace bink2 {

// ---------------------------------------------------------------------------
// FourCC Version Markers (little-endian uint32_t as read from file offset 0)
// ---------------------------------------------------------------------------
constexpr uint32_t make_fourcc(char a, char b, char c, char d) noexcept {
    return static_cast<uint32_t>(static_cast<uint8_t>(a))
        | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8)
        | (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16)
        | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

namespace marker {
inline constexpr uint32_t kBink1f = make_fourcc('B', 'I', 'K', 'f');
inline constexpr uint32_t kBink1g = make_fourcc('B', 'I', 'K', 'g');
inline constexpr uint32_t kBink1h = make_fourcc('B', 'I', 'K', 'h');
inline constexpr uint32_t kBink1i = make_fourcc('B', 'I', 'K', 'i');
inline constexpr uint32_t kBink1k = make_fourcc('B', 'I', 'K', 'k');

inline constexpr uint32_t kBink20 = make_fourcc('K', 'B', '2', 'f');   // Bink 2.0
inline constexpr uint32_t kBink22 = make_fourcc('K', 'B', '2', 'g');   // Bink 2.2
inline constexpr uint32_t kBink23 = make_fourcc('K', 'B', '2', 'h');   // Bink 2.3
inline constexpr uint32_t kBink23d = make_fourcc('K', 'B', '2', 'i');  // Bink 2.3d
inline constexpr uint32_t kBink25 = make_fourcc('K', 'B', '2', 'j');   // Bink 2.5
inline constexpr uint32_t kBink25k = make_fourcc('K', 'B', '2', 'k');  // Bink 2.5k
inline constexpr uint32_t kBink27 = make_fourcc('K', 'B', '2', 'm');   // Bink 2.7 (HDR)
inline constexpr uint32_t kBink27n = make_fourcc('K', 'B', '2', 'n');  // Bink 2.7n+
}  // namespace marker

[[nodiscard]] constexpr bool is_binkv1(uint32_t m) noexcept {
    return m == marker::kBink1f || m == marker::kBink1g || m == marker::kBink1h
        || m == marker::kBink1i || m == marker::kBink1k;
}

[[nodiscard]] constexpr bool is_binkv11_or_later_but_not_v2(uint32_t m) noexcept {
    return m == marker::kBink1k;
}

[[nodiscard]] constexpr bool is_binkv1_flipped_rb_chroma(uint32_t m) noexcept {
    return m == marker::kBink1f || m == marker::kBink1g;
}

[[nodiscard]] constexpr bool is_binkv1_old_format(uint32_t m) noexcept {
    return m == marker::kBink1f || m == marker::kBink1g || m == marker::kBink1h;
}

[[nodiscard]] constexpr bool is_binkv2_or_later(uint32_t m) noexcept {
    return m == marker::kBink20 || m == marker::kBink22 || m == marker::kBink23
        || m == marker::kBink23d || m == marker::kBink25 || m == marker::kBink25k
        || m == marker::kBink27 || m == marker::kBink27n;
}

[[nodiscard]] constexpr bool is_binkv22_or_later(uint32_t m) noexcept {
    return m == marker::kBink22 || m == marker::kBink23 || m == marker::kBink23d
        || m == marker::kBink25 || m == marker::kBink25k || m == marker::kBink27
        || m == marker::kBink27n;
}

[[nodiscard]] constexpr bool is_binkv23_or_later(uint32_t m) noexcept {
    return m == marker::kBink23 || m == marker::kBink23d || m == marker::kBink25
        || m == marker::kBink25k || m == marker::kBink27 || m == marker::kBink27n;
}

[[nodiscard]] constexpr bool is_binkv23d_or_later(uint32_t m) noexcept {
    return m == marker::kBink23d || m == marker::kBink25 || m == marker::kBink25k
        || m == marker::kBink27 || m == marker::kBink27n;
}

[[nodiscard]] constexpr bool is_bink(uint32_t m) noexcept {
    return is_binkv1(m) || is_binkv2_or_later(m);
}

// ---------------------------------------------------------------------------
// Bitmask Flags & Enumerations
// ---------------------------------------------------------------------------
enum class OpenFlags : uint32_t {
    None = 0x00000000u,
    Slices2 = 0x00000000u,
    Slices3 = 0x00000001u,
    Slices4 = 0x00000002u,
    Slices8 = 0x00000003u,
    SlicesMask = 0x00000003u,
    Hdr = 0x00000004u,  // Video has HDR H-plane
    TripleBuffering = 0x00000008u,
    YCrCbNew = 0x00000010u,  // Full-range YCrCb colorspace
    FileOffset = 0x00000020u,
    DontCloseThreads = 0x00000040u,
    WillLoop = 0x00000080u,
    Gpu = 0x00000100u,  // BinkGPU CPU-entropy-only mode
    NoYPlane = 0x00000200u,
    NoFrameBuffers = 0x00000400u,    // Caller registers frame buffers
    YAInvert = 0x00000800u,          // Swap Y and A planes on blit
    FrameRate = 0x00001000u,         // Override frame rate
    PreloadAll = 0x00002000u,        // Preload entire file to RAM
    SoundTrack = 0x00004000u,        // Select specific sound tracks
    OldFrameFormat = 0x00008000u,    // Legacy BIKf/g/h format (internal)
    CustomColorSpace = 0x00010000u,  // Custom 4x3 colorspace in extended header
    Grayscale = 0x00020000u,
    AudioV2 = 0x00040000u,  // Bink Audio v2 split mag/sign format
    NoSkip = 0x00080000u,
    Alpha = 0x00100000u,  // Decompress Alpha plane
    NoFillIOBuf = 0x00200000u,
    Simulate = 0x00400000u,
    FileHandle = 0x00800000u,
    IOSize = 0x01000000u,
    IOProcessor = 0x02000000u,
    FromMemory = 0x04000000u,    // Input pointer is raw file memory
    NoThreadedIO = 0x08000000u,  // Synchronous I/O
    FileDataLoadOnly = 0x10000000u,
};

[[nodiscard]] constexpr OpenFlags operator|(OpenFlags a, OpenFlags b) noexcept {
    return static_cast<OpenFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr OpenFlags operator&(OpenFlags a, OpenFlags b) noexcept {
    return static_cast<OpenFlags>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr OpenFlags operator~(OpenFlags a) noexcept {
    return static_cast<OpenFlags>(~static_cast<uint32_t>(a));
}

constexpr OpenFlags& operator|=(OpenFlags& a, OpenFlags b) noexcept {
    return a = a | b;
}

constexpr OpenFlags& operator&=(OpenFlags& a, OpenFlags b) noexcept {
    return a = a & b;
}

[[nodiscard]] constexpr bool has_flag(OpenFlags v, OpenFlags f) noexcept {
    return (static_cast<uint32_t>(v) & static_cast<uint32_t>(f)) != 0u;
}

enum class SurfaceFormat : uint32_t {
    BGRx32 = 3,   // BINKSURFACE32BGRx
    RGBx32 = 4,   // BINKSURFACE32RGBx
    BGRA32 = 5,   // BINKSURFACE32BGRA
    RGBA32 = 6,   // BINKSURFACE32RGBA
    RGB5551 = 8,  // BINKSURFACE5551
    RGB555 = 9,   // BINKSURFACE555
    RGB565 = 10,  // BINKSURFACE565
    ARGB32 = 12,  // BINKSURFACE32ARGB
};

enum class CopyFlags : uint32_t {
    None = 0x00000000u,
    SwapCrCb = 0x00000020u,  // Internal blit swap flag bit 1 mapped in blitter
    Grayscale = 0x00020000u,
    NoSkip = 0x00080000u,
    CopyAll = 0x80000000u,
};

[[nodiscard]] constexpr CopyFlags operator|(CopyFlags a, CopyFlags b) noexcept {
    return static_cast<CopyFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr bool has_flag(CopyFlags v, CopyFlags f) noexcept {
    return (static_cast<uint32_t>(v) & static_cast<uint32_t>(f)) != 0u;
}

enum class GotoFlags : uint32_t {
    Accurate = 0x00000000u,
    Quick = 0x00000001u,       // BINKGOTOQUICK
    QuickSound = 0x00000002u,  // BINKGOTOQUICKSOUND
};

[[nodiscard]] constexpr GotoFlags operator|(GotoFlags a, GotoFlags b) noexcept {
    return static_cast<GotoFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr bool has_flag(GotoFlags v, GotoFlags f) noexcept {
    return (static_cast<uint32_t>(v) & static_cast<uint32_t>(f)) != 0u;
}

enum class KeyFrameFlags : uint32_t {
    Previous = 0,
    Next = 1,
    Closest = 2,
    NotEqual = 128,
};

[[nodiscard]] constexpr KeyFrameFlags operator|(KeyFrameFlags a, KeyFrameFlags b) noexcept {
    return static_cast<KeyFrameFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

enum class BGIOControl : uint32_t {
    None = 0x00000000u,
    Suspend = 0x00000001u,
    Resume = 0x00000002u,
    TryWait = 0x40000000u,
    Wait = 0x80000000u,
};

[[nodiscard]] constexpr BGIOControl operator|(BGIOControl a, BGIOControl b) noexcept {
    return static_cast<BGIOControl>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

[[nodiscard]] constexpr bool has_flag(BGIOControl v, BGIOControl f) noexcept {
    return (static_cast<uint32_t>(v) & static_cast<uint32_t>(f)) != 0u;
}

enum class DoFramePlaneFlags : uint32_t {
    All = 1,
    Half = 2,
    Third = 3,
    Fourth = 4,
    Eighth = 5,
    Start = 256,
    End = 512,
};

[[nodiscard]] constexpr DoFramePlaneFlags operator|(
    DoFramePlaneFlags a,
    DoFramePlaneFlags b) noexcept {
    return static_cast<DoFramePlaneFlags>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

enum class PlatformInfoKind : int32_t {
    NumLogicalCPUs = 0,
    SoundThread = 1,
    IOThread = 2,
    AsyncThreadBase = 1024,  // + 0..6
};

// ---------------------------------------------------------------------------
// Error Handling
// ---------------------------------------------------------------------------
enum class ErrorCode : uint32_t {
    Ok = 0,
    InvalidArgument,
    InvalidState,
    OutOfRange,
    IOError,
    NotABinkFile,
    NoCompressedFrames,
    CorruptHeader,
    CorruptBitstream,
    BadFrameSizeData,
    OutOfMemory,
    UnsupportedVersion,
    UnsupportedFeature,
    GpuRequiresBink22,
    GpuConflictWithCpuBuffers,
    SubtitleUtf16Unsupported,
    SubtitleParseError,
    SubtitleTooLarge,
    AsyncOutOfRange,
    AsyncAlreadyStarted,
    AsyncNotStarted,
    AsyncQueueFull,
    AsyncQueueBroken,
    AsyncAlreadyInProgress,
    DecodeError,
};

struct Error {
    ErrorCode code{ErrorCode::Ok};
    std::string message{};

    [[nodiscard]] explicit operator bool() const noexcept {
        return code != ErrorCode::Ok;
    }
};

template<typename T> using Expected = std::expected<T, Error>;

// ---------------------------------------------------------------------------
// Shared Structures
// ---------------------------------------------------------------------------
inline constexpr uint32_t kMaxPlanes = 5;
inline constexpr uint32_t kMaxFrameBuffers = 3;
inline constexpr uint32_t kMaxSlices = 13;
inline constexpr uint32_t kMaxTracks = 256;
inline constexpr uint32_t kMaxAsyncThreads = 7;

struct Rect {
    int32_t left{0};
    int32_t top{0};
    int32_t width{0};
    int32_t height{0};
};

struct Slices {
    uint32_t slice_inc{0};
    uint32_t slice_count{1};
    uint32_t slice_pitch{0};
    std::array<uint32_t, kMaxSlices> slices{};
};

struct Header {
    uint32_t marker{0};
    uint32_t file_size{0};
    uint32_t frames{0};
    uint32_t largest_frame_size{0};
    uint32_t internal_frames{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t frame_rate{0};
    uint32_t frame_rate_div{1};
    uint32_t flags{0};
    uint32_t num_tracks{0};
};

struct Summary {
    uint64_t total_read_speed{0};
    uint64_t highest_mem_amount{0};
    uint64_t total_io_memory{0};
    uint64_t highest_io_used{0};
    uint64_t highest_1sec_rate{0};
    uint32_t width{0};
    uint32_t height{0};
    uint32_t total_time_ms{0};
    uint32_t file_frame_rate{0};
    uint32_t file_frame_rate_div{1};
    uint32_t frame_rate{0};
    uint32_t frame_rate_div{1};
    uint32_t total_open_time_ms{0};
    uint32_t total_frames{0};
    uint32_t total_played_frames{0};
    uint32_t skipped_frames{0};
    uint32_t skipped_blits{0};
    uint32_t sound_skips{0};
    uint32_t total_blit_time_ms{0};
    uint32_t total_read_time_ms{0};
    uint32_t total_video_decomp_time_ms{0};
    uint32_t total_audio_decomp_time_ms{0};
    uint32_t total_idle_read_time_ms{0};
    uint32_t total_back_read_time_ms{0};
    uint32_t slowest_frame_time_ms{0};
    uint32_t slowest2_frame_time_ms{0};
    uint32_t slowest_frame_num{0};
    uint32_t slowest2_frame_num{0};
    uint32_t average_data_rate{0};
    uint32_t average_frame_size{0};
    uint32_t highest_1sec_frame{0};
};

struct Realtime {
    uint64_t read_buffer_size{0};
    uint64_t read_buffer_used{0};
    uint64_t frames_data_rate{0};
    uint32_t frame_num{0};
    uint32_t frame_rate{0};
    uint32_t frame_rate_div{1};
    uint32_t frames{0};
    uint32_t frames_time_ms{0};
    uint32_t frames_video_decomp_time_ms{0};
    uint32_t frames_audio_decomp_time_ms{0};
    uint32_t frames_read_time_ms{0};
    uint32_t frames_idle_read_time_ms{0};
    uint32_t frames_thread_read_time_ms{0};
    uint32_t frames_blit_time_ms{0};
};

struct OpenOptions {
    uint64_t file_offset{0};
    int64_t io_buffer_size{-1};
    int32_t force_rate{-1};
    int32_t force_rate_div{-1};
    int32_t simulate_kbps{-1};
    OpenFlags open_flags{OpenFlags::None};
    std::span<const int32_t> track_ids{};
    // After an error, show exactly the picture that RAD's decoder shows: from the first
    // row with bad data on, a Bink 2 frame keeps what was in its buffer, and the buffers
    // start as zeros, which is green. It costs a copy of every frame.
    bool exact_errors{false};
    // Split the frames into the parts that this many threads of RAD's decoder would get,
    // but decode them one after the other. Valid files look the same, except
    // for old ones of Bink 1: there one thread takes the luma and another one the rest,
    // and in BIKf, BIKg and BIKh only the end of the luma data tells where the chroma
    // starts, so RAD wrongly reads it from the luma data. In Bink 2, a thread goes to its
    // first slice by the offset in the frame's header, and bad data only ends its own part.
    uint32_t rad_threads{1};
};

// Default 4x4 row-major YCrCb -> RGB colorspace matrices
// Row 0 = Cr weights, Row 1 = Cb weights, Row 2 = Bias, Row 3 = Y weights
inline constexpr std::array<float, 16> kColorSpaceOldBT601 = {
    1.59579468f,
    -0.81347656f,
    0.0f,
    0.0f,
    0.0f,
    -0.39144897f,
    2.01782227f,
    0.0f,
    -0.87406939f,
    0.53178233f,
    -1.08591068f,
    1.0f,
    1.16412354f,
    1.16412354f,
    1.16412354f,
    0.0f,
};

inline constexpr std::array<float, 16> kColorSpaceNewYCrCb = {
    1.40199995f,
    -0.71414000f,
    0.0f,
    0.0f,
    0.0f,
    -0.34413999f,
    1.77199996f,
    0.0f,
    -0.70374900f,
    0.53121507f,
    -0.88947451f,
    1.0f,
    1.0f,
    1.0f,
    1.0f,
    0.0f,
};

[[nodiscard]] constexpr uint32_t align_up(uint32_t v, uint32_t a) noexcept {
    return (v + a - 1u) & ~(a - 1u);
}

[[nodiscard]] constexpr uint64_t align_up(uint64_t v, uint64_t a) noexcept {
    return (v + a - 1u) & ~(a - 1u);
}

[[nodiscard]] constexpr uint8_t clamp_u8(int32_t v) noexcept {
    return v < 0 ? uint8_t{0} : (v > 255 ? uint8_t{255} : static_cast<uint8_t>(v));
}

[[nodiscard]] constexpr int16_t clamp_i16(int32_t v) noexcept {
    return v < -32768 ? int16_t{-32768} : (v > 32767 ? int16_t{32767} : static_cast<int16_t>(v));
}

[[nodiscard]] constexpr int32_t median3(int32_t a, int32_t b, int32_t c) noexcept {
    int32_t lo = b < c ? b : c;
    int32_t hi = b < c ? c : b;

    return a < lo ? lo : (a > hi ? hi : a);
}

}  // namespace bink2

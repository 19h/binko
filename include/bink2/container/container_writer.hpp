#pragma once

#include "bink2/core/types.hpp"

#include <array>
#include <cstdint>
#include <span>
#include <string_view>
#include <vector>

namespace bink2 {

// One audio track header as stored in the Bink container.
struct ContainerTrack {
    uint32_t max_size{0};  // Largest per-frame chunk for this track
    uint32_t type{0};      // BINKAUDIO type word (sample rate + channel/format bits)
    uint32_t track_id{0};  // Application track id
};

// One interleaved container frame. Audio chunks contain the complete encoded
// chunk, including the leading unpacked-byte count expected by AudioDecoder;
// the muxer only writes the outer length prefix.
struct ContainerFrame {
    std::vector<std::vector<uint8_t>> audio_chunks;
    std::vector<uint8_t> video_packet;
    bool keyframe{false};
};

struct ContainerOptions {
    uint32_t marker{0};

    uint32_t width{0};
    uint32_t height{0};

    uint32_t frame_rate{30};
    uint32_t frame_rate_div{1};

    uint32_t flags{0};            // Low 24 bits; the extended-header dword count is derived
    uint32_t internal_frames{0};  // 0 means frames.size()

    // Bytes following the fixed 44-byte header, exactly as interpreted by the
    // decoder. For BIKf/g/h this must be empty. For BIKk/KB2i+ it includes the
    // final 4-byte optional-header trailer.
    std::vector<uint8_t> extended_header;

    std::vector<ContainerTrack> tracks;

    // Some Bink variants set control bits alongside the track count.
    uint32_t track_count_high_bits{0};

    // If true, flags' high byte is replaced by the number of extended-header
    // dwords implied by `extended_header`. Disable when reproducing a header
    // whose high byte does not follow that convention.
    bool derive_extended_dword_count{true};
};

// The dword that ends the fixed part of the extended header.
inline constexpr std::array<uint8_t, 4> kExtendedHeaderEnd{0x00, 0x0c, 0xea, 0x87};

// Puts text behind the fixed part of the extended header, padded to whole dwords
// as RAD does. A header without that part, as in BIKi files, stays as it is.
void add_header_text(std::vector<uint8_t>& extended_header, std::string_view text);

// Builds a complete Bink 1/2 file from already-encoded frames.
//
// Frames are written in order with audio chunks first, followed by the video
// packet, and each frame is padded to a 4-byte boundary. The offset table points
// at each frame start with the low keyframe bit set, matching the decoder's
// indexing rules.
[[nodiscard]] Expected<std::vector<uint8_t>> build_bink_container(
    const ContainerOptions& options,
    std::span<const ContainerFrame> frames);

}  // namespace bink2

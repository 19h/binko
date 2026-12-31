#include "bink2/container/container_writer.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace bink2 {

namespace {

constexpr size_t kFixedHeaderSize = 44;

void write_u32_at(std::vector<uint8_t>& out, size_t offset, uint32_t value) {
    out[offset + 0] = static_cast<uint8_t>(value);
    out[offset + 1] = static_cast<uint8_t>(value >> 8);
    out[offset + 2] = static_cast<uint8_t>(value >> 16);
    out[offset + 3] = static_cast<uint8_t>(value >> 24);
}

void append_u32(std::vector<uint8_t>& out, uint32_t value) {
    const size_t offset = out.size();

    out.resize(offset + 4u);
    write_u32_at(out, offset, value);
}

[[nodiscard]] bool marker_has_extended_header(uint32_t marker) noexcept {
    return is_binkv11_or_later_but_not_v2(marker) || is_binkv23d_or_later(marker);
}

[[nodiscard]] uint32_t count_extended_dwords(const ContainerOptions& options) {
    size_t fixed = 4u;  // The optional header always ends in a 4-byte trailer.
    const uint32_t hdr_flag = static_cast<uint32_t>(OpenFlags::Hdr);
    const uint32_t cs_flag = static_cast<uint32_t>(OpenFlags::CustomColorSpace);

    if ((options.flags & hdr_flag) != 0) {
        fixed += 12u;
    } else if ((options.flags & cs_flag) != 0) {
        fixed += 24u;
    }

    if (options.extended_header.size() < fixed) {
        return 0u;
    }

    return static_cast<uint32_t>((options.extended_header.size() - fixed) / 4u);
}

[[nodiscard]] Expected<void> validate(
    const ContainerOptions& options,
    std::span<const ContainerFrame> frames) {
    if (!is_bink(options.marker)) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Container marker is not a Bink marker."});
    }
    if (frames.empty()) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "A Bink file needs at least one frame."});
    }
    if (options.width == 0 || options.height == 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Video dimensions must be non-zero."});
    }
    if (options.frame_rate == 0 || options.frame_rate_div == 0) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Frame rate must be non-zero."});
    }
    if (options.tracks.size() > kMaxTracks) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Too many audio tracks."});
    }
    if (!marker_has_extended_header(options.marker) && !options.extended_header.empty()) {
        return std::unexpected(
            Error{
                ErrorCode::InvalidArgument,
                "This Bink version has no extended header, but extended_header is non-empty."});
    }
    if (marker_has_extended_header(options.marker) && options.extended_header.size() < 4u) {
        return std::unexpected(
            Error{
                ErrorCode::InvalidArgument,
                "This Bink version requires an extended header ending in a 4-byte trailer."});
    }
    if ((options.extended_header.size() & 3u) != 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Extended header is not dword-aligned."});
    }
    if (count_extended_dwords(options) > 0xFFu) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Extended header exceeds 255 dwords."});
    }

    for (const auto& frame : frames) {
        if (frame.audio_chunks.size() > options.tracks.size()) {
            return std::unexpected(
                Error{
                    ErrorCode::InvalidArgument,
                    "A frame contains more audio chunks than there are tracks."});
        }
    }

    return {};
}

}  // namespace

void add_header_text(std::vector<uint8_t>& extended_header, std::string_view text) {
    if (text.empty()) {
        return;
    }

    for (size_t end = kExtendedHeaderEnd.size(); end <= extended_header.size(); end += 4u) {
        const auto after = extended_header.begin() + static_cast<std::ptrdiff_t>(end);

        if (!std::equal(kExtendedHeaderEnd.begin(), kExtendedHeaderEnd.end(), after - 4)) {
            continue;
        }

        std::vector<uint8_t> bytes(text.begin(), text.end());
        bytes.resize((bytes.size() / 4u + 1u) * 4u);
        extended_header.insert(after, bytes.begin(), bytes.end());

        return;
    }
}

Expected<std::vector<uint8_t>> build_bink_container(
    const ContainerOptions& options,
    std::span<const ContainerFrame> frames) {
    if (auto v = validate(options, frames); !v) {
        return std::unexpected(v.error());
    }

    const uint32_t frame_count = static_cast<uint32_t>(frames.size());
    const uint32_t internal_frames =
        options.internal_frames == 0 ? frame_count : options.internal_frames;

    // RAD's compressor has no upper limit, though its player only opens files of up to
    // a million frames.
    if (internal_frames < frame_count) {
        return std::unexpected(Error{ErrorCode::InvalidArgument, "Invalid internal frame count."});
    }

    uint32_t encoded_flags = options.flags & 0x00FFFFFFu;

    if (marker_has_extended_header(options.marker) && options.derive_extended_dword_count) {
        encoded_flags = (encoded_flags & 0x00FFFFFFu) | (count_extended_dwords(options) << 24);
    } else if (marker_has_extended_header(options.marker)) {
        encoded_flags = options.flags;
    }

    // Track table is column-major: max sizes, types, then IDs.
    const size_t track_bytes = options.tracks.size() * 12u;
    const size_t offset_table_entries = static_cast<size_t>(internal_frames) + 1u;
    const size_t offset_table_bytes = offset_table_entries * 4u;
    const size_t header_bytes =
        kFixedHeaderSize + options.extended_header.size() + track_bytes + offset_table_bytes;

    if ((header_bytes & 3u) != 0) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "Container header is not dword-aligned."});
    }

    // Compute each frame's layout before emitting so the header can be filled in one
    // pass. A file can be larger than 4 GB: the header then has the low 32 bits of its
    // size and of the offsets, and players add 4 GB where an offset is less than the
    // one before.
    std::vector<size_t> frame_payload_sizes(frames.size(), 0);
    std::vector<size_t> frame_stored_sizes(frames.size(), 0);
    std::vector<uint64_t> frame_offsets(frames.size(), 0);
    uint64_t cursor = header_bytes;
    uint32_t largest_frame_size = 0;

    for (size_t f = 0; f < frames.size(); ++f) {
        const auto& frame = frames[f];
        size_t payload = frame.video_packet.size();

        for (uint32_t t = 0; t < options.tracks.size(); ++t) {
            payload += 4u;  // Chunk length prefix is always present.
            if (t < frame.audio_chunks.size()) {
                payload += frame.audio_chunks[t].size();
            }
        }

        if (payload > std::numeric_limits<uint32_t>::max()) {
            return std::unexpected(Error{ErrorCode::OutOfRange, "Frame is larger than 4 GiB."});
        }

        const size_t stored = (payload + 3u) & ~size_t{3u};
        frame_payload_sizes[f] = payload;
        frame_stored_sizes[f] = stored;
        frame_offsets[f] = cursor;
        largest_frame_size = std::max<uint32_t>(largest_frame_size, static_cast<uint32_t>(payload));
        cursor += stored;
    }

    const uint64_t total_size = cursor;

    std::vector<uint8_t> out;
    out.reserve(static_cast<size_t>(total_size));

    for (size_t i = 0; i < kFixedHeaderSize; ++i) {
        out.push_back(0);
    }

    write_u32_at(out, 0, options.marker);
    write_u32_at(out, 4, static_cast<uint32_t>(total_size - 8u));
    write_u32_at(out, 8, frame_count);
    write_u32_at(out, 12, largest_frame_size);
    write_u32_at(out, 16, internal_frames);
    write_u32_at(out, 20, options.width);
    write_u32_at(out, 24, options.height);
    write_u32_at(out, 28, options.frame_rate);
    write_u32_at(out, 32, options.frame_rate_div);
    write_u32_at(out, 36, encoded_flags);
    write_u32_at(
        out,
        40,
        static_cast<uint32_t>(options.tracks.size()) | options.track_count_high_bits);

    out.insert(out.end(), options.extended_header.begin(), options.extended_header.end());

    for (const auto& track : options.tracks) {
        append_u32(out, track.max_size);
    }
    for (const auto& track : options.tracks) {
        append_u32(out, track.type);
    }
    for (const auto& track : options.tracks) {
        append_u32(out, track.track_id);
    }

    for (size_t f = 0; f < frames.size(); ++f) {
        const uint32_t offset = static_cast<uint32_t>(frame_offsets[f]);

        append_u32(out, offset | (frames[f].keyframe ? 1u : 0u));
    }

    // Offsets beyond `frames` are unused by the decoder; keep them pointing at EOF.
    const uint32_t end_offset = static_cast<uint32_t>(total_size);
    for (size_t i = frames.size(); i < offset_table_entries; ++i) {
        append_u32(out, end_offset);
    }

    if (out.size() != header_bytes) {
        return std::unexpected(Error{ErrorCode::InvalidState, "Container header size mismatch."});
    }

    for (size_t f = 0; f < frames.size(); ++f) {
        const auto& frame = frames[f];

        for (uint32_t t = 0; t < options.tracks.size(); ++t) {
            const std::span<const uint8_t> chunk = (t < frame.audio_chunks.size())
                ? std::span<const uint8_t>(frame.audio_chunks[t])
                : std::span<const uint8_t>{};

            if (chunk.size() > std::numeric_limits<uint32_t>::max()) {
                return std::unexpected(
                    Error{ErrorCode::OutOfRange, "Audio chunk is larger than 4 GiB."});
            }

            append_u32(out, static_cast<uint32_t>(chunk.size()));
            out.insert(out.end(), chunk.begin(), chunk.end());
        }

        out.insert(out.end(), frame.video_packet.begin(), frame.video_packet.end());
        out.resize(out.size() + (frame_stored_sizes[f] - frame_payload_sizes[f]), 0u);
    }

    if (out.size() != total_size) {
        return std::unexpected(Error{ErrorCode::InvalidState, "Container size mismatch."});
    }

    return out;
}

}  // namespace bink2

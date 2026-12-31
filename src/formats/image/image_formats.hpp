#pragma once

// Internal interface between the still-image dispatcher and the format readers. Every reader
// follows RAD rather than the format specifications: where RAD rounds differently, ignores a tag
// or rejects a legal file, so do these readers.

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace bink2::still {

using Bytes = std::span<const uint8_t>;

inline uint16_t le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

inline uint32_t le32(const uint8_t* p) noexcept {
    return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}

inline uint16_t be16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>((p[0] << 8) | p[1]);
}

inline uint32_t be32(const uint8_t* p) noexcept {
    return (static_cast<uint32_t>(be16(p)) << 16) | be16(p + 2);
}

struct Header {
    uint32_t width = 0;
    uint32_t height = 0;
    bool has_alpha = false;
};

// Top-down BGRA pixels, `width * height * 4` bytes.
using Pixels = std::vector<uint8_t>;

// `read_*_header` tells whether RAD accepts the file at all. `load_*` fills the pixels of an
// accepted file and returns false where RAD gives up on the pixel data.
bool read_png_header(Bytes file, Header& header);
bool load_png(Bytes file, const Header& header, Pixels& out);

bool read_tga_header(Bytes file, Header& header);
bool load_tga(Bytes file, const Header& header, Pixels& out);

bool read_bmp_header(Bytes file, Header& header);
bool load_bmp(Bytes file, const Header& header, Pixels& out);

bool read_tiff_header(Bytes file, Header& header);
bool load_tiff(Bytes file, const Header& header, Pixels& out);

bool read_jpeg_header(Bytes file, Header& header);
bool load_jpeg(Bytes file, const Header& header, Pixels& out);

// Where a table lies in a file: `at` is the offset of its first byte (0 = none), `size` the
// number of Huffman values or the precision nibble of a quantisation table.
struct JpegTableRef {
    uint32_t at = 0;
    uint16_t size = 0;
};

struct JpegTables {
    std::array<JpegTableRef, 4> quant{}, dc{}, ac{};
};

// Records the tables of one DQT or DHT segment that starts at `segment` (its 0xFF byte) and
// lies at `offset` in the file. Both return the length of the segment including the marker.
size_t collect_jpeg_quant_tables(
    Bytes segment,
    uint32_t offset,
    std::array<JpegTableRef, 4>& quant);
size_t collect_jpeg_huffman_tables(Bytes segment, uint32_t offset, JpegTables& tables);

// Samples of a JPEG inside a TIFF file: 1 byte (gray) or 3 bytes (B, G, R) per pixel,
// rows top-down.
struct JpegTarget {
    uint8_t* pixels = nullptr;
    size_t stride = 0;
    uint32_t width = 0;
    uint32_t rows = 0;
    uint32_t bytes_per_pixel = 0;
};

struct TiffJpeg {
    Bytes file;                          // The whole TIFF file, which `tables` refers to.
    const JpegTables* tables = nullptr;  // JPEGTables of the directory, or null.
    bool old_style = false;              // Compression 6.
    uint32_t rows_per_reset = 0xFFFFFFFFu;
};

bool load_jpeg_strip(Bytes strip, const TiffJpeg& tiff, const JpegTarget& target);

}  // namespace bink2::still

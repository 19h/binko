#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include <zlib.h>

namespace bink2::input_normalize_test {

inline std::vector<uint8_t> make_test_exr(
    uint32_t width,
    uint32_t height,
    const std::vector<std::string>& channels,
    const std::vector<float>& rgba,
    bool include_alpha,
    const float* chroma,
    int pixel_type,
    int32_t x0,
    int32_t y0) {
    std::vector<uint8_t> out;
    auto put_u32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v));
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v >> 16));
        out.push_back(static_cast<uint8_t>(v >> 24));
    };
    auto put_i32 = [&](int32_t v) {
        put_u32(static_cast<uint32_t>(v));
    };
    auto put_u64 = [&](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            out.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
    };
    auto put_str = [&](const char* s) {
        while (*s) {
            out.push_back(static_cast<uint8_t>(*s++));
        }
        out.push_back(0);
    };
    auto put_attr = [&](const char* name, const char* type, const std::vector<uint8_t>& data) {
        put_str(name);
        put_str(type);
        put_i32(static_cast<int32_t>(data.size()));
        out.insert(out.end(), data.begin(), data.end());
    };

    put_u32(20000630u);
    put_u32(2u);

    std::vector<uint8_t> ch;
    for (const auto& name : channels) {
        ch.insert(ch.end(), name.begin(), name.end());
        ch.push_back(0);

        int32_t type = pixel_type;
        ch.resize(ch.size() + 4);
        std::memcpy(ch.data() + ch.size() - 4, &type, 4);
        ch.push_back(0);
        ch.insert(ch.end(), {0, 0, 0});

        int32_t one = 1;
        ch.resize(ch.size() + 4);
        std::memcpy(ch.data() + ch.size() - 4, &one, 4);
        ch.resize(ch.size() + 4);
        std::memcpy(ch.data() + ch.size() - 4, &one, 4);
    }
    ch.push_back(0);
    put_attr("channels", "chlist", ch);
    put_attr("compression", "compression", {0});

    std::vector<uint8_t> box(16);
    int32_t boxv[4] =
        {x0, y0, x0 + static_cast<int32_t>(width) - 1, y0 + static_cast<int32_t>(height) - 1};
    std::memcpy(box.data(), boxv, 16);
    put_attr("dataWindow", "box2i", box);
    put_attr("displayWindow", "box2i", box);
    put_attr("lineOrder", "lineOrder", {0});

    std::vector<uint8_t> f4(4);
    float onef = 1.0f;
    std::memcpy(f4.data(), &onef, 4);
    put_attr("pixelAspectRatio", "float", f4);
    put_attr("screenWindowCenter", "v2f", std::vector<uint8_t>(8, 0));
    put_attr("screenWindowWidth", "float", f4);

    if (chroma != nullptr) {
        std::vector<uint8_t> cd(32);
        std::memcpy(cd.data(), chroma, 32);
        put_attr("chromaticities", "chromaticities", cd);
    }

    out.push_back(0);
    const size_t header_end = out.size();
    const size_t scanline_bytes =
        static_cast<size_t>(width) * channels.size() * (pixel_type == 1 ? 2u : 4u);
    std::vector<uint64_t> offsets(height);
    size_t offset = header_end + static_cast<size_t>(height) * 8u;

    for (uint32_t y = 0; y < height; ++y) {
        offsets[y] = offset;
        offset += 8u + scanline_bytes;
    }

    for (uint64_t v : offsets) {
        put_u64(v);
    }

    auto half_bits = [](float f) -> uint16_t {
        const uint32_t b = std::bit_cast<uint32_t>(f);
        const uint32_t sign = (b >> 16) & 0x8000u;
        const int32_t exp = static_cast<int32_t>((b >> 23) & 0xFFu) - 127 + 15;
        const uint32_t mant = (b >> 13) & 0x3FFu;

        if (exp <= 0) {
            return static_cast<uint16_t>(sign);
        }
        if (exp >= 31) {
            return static_cast<uint16_t>(sign | 0x7C00u);
        }

        return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | mant);
    };

    for (uint32_t y = 0; y < height; ++y) {
        put_i32(y0 + static_cast<int32_t>(y));
        put_i32(static_cast<int32_t>(scanline_bytes));

        // Standard OpenEXR scanline layout: channel-planar per scanline.
        for (const auto& name : channels) {
            for (uint32_t x = 0; x < width; ++x) {
                const size_t base = (static_cast<size_t>(y) * width + x) * 4u;
                float val = 1.0f;

                if (name == "R") {
                    val = rgba[base + 0];
                } else if (name == "G") {
                    val = rgba[base + 1];
                } else if (name == "B") {
                    val = rgba[base + 2];
                } else if (name == "A") {
                    val = include_alpha ? rgba[base + 3] : 1.0f;
                }

                if (pixel_type == 1) {
                    const uint16_t h = half_bits(val);
                    out.push_back(static_cast<uint8_t>(h));
                    out.push_back(static_cast<uint8_t>(h >> 8));
                } else {
                    const uint32_t b = std::bit_cast<uint32_t>(val);
                    put_u32(b);
                }
            }
        }
    }

    return out;
}

inline uint16_t test_half_bits(float f) {
    const uint32_t b = std::bit_cast<uint32_t>(f);
    const uint32_t sign = (b >> 16) & 0x8000u;
    const int32_t exp = static_cast<int32_t>((b >> 23) & 0xFFu) - 127 + 15;
    const uint32_t mant = (b >> 13) & 0x3FFu;

    if (exp <= 0) {
        return static_cast<uint16_t>(sign);
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7C00u);
    }

    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | mant);
}

struct TestExrBuildOptions {
    int compression = 0;  // 0..3 (PIZ uses the embedded fixture)
    bool tiled = false;
    uint32_t tile_w = 4;
    uint32_t tile_h = 4;
    int32_t x0 = 0;
    int32_t y0 = 0;
    int line_order = 0;
};

inline void test_exr_reorder_predict(std::vector<uint8_t>& raw) {
    if (raw.empty()) {
        return;
    }

    std::vector<uint8_t> tmp(raw.size());
    const size_t half = (raw.size() + 1u) / 2u;
    size_t t1 = 0;
    size_t t2 = half;
    size_t s = 0;

    while (s < raw.size()) {
        tmp[t1++] = raw[s++];
        if (s < raw.size()) {
            tmp[t2++] = raw[s++];
        }
    }

    uint32_t prev = tmp[0];
    for (size_t i = 1; i < tmp.size(); ++i) {
        const uint32_t cur = tmp[i];
        tmp[i] = static_cast<uint8_t>(cur - prev + 128u);
        prev = cur;
    }

    raw.swap(tmp);
}

inline std::vector<uint8_t> test_exr_rle_compress(const std::vector<uint8_t>& in) {
    std::vector<uint8_t> out;
    size_t i = 0;

    while (i < in.size()) {
        size_t j = i + 1;
        while (j < in.size() && in[j] == in[i] && j - i < 128u) {
            ++j;
        }

        if (j - i >= 3u) {
            out.push_back(static_cast<uint8_t>(j - i - 1u));
            out.push_back(in[i]);
            i = j;
        } else {
            const size_t start = i;
            i = j;

            while (i < in.size() && i - start < 127u) {
                if (i + 2u < in.size() && in[i] == in[i + 1u] && in[i] == in[i + 2u]) {
                    break;
                }
                ++i;
            }

            const size_t count = i - start;
            out.push_back(static_cast<uint8_t>(static_cast<int8_t>(-static_cast<int>(count))));
            out.insert(
                out.end(),
                in.begin() + static_cast<ptrdiff_t>(start),
                in.begin() + static_cast<ptrdiff_t>(i));
        }
    }

    return out;
}

inline std::vector<uint8_t> test_exr_compress_chunk(
    const std::vector<uint8_t>& raw,
    int compression) {
    if (compression == 0 || raw.empty()) {
        return raw;
    }

    std::vector<uint8_t> tmp = raw;
    test_exr_reorder_predict(tmp);

    if (compression == 1) {
        std::vector<uint8_t> out = test_exr_rle_compress(tmp);
        if (out.size() >= raw.size()) {
            return raw;
        }

        return out;
    }

    // ZIPS (2) and ZIP (3) both use a zlib stream per chunk.
    uLongf bound = compressBound(static_cast<uLong>(tmp.size()));
    std::vector<uint8_t> out(static_cast<size_t>(bound));

    if (compress2(out.data(), &bound, tmp.data(), static_cast<uLong>(tmp.size()), 6) != Z_OK) {
        return raw;
    }

    out.resize(static_cast<size_t>(bound));
    if (out.size() >= raw.size()) {
        return raw;
    }

    return out;
}

inline std::vector<uint8_t> make_test_exr_ex(
    uint32_t width,
    uint32_t height,
    const std::vector<std::string>& channels,
    const std::vector<float>& rgba,
    bool include_alpha,
    int pixel_type,
    const float* chroma,
    const TestExrBuildOptions& opt) {
    std::vector<uint8_t> out;
    auto put_u32 = [&](uint32_t v) {
        out.push_back(static_cast<uint8_t>(v));
        out.push_back(static_cast<uint8_t>(v >> 8));
        out.push_back(static_cast<uint8_t>(v >> 16));
        out.push_back(static_cast<uint8_t>(v >> 24));
    };
    auto put_i32 = [&](int32_t v) {
        put_u32(static_cast<uint32_t>(v));
    };
    auto put_u64 = [&](uint64_t v) {
        for (int i = 0; i < 8; ++i) {
            out.push_back(static_cast<uint8_t>(v >> (8 * i)));
        }
    };
    auto put_str = [&](const char* s) {
        while (*s) {
            out.push_back(static_cast<uint8_t>(*s++));
        }
        out.push_back(0);
    };
    auto put_attr = [&](const char* name, const char* type, const std::vector<uint8_t>& data) {
        put_str(name);
        put_str(type);
        put_i32(static_cast<int32_t>(data.size()));
        out.insert(out.end(), data.begin(), data.end());
    };
    auto encode_row = [&](uint32_t y_rel, uint32_t x0, uint32_t row_w, std::vector<uint8_t>& dst) {
        for (const auto& name : channels) {
            for (uint32_t x = 0; x < row_w; ++x) {
                const size_t base = (static_cast<size_t>(y_rel) * width + (x0 + x)) * 4u;
                float val = 1.0f;

                if (name == "R") {
                    val = rgba[base + 0u];
                } else if (name == "G") {
                    val = rgba[base + 1u];
                } else if (name == "B") {
                    val = rgba[base + 2u];
                } else if (name == "A") {
                    val = include_alpha ? rgba[base + 3u] : 1.0f;
                }

                if (pixel_type == 1) {
                    const uint16_t h = test_half_bits(val);
                    dst.push_back(static_cast<uint8_t>(h));
                    dst.push_back(static_cast<uint8_t>(h >> 8));
                } else if (pixel_type == 0) {
                    const uint32_t b = static_cast<uint32_t>(val);
                    dst.push_back(static_cast<uint8_t>(b));
                    dst.push_back(static_cast<uint8_t>(b >> 8));
                    dst.push_back(static_cast<uint8_t>(b >> 16));
                    dst.push_back(static_cast<uint8_t>(b >> 24));
                } else {
                    const uint32_t b = std::bit_cast<uint32_t>(val);
                    dst.push_back(static_cast<uint8_t>(b));
                    dst.push_back(static_cast<uint8_t>(b >> 8));
                    dst.push_back(static_cast<uint8_t>(b >> 16));
                    dst.push_back(static_cast<uint8_t>(b >> 24));
                }
            }
        }
    };
    auto encode_block = [&](uint32_t y_rel0, uint32_t x0, uint32_t row_w, uint32_t rows) {
        std::vector<uint8_t> raw;
        for (uint32_t v = 0; v < rows; ++v) {
            encode_row(y_rel0 + v, x0, row_w, raw);
        }

        return raw;
    };

    struct Payload {
        int32_t a = 0;
        int32_t b = 0;
        std::vector<uint8_t> data;
    };

    std::vector<Payload> payloads;
    if (opt.tiled) {
        for (uint32_t ty = 0; ty < height; ty += opt.tile_h) {
            const uint32_t ah = std::min(opt.tile_h, height - ty);

            for (uint32_t tx = 0; tx < width; tx += opt.tile_w) {
                const uint32_t aw = std::min(opt.tile_w, width - tx);
                Payload p;
                p.a = static_cast<int32_t>(tx / opt.tile_w);
                p.b = static_cast<int32_t>(ty / opt.tile_h);
                const auto raw = encode_block(ty, tx, aw, ah);
                p.data = test_exr_compress_chunk(raw, opt.compression);
                payloads.push_back(std::move(p));
            }
        }
    } else {
        const uint32_t chunk_lines = (opt.compression == 3) ? 16u : 1u;

        for (uint32_t y = 0; y < height; y += chunk_lines) {
            const uint32_t lines = std::min(chunk_lines, height - y);
            Payload p;
            p.a = opt.y0 + static_cast<int32_t>(y);
            const auto raw = encode_block(y, 0, width, lines);
            p.data = test_exr_compress_chunk(raw, opt.compression);
            payloads.push_back(std::move(p));
        }
    }

    put_u32(20000630u);
    put_u32(2u | (opt.tiled ? 0x200u : 0u));

    std::vector<uint8_t> ch;
    for (const auto& name : channels) {
        ch.insert(ch.end(), name.begin(), name.end());
        ch.push_back(0);

        const uint32_t type = static_cast<uint32_t>(pixel_type);
        for (int i = 0; i < 4; ++i) {
            ch.push_back(static_cast<uint8_t>(type >> (8 * i)));
        }
        ch.push_back(0);
        ch.insert(ch.end(), {0, 0, 0});

        for (int i = 0; i < 4; ++i) {
            ch.push_back(i == 0 ? 1 : 0);
        }
        for (int i = 0; i < 4; ++i) {
            ch.push_back(i == 0 ? 1 : 0);
        }
    }
    ch.push_back(0);
    put_attr("channels", "chlist", ch);
    put_attr("compression", "compression", {static_cast<uint8_t>(opt.compression)});

    std::vector<uint8_t> box(16);
    const int32_t boxv[4] = {
        opt.x0,
        opt.y0,
        opt.x0 + static_cast<int32_t>(width) - 1,
        opt.y0 + static_cast<int32_t>(height) - 1};
    std::memcpy(box.data(), boxv, 16);
    put_attr("dataWindow", "box2i", box);
    put_attr("displayWindow", "box2i", box);
    put_attr("lineOrder", "lineOrder", {static_cast<uint8_t>(opt.line_order)});

    std::vector<uint8_t> f4(4);
    const float onef = 1.0f;
    std::memcpy(f4.data(), &onef, 4);
    put_attr("pixelAspectRatio", "float", f4);
    put_attr("screenWindowCenter", "v2f", std::vector<uint8_t>(8, 0));
    put_attr("screenWindowWidth", "float", f4);

    if (opt.tiled) {
        std::vector<uint8_t> td(9, 0);
        const uint32_t tw = opt.tile_w;
        const uint32_t th = opt.tile_h;

        std::memcpy(td.data(), &tw, 4);
        std::memcpy(td.data() + 4, &th, 4);
        put_attr("tiles", "tiledesc", td);
    }

    if (chroma != nullptr) {
        std::vector<uint8_t> cd(32);
        std::memcpy(cd.data(), chroma, 32);
        put_attr("chromaticities", "chromaticities", cd);
    }

    out.push_back(0);
    const size_t header_end = out.size();
    std::vector<uint64_t> offsets(payloads.size());
    size_t cursor = header_end + payloads.size() * 8u;

    for (size_t i = 0; i < payloads.size(); ++i) {
        offsets[i] = cursor;
        cursor += (opt.tiled ? 20u : 8u) + payloads[i].data.size();
    }

    for (uint64_t v : offsets) {
        put_u64(v);
    }

    for (const auto& p : payloads) {
        if (opt.tiled) {
            put_i32(p.a);
            put_i32(p.b);
            put_i32(0);
            put_i32(0);
            put_i32(static_cast<int32_t>(p.data.size()));
        } else {
            put_i32(p.a);
            put_i32(static_cast<int32_t>(p.data.size()));
        }
        out.insert(out.end(), p.data.begin(), p.data.end());
    }

    return out;
}

inline std::vector<uint8_t> test_hex_decode(const char* hex) {
    std::vector<uint8_t> out;
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }

        return 0;
    };

    for (const char* p = hex; p[0] != 0 && p[1] != 0; p += 2) {
        out.push_back(static_cast<uint8_t>((nibble(p[0]) << 4) | nibble(p[1])));
    }

    return out;
}

}  // namespace bink2::input_normalize_test

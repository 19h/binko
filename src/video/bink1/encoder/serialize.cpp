#include "video/bink1/encoder/detail.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <vector>

namespace bink2::bink1_encoder_detail {

namespace {

struct PlaneRowPlan {
    std::vector<uint8_t> type;
    std::vector<uint8_t> type16;
    std::vector<uint8_t> color;
    std::vector<uint8_t> bits2;

    std::vector<int16_t> dct;
    std::vector<int16_t> mdct;
    std::vector<int16_t> mx;
    std::vector<int16_t> my;
    std::vector<int16_t> pat;

    std::vector<DctPlan> inline_dct;
};

class Bink1BundleWriter {
public:
    enum class Mode {
        RleHuff4,
        Color8,
        Huff4,
        PairHuff4,
        SignedHuff4,
        Delta16Unsigned,
        Delta16Signed
    };

    explicit Bink1BundleWriter(BitWriter& bw)
        : bw_(bw) {
    }

    void plan(
        std::vector<int16_t> values,
        std::vector<uint32_t> row_counts,
        uint32_t max_units,
        uint32_t count_bits,
        uint32_t count_limit,
        bool xor_count,
        Mode mode,
        const Huff4Encoder* table_a = nullptr,
        const Huff4Encoder* table_b = nullptr,
        const std::array<Huff4Encoder, 16>* color_hi = nullptr) {
        values_ = std::move(values);
        row_counts_ = std::move(row_counts);
        max_units_ = std::min(max_units, count_limit);
        count_bits_ = count_bits;
        xor_count_ = xor_count;
        mode_ = mode;

        table_a_ = table_a;
        table_b_ = table_b;
        color_hi_ = color_hi;
        color_hi_state_ = 0;

        stat_count_ = 0;
        stat_bits_ = 0;
    }

    [[nodiscard]] uint32_t stat_count() const noexcept {
        return stat_count_;
    }

    [[nodiscard]] uint32_t stat_bits() const noexcept {
        return stat_bits_;
    }

    void begin_row() {
        const size_t row = row_cursor_++;

        if (errored_ || buffered_ != 0) {
            return;
        }

        const uint64_t bits_before = bw_.bits_written();

        size_t next_used = row;
        while (next_used < row_counts_.size() && row_counts_[next_used] == 0) {
            ++next_used;
        }

        if (next_used >= row_counts_.size()) {
            write_count(0);
            errored_ = true;
            return;
        }

        if (row_counts_[next_used] > max_units_) {
            write_count(0);
            errored_ = true;
            return;
        }

        // RAD's first pass closes a bundle chunk at the first row boundary
        // where the accumulated count reaches 512.
        uint32_t count = 0;
        for (size_t k = row; k < row_counts_.size(); ++k) {
            count += row_counts_[k];
            if (count >= 512u) {
                break;
            }
        }

        if (count == 0) {
            write_count(0);
            errored_ = true;
            return;
        }

        write_count(count);
        const auto begin = values_.begin() + static_cast<ptrdiff_t>(emit_pos_);

        switch (mode_) {
            case Mode::RleHuff4: {
                // Exact RLE state machine.
                auto emit_run = [&](uint8_t sym, uint32_t run) {
                    while (run > 0) {
                        if (run > 32u) {
                            write_huff4_symbol(bw_, *table_a_, 15);
                            run -= 32u;
                        } else if (run > 12u) {
                            write_huff4_symbol(bw_, *table_a_, 14);
                            run -= 12u;
                        } else if (run > 8u) {
                            write_huff4_symbol(bw_, *table_a_, 13);
                            run -= 8u;
                        } else if (run > 4u) {
                            write_huff4_symbol(bw_, *table_a_, 12);
                            run -= 4u;
                        } else {
                            for (uint32_t k = 0; k < run; ++k) {
                                write_huff4_symbol(bw_, *table_a_, sym);
                            }
                            run = 0;
                        }
                    }
                };

                uint8_t last = 0;
                uint32_t run = 0;
                bool first = true;

                for (uint32_t i = 0; i < count; ++i) {
                    const uint8_t v = static_cast<uint8_t>(values_[emit_pos_ + i]);
                    if (v == last) {
                        ++run;
                    } else {
                        if (first) {
                            bw_.write_bit(false);
                            first = false;
                        }
                        if (run != 0) {
                            emit_run(last, run);
                            run = 0;
                        }
                        write_huff4_symbol(bw_, *table_a_, v);
                        last = v;
                    }
                }

                if (run != 0) {
                    if (first) {
                        bw_.write_bit(true);
                        bw_.write_bits(0u, 4u);
                    } else {
                        emit_run(last, run);
                    }
                }

                break;
            }
            case Mode::Color8: {
                const bool same = std::all_of(begin, begin + count, [&](int16_t v) {
                    return v == *begin;
                });
                const uint32_t n = same ? 1u : count;

                bw_.write_bit(same);
                for (uint32_t i = 0; i < n; ++i) {
                    const uint8_t v = static_cast<uint8_t>(values_[emit_pos_ + i]);
                    const uint8_t hi = static_cast<uint8_t>(v >> 4);

                    write_huff4_symbol(bw_, (*color_hi_)[color_hi_state_], hi);
                    color_hi_state_ = hi;
                    write_huff4_symbol(bw_, *table_b_, static_cast<uint8_t>(v & 0x0Fu));
                }

                break;
            }
            case Mode::Huff4: {
                // RAD only emits the constant form for an all-zero
                // refill (flag 1 followed by a zero 4-bit value).
                const bool same = std::all_of(begin, begin + count, [&](int16_t v) {
                    return v == 0;
                });

                if (same) {
                    bw_.write_bit(true);
                    bw_.write_bits(0u, 4u);
                } else {
                    bw_.write_bit(false);
                    for (uint32_t i = 0; i < count; ++i) {
                        const uint8_t v = static_cast<uint8_t>(values_[emit_pos_ + i]);
                        write_huff4_symbol(bw_, *table_a_, v);
                    }
                }

                break;
            }
            case Mode::PairHuff4: {
                for (uint32_t i = 0; i < count; ++i) {
                    const uint8_t v = static_cast<uint8_t>(values_[emit_pos_ + i]);

                    write_huff4_symbol(bw_, *table_a_, static_cast<uint8_t>(v & 0x0Fu));
                    write_huff4_symbol(bw_, *table_a_, static_cast<uint8_t>(v >> 4));
                }

                break;
            }
            case Mode::SignedHuff4: {
                // Here, too, RAD only emits the constant form for
                // an all-zero refill; nonzero constant runs use literal codes.
                const bool same = std::all_of(begin, begin + count, [&](int16_t v) {
                    return v == 0;
                });

                if (same) {
                    bw_.write_bit(true);
                    bw_.write_bits(0u, 4u);
                } else {
                    bw_.write_bit(false);
                    for (uint32_t i = 0; i < count; ++i) {
                        const int8_t sv = static_cast<int8_t>(values_[emit_pos_ + i]);
                        const uint8_t mag = static_cast<uint8_t>(std::abs(static_cast<int>(sv)));

                        write_huff4_symbol(bw_, *table_a_, mag);
                        if (mag != 0) {
                            bw_.write_bit(sv < 0);
                        }
                    }
                }

                break;
            }
            case Mode::Delta16Unsigned:
            case Mode::Delta16Signed: {
                const bool is_signed = (mode_ == Mode::Delta16Signed);
                int32_t first = values_[emit_pos_];

                if (!is_signed) {
                    first = std::clamp<int32_t>(first, 0, 2047);
                    bw_.write_bits(static_cast<uint32_t>(first), 11u);
                } else {
                    first = std::clamp<int32_t>(first, -1023, 1023);
                    const uint32_t mag = static_cast<uint32_t>(std::abs(first));
                    bw_.write_bits(mag, 10u);
                    if (mag != 0) {
                        bw_.write_bit(first < 0);
                    }
                }

                int32_t acc = first;
                uint32_t rem = count - 1u;
                size_t idx = emit_pos_ + 1u;

                while (rem > 0) {
                    const uint32_t grp = std::min<uint32_t>(rem, 8u);
                    int32_t deltas[8]{};
                    uint32_t max_abs = 0;
                    int32_t probe = acc;

                    for (uint32_t i = 0; i < grp; ++i) {
                        const int32_t v = values_[idx + i];
                        deltas[i] = v - probe;
                        probe = v;
                        max_abs =
                            std::max<uint32_t>(max_abs, static_cast<uint32_t>(std::abs(deltas[i])));
                    }

                    const uint32_t dbits = std::min<uint32_t>(15u, bit_width_u32(max_abs));
                    bw_.write_bits(dbits, 4u);
                    if (dbits != 0) {
                        for (uint32_t i = 0; i < grp; ++i) {
                            const int32_t d = deltas[i];
                            const uint32_t mag = static_cast<uint32_t>(std::abs(d));
                            bw_.write_bits(mag, dbits);
                            if (d != 0) {
                                bw_.write_bit(d < 0);
                            }
                        }
                    }

                    acc = probe;
                    idx += grp;
                    rem -= grp;
                }

                break;
            }
        }

        stat_count_ += count;
        stat_bits_ += static_cast<uint32_t>(bw_.bits_written() - bits_before);
        emit_pos_ += count;
        buffered_ = count;
    }

    void consume(uint32_t units) noexcept {
        assert(units <= buffered_);
        buffered_ -= units;
    }

private:
    void write_count(uint32_t count) noexcept {
        bw_.write_bits(xor_count_ ? (count ^ 0xBBu) : count, count_bits_);
    }

    BitWriter& bw_;
    std::vector<int16_t> values_;
    std::vector<uint32_t> row_counts_;

    uint32_t max_units_{0};
    uint32_t count_bits_{0};
    bool xor_count_{false};
    Mode mode_{Mode::RleHuff4};
    bool errored_{false};
    size_t emit_pos_{0};
    size_t row_cursor_{0};
    uint32_t buffered_{0};

    const Huff4Encoder* table_a_{nullptr};
    const Huff4Encoder* table_b_{nullptr};
    const std::array<Huff4Encoder, 16>* color_hi_{nullptr};
    uint8_t color_hi_state_{0};

    uint32_t stat_count_{0};
    uint32_t stat_bits_{0};
};

// Encodes one padded Bink 1 plane using uniform 16x16 scaled fills, 8x8 fills,
// and 8x8 raw blocks. The bundle scheduler mirrors the decoder's refill timing
// exactly, which is also the foundation for the DCT/motion bundle modes.
void bink1_flush_rle_hist(std::array<uint32_t, 16>& hist, int sym, uint32_t count) noexcept {
    while (count > 0) {
        if (count > 32u) {
            hist[15]++;
            count -= 32u;
        } else if (count > 12u) {
            hist[14]++;
            count -= 12u;
        } else if (count > 8u) {
            hist[13]++;
            count -= 8u;
        } else if (count > 4u) {
            hist[12]++;
            count -= 4u;
        } else {
            hist[static_cast<size_t>(sym)] += count;
            count = 0;
        }
    }
}

void add_bink1_rle_rows_histogram(
    const std::vector<int16_t>& values,
    const std::vector<uint32_t>& row_counts,
    std::array<uint32_t, 16>& hist) noexcept {
    int low = 0;
    uint32_t high = 0;
    size_t pos = 0;

    for (uint32_t rc : row_counts) {
        for (uint32_t i = 0; i < rc && pos < values.size(); ++i) {
            const int v = static_cast<uint8_t>(values[pos++]);
            if (v == low) {
                ++high;
            } else {
                bink1_flush_rle_hist(hist, low, high);
                hist[static_cast<size_t>(v)]++;
                low = v;
                high = 0;
            }
        }
        bink1_flush_rle_hist(hist, low, high);
        high = 0;
    }
}

// Emits RAD's exact pattern mask bytes and color order.
void bink1_pattern_emit(
    const uint8_t src[64],
    uint16_t word,
    uint8_t masks[8],
    uint8_t colors[2]) noexcept {
    const int lo = word & 0xFF;
    const int hi = (word >> 8) & 0xFF;
    uint8_t m[8]{};
    int low_count = 0;

    for (int r = 0; r < 8; ++r) {
        uint8_t bits = 0;

        for (int c = 0; c < 8; ++c) {
            const int pix = src[r * 8 + c];
            const int d_lo = std::abs(pix - lo);
            const int d_hi = std::abs(pix - hi);

            if (d_lo >= d_hi) {
                bits = static_cast<uint8_t>(bits | (1u << c));
            } else {
                ++low_count;
            }
        }

        m[r] = bits;
    }

    if (low_count >= 32) {
        for (int r = 0; r < 8; ++r) {
            masks[r] = m[r];
        }

        colors[0] = static_cast<uint8_t>(lo);
        colors[1] = static_cast<uint8_t>(hi);
    } else {
        for (int r = 0; r < 8; ++r) {
            masks[r] = static_cast<uint8_t>(~m[r]);
        }

        colors[0] = static_cast<uint8_t>(hi);
        colors[1] = static_cast<uint8_t>(lo);
    }
}

constexpr std::array<uint8_t, 64> kSubbandPerm = {{
    0,  1,  4,  5,  8,  9,  12, 13, 2,  3,  6,  7,  10, 11, 14, 15, 24, 25, 44, 45, 16, 17,
    20, 21, 26, 27, 46, 47, 18, 19, 22, 23, 28, 29, 32, 33, 48, 49, 52, 53, 30, 31, 34, 35,
    50, 51, 54, 55, 36, 37, 40, 41, 56, 57, 60, 61, 38, 39, 42, 43, 58, 59, 62, 63,
}};

struct ComputedDct {
    DctPlan plan;
    std::array<int16_t, 64> coeff{};
};

[[nodiscard]] ComputedDct bink1_build_dct_from_transform(
    const int32_t dct[64],
    bool inter,
    uint8_t q) noexcept {
    ComputedDct out;
    out.plan.q = q;

    if (inter) {
        bink1_quant_inter(dct, q, out.coeff.data());
    } else {
        bink1_quant(dct, q, out.coeff.data());
    }

    if (inter && out.coeff[0] < -1023) {
        out.coeff[0] = -1023;
    }

    if (!inter) {
        out.plan.dc = static_cast<int16_t>(std::clamp<int>(out.coeff[0], 0, 2047));
    } else {
        out.plan.dc = out.coeff[0];
    }

    out.plan.raw.fill(0);
    uint32_t max_mag = 0;

    for (uint32_t i = 1; i < 64; ++i) {
        const uint8_t slot = kSubbandPerm[i];
        out.plan.raw[slot] = out.coeff[i];
        max_mag = std::max<uint32_t>(
            max_mag,
            static_cast<uint32_t>(std::abs(static_cast<int>(out.coeff[i]))));
    }

    out.plan.n_bits = static_cast<uint8_t>(std::min<uint32_t>(15u, bit_width_u32(max_mag)));

    return out;
}

[[nodiscard]] ComputedDct bink1_build_intra_dct(const uint8_t src[64], uint8_t q) noexcept {
    int32_t dct[64];

    bink1_fwd_dct(src, dct);

    return bink1_build_dct_from_transform(dct, false, q);
}

[[nodiscard]] ComputedDct bink1_build_inter_dct(
    const uint8_t src[64],
    const uint8_t prev_mv[64],
    uint8_t q) noexcept {
    int8_t residual[64];

    for (int i = 0; i < 64; ++i) {
        residual[i] = static_cast<int8_t>(static_cast<uint8_t>(src[i] - prev_mv[i]));
    }

    int32_t dct[64];
    bink1_fwd_dct_signed(residual, dct);

    return bink1_build_dct_from_transform(dct, true, q);
}

// Legacy BIKf/g/h color bundles use a 128-centered signed remap: raw < 0x80
// stands for 0x80 + raw, raw >= 0x80 for 0x80 - (raw & 0x7f). Encode the
// inverse for the pixel values 1..255 that it covers; pixel 0 has no exact
// inverse (RAD's old limited-range pipeline only emits 1..255 for color
// blocks) and maps to 1 (raw 0xff).
[[nodiscard]] inline uint8_t bink1_legacy_encode_color(uint8_t pixel) noexcept {
    if (pixel >= 128u) {
        return static_cast<uint8_t>(pixel - 128u);
    }
    if (pixel == 0u) {
        return 0xffu;
    }

    return static_cast<uint8_t>(0x100u - pixel);
}

[[nodiscard]] inline uint8_t bink1_legacy_decode_color(uint8_t raw) noexcept {
    return (raw & 0x80u) ? static_cast<uint8_t>(0x80u - (raw & 0x7fu))
                         : static_cast<uint8_t>(0x80u + raw);
}

}  // namespace

// Exact BIKk plane encoder.
[[nodiscard]] std::vector<uint8_t> bink1_serialize_exact_plane(
    const PaddedPlane& plane,
    const std::vector<ExactBlock>& low,
    size_t low_base,
    const PaddedPlane* prev,
    PaddedPlane* recon_out,
    Bink1PlaneStats* stats_out,
    bool modern_format,
    bool legacy_color) {
    const uint32_t w = plane.width;
    const uint32_t h = plane.height;
    const uint32_t bw = w >> 3;
    const uint32_t rows = h >> 3;

    if (recon_out != nullptr) {
        recon_out->width = w;
        recon_out->height = h;
        recon_out->pixels.assign(static_cast<size_t>(w) * h, 0u);
    }

    auto load_block =
        [](const uint8_t* base, uint32_t stride, int bx, int by, uint8_t out[64]) noexcept {
            for (int r = 0; r < 8; ++r) {
                const uint8_t* p = base + static_cast<size_t>(by + r) * stride + bx;
                for (int c = 0; c < 8; ++c) {
                    out[r * 8 + c] = p[c];
                }
            }
        };
    auto store_block = [&](uint32_t bx, uint32_t by, const uint8_t blk[64]) noexcept {
        if (recon_out == nullptr) {
            return;
        }
        for (uint32_t r = 0; r < 8; ++r) {
            uint8_t* d =
                recon_out->pixels.data() + static_cast<size_t>(by + r) * recon_out->width + bx;
            for (uint32_t c = 0; c < 8; ++c) {
                d[c] = blk[r * 8 + c];
            }
        }
    };
    auto store_block16 = [&](uint32_t bx, uint32_t by, const uint8_t blk[64]) noexcept {
        if (recon_out == nullptr) {
            return;
        }
        for (uint32_t r = 0; r < 16; ++r) {
            uint8_t* d =
                recon_out->pixels.data() + static_cast<size_t>(by + r) * recon_out->width + bx;
            for (uint32_t c = 0; c < 16; ++c) {
                d[c] = blk[(r >> 1) * 8 + (c >> 1)];
            }
        }
    };
    auto load_src8 = [&](uint32_t bx, uint32_t by, uint8_t out[64]) noexcept {
        load_block(plane.pixels.data(), w, static_cast<int>(bx), static_cast<int>(by), out);
    };
    auto load_prev8 = [&](int bx, int by, uint8_t out[64]) noexcept {
        if (prev == nullptr) {
            for (int i = 0; i < 64; ++i) {
                out[i] = 0;
            }
            return;
        }
        load_block(prev->pixels.data(), prev->width, bx, by, out);
    };
    auto load_src16 = [&](uint32_t bx, uint32_t by, uint8_t out[256]) noexcept {
        for (uint32_t r = 0; r < 16; ++r) {
            const uint8_t* p = plane.pixels.data() + static_cast<size_t>(by + r) * w + bx;
            for (uint32_t c = 0; c < 16; ++c) {
                out[r * 16 + c] = p[c];
            }
        }
    };
    auto pattern_recon =
        [](const uint8_t masks[8], const uint8_t colors[2], uint8_t out[64]) noexcept {
            for (int r = 0; r < 8; ++r) {
                for (int c = 0; c < 8; ++c) {
                    out[r * 8 + c] = ((masks[r] >> c) & 1u) ? colors[1] : colors[0];
                }
            }
        };
    auto enc_color = [&](uint8_t c) noexcept {
        return legacy_color ? bink1_legacy_encode_color(c) : c;
    };
    auto dec_color = [&](uint8_t c) noexcept {
        return legacy_color ? bink1_legacy_decode_color(bink1_legacy_encode_color(c)) : c;
    };

    std::vector<PlaneRowPlan> plans(rows);

    for (uint32_t row = 0; row < rows; ++row) {
        const uint32_t y = row * 8;
        uint32_t x = 0;

        while (x < w) {
            const uint32_t col = x >> 3;
            const auto& blk = low[low_base + static_cast<size_t>(row) * bw + col];

            switch (blk.cm) {
                case 0:
                    plans[row].type.push_back(0);
                    if (recon_out != nullptr) {
                        uint8_t b[64];
                        load_prev8(static_cast<int>(x), static_cast<int>(y), b);
                        store_block(x, y, b);
                    }

                    x += 8;
                    break;
                case 1: {
                    plans[row].type.push_back(1);
                    if ((y & 8u) == 0u && x + 16 <= w && y + 16 <= h) {
                        const int sub = low[low_base + static_cast<size_t>(row) * bw + col + 1].cm;

                        if (sub == 3 || sub == 5 || sub == 6 || sub == 8 || sub == 9) {
                            plans[row].type16.push_back(static_cast<uint8_t>(sub));
                            uint8_t src16[256];
                            load_src16(x, y, src16);

                            if (sub == 5) {
                                uint8_t down[64];
                                bink1_downsample16to8(src16, down);
                                const auto cd =
                                    bink1_build_intra_dct(down, static_cast<uint8_t>(blk.cv & 15));
                                plans[row].dct.push_back(cd.plan.dc);
                                plans[row].inline_dct.push_back(cd.plan);
                                if (recon_out != nullptr) {
                                    uint8_t rec8[64];
                                    bink1_idct_8x8(
                                        cd.coeff.data(),
                                        static_cast<uint8_t>(blk.cv & 15),
                                        rec8);
                                    store_block16(x, y, rec8);
                                }
                            } else if (sub == 6) {
                                const uint8_t c = static_cast<uint8_t>(blk.cv);
                                const uint8_t stored = enc_color(c);
                                plans[row].color.push_back(stored);
                                if (recon_out != nullptr) {
                                    uint8_t rec8[64];
                                    const uint8_t dc = dec_color(c);
                                    for (int k = 0; k < 64; ++k) {
                                        rec8[k] = dc;
                                    }
                                    store_block16(x, y, rec8);
                                }
                            } else if (sub == 8) {
                                uint8_t down[64];
                                bink1_downsample16to8(src16, down);
                                uint8_t masks[8];
                                uint8_t colors[2];
                                bink1_pattern_emit(
                                    down,
                                    static_cast<uint16_t>(blk.cv),
                                    masks,
                                    colors);

                                for (int k = 0; k < 8; ++k) {
                                    plans[row].bits2.push_back(masks[k]);
                                }
                                plans[row].color.push_back(enc_color(colors[0]));
                                plans[row].color.push_back(enc_color(colors[1]));
                                if (recon_out != nullptr) {
                                    uint8_t rec8[64];
                                    const uint8_t dcols[2] = {
                                        dec_color(colors[0]),
                                        dec_color(colors[1])};
                                    pattern_recon(masks, dcols, rec8);
                                    store_block16(x, y, rec8);
                                }
                            } else if (sub == 9) {
                                uint8_t down[64];
                                bink1_downsample16to8(src16, down);
                                uint8_t rec[64];
                                for (int k = 0; k < 64; ++k) {
                                    plans[row].color.push_back(enc_color(down[k]));
                                    rec[k] = dec_color(down[k]);
                                }

                                if (recon_out != nullptr) {
                                    store_block16(x, y, rec);
                                }
                            }
                        }
                    }

                    (void)blk;
                    x += 16;
                    break;
                }
                case 2: {
                    plans[row].type.push_back(2);
                    plans[row].mx.push_back(static_cast<int16_t>(blk.dx));
                    plans[row].my.push_back(static_cast<int16_t>(blk.dy));
                    if (recon_out != nullptr) {
                        uint8_t b[64];
                        load_prev8(static_cast<int>(x) + blk.dx, static_cast<int>(y) + blk.dy, b);
                        store_block(x, y, b);
                    }

                    x += 8;
                    break;
                }
                case 5: {
                    plans[row].type.push_back(5);
                    uint8_t src[64];
                    load_src8(x, y, src);
                    const uint8_t q = static_cast<uint8_t>(blk.cv & 15);
                    const auto cd = bink1_build_intra_dct(src, q);

                    plans[row].dct.push_back(cd.plan.dc);
                    plans[row].inline_dct.push_back(cd.plan);
                    if (recon_out != nullptr) {
                        uint8_t rec8[64];
                        bink1_idct_8x8(cd.coeff.data(), q, rec8);
                        store_block(x, y, rec8);
                    }

                    x += 8;
                    break;
                }
                case 6: {
                    plans[row].type.push_back(6);
                    const uint8_t c = static_cast<uint8_t>(blk.cv);
                    plans[row].color.push_back(enc_color(c));
                    if (recon_out != nullptr) {
                        uint8_t b[64];
                        const uint8_t dc = dec_color(c);
                        for (int k = 0; k < 64; ++k) {
                            b[k] = dc;
                        }
                        store_block(x, y, b);
                    }

                    x += 8;
                    break;
                }
                case 7: {
                    plans[row].type.push_back(7);
                    uint8_t src[64];
                    uint8_t prev_mv[64];
                    load_src8(x, y, src);
                    load_prev8(static_cast<int>(x) + blk.dx, static_cast<int>(y) + blk.dy, prev_mv);
                    const uint8_t q = static_cast<uint8_t>(blk.cv & 15);
                    const auto cd = bink1_build_inter_dct(src, prev_mv, q);

                    plans[row].mdct.push_back(cd.plan.dc);
                    plans[row].inline_dct.push_back(cd.plan);
                    plans[row].mx.push_back(static_cast<int16_t>(blk.dx));
                    plans[row].my.push_back(static_cast<int16_t>(blk.dy));
                    if (recon_out != nullptr) {
                        uint8_t rec8[64];
                        bink1_idct_8x8_inter(cd.coeff.data(), q, rec8);
                        for (int i = 0; i < 64; ++i) {
                            rec8[i] = static_cast<uint8_t>(rec8[i] + prev_mv[i]);
                        }
                        store_block(x, y, rec8);
                    }

                    x += 8;
                    break;
                }
                case 8: {
                    plans[row].type.push_back(8);
                    uint8_t src[64];
                    load_src8(x, y, src);
                    uint8_t masks[8];
                    uint8_t colors[2];
                    bink1_pattern_emit(src, static_cast<uint16_t>(blk.cv), masks, colors);

                    for (int k = 0; k < 8; ++k) {
                        plans[row].bits2.push_back(masks[k]);
                    }
                    plans[row].color.push_back(enc_color(colors[0]));
                    plans[row].color.push_back(enc_color(colors[1]));
                    if (recon_out != nullptr) {
                        uint8_t rec8[64];
                        const uint8_t dcols[2] = {dec_color(colors[0]), dec_color(colors[1])};
                        pattern_recon(masks, dcols, rec8);
                        store_block(x, y, rec8);
                    }

                    x += 8;
                    break;
                }
                case 9: {
                    plans[row].type.push_back(9);
                    uint8_t src[64];
                    load_src8(x, y, src);
                    uint8_t rec[64];
                    for (int k = 0; k < 64; ++k) {
                        plans[row].color.push_back(enc_color(src[k]));
                        rec[k] = dec_color(src[k]);
                    }

                    if (recon_out != nullptr) {
                        store_block(x, y, rec);
                    }

                    x += 8;
                    break;
                }
                default:
                    plans[row].type.push_back(0);
                    x += 8;
                    break;
            }
        }
    }

    std::vector<int16_t> all_types;
    std::vector<int16_t> all_subtypes;
    std::vector<int16_t> all_colors;
    std::vector<int16_t> all_bits2;
    std::vector<int16_t> all_dct;
    std::vector<int16_t> all_mx;
    std::vector<int16_t> all_my;
    std::vector<int16_t> all_mdct;
    std::vector<int16_t> all_pat;

    for (uint32_t row = 0; row < rows; ++row) {
        all_types.insert(all_types.end(), plans[row].type.begin(), plans[row].type.end());
        all_subtypes.insert(all_subtypes.end(), plans[row].type16.begin(), plans[row].type16.end());
        all_colors.insert(all_colors.end(), plans[row].color.begin(), plans[row].color.end());
        all_bits2.insert(all_bits2.end(), plans[row].bits2.begin(), plans[row].bits2.end());
        all_dct.insert(all_dct.end(), plans[row].dct.begin(), plans[row].dct.end());
        all_mx.insert(all_mx.end(), plans[row].mx.begin(), plans[row].mx.end());
        all_my.insert(all_my.end(), plans[row].my.begin(), plans[row].my.end());
        all_mdct.insert(all_mdct.end(), plans[row].mdct.begin(), plans[row].mdct.end());
        all_pat.insert(all_pat.end(), plans[row].pat.begin(), plans[row].pat.end());
    }

    std::array<std::array<uint32_t, 16>, 23> hist{};
    {
        std::vector<uint32_t> type_row_counts;
        std::vector<uint32_t> subtype_row_counts;
        type_row_counts.reserve(rows);
        subtype_row_counts.reserve(rows);

        for (uint32_t r = 0; r < rows; ++r) {
            type_row_counts.push_back(static_cast<uint32_t>(plans[r].type.size()));
            subtype_row_counts.push_back(static_cast<uint32_t>(plans[r].type16.size()));
        }

        add_bink1_rle_rows_histogram(all_types, type_row_counts, hist[0]);
        add_bink1_rle_rows_histogram(all_subtypes, subtype_row_counts, hist[1]);
    }
    {
        uint8_t state = 0;
        for (int16_t v : all_colors) {
            const uint8_t raw = static_cast<uint8_t>(v);
            const uint8_t hi = static_cast<uint8_t>(raw >> 4);

            hist[2u + state][hi]++;
            state = hi;
            hist[18][raw & 0x0Fu]++;
        }
    }
    for (int16_t v : all_bits2) {
        const uint8_t raw = static_cast<uint8_t>(v);
        hist[19][raw & 0x0Fu]++;
        hist[19][raw >> 4]++;
    }
    for (int16_t v : all_mx) {
        hist[20][static_cast<uint32_t>(std::abs(static_cast<int>(v))) & 15u]++;
    }
    for (int16_t v : all_my) {
        hist[21][static_cast<uint32_t>(std::abs(static_cast<int>(v))) & 15u]++;
    }
    for (int16_t v : all_pat) {
        hist[22][static_cast<uint8_t>(v) & 15u]++;
    }

    std::array<Huff4Encoder, 23> tables;

    for (int i = 0; i < 23; ++i) {
        tables[static_cast<size_t>(i)] = build_huff4_encoder(hist[static_cast<size_t>(i)]);
    }

    std::array<Huff4Encoder, 16> color_hi;

    for (int i = 0; i < 16; ++i) {
        color_hi[static_cast<size_t>(i)] = tables[static_cast<size_t>(2 + i)];
    }

    BitWriter bw_out;

    if (modern_format) {
        bw_out.write_bit(false);  // BIKk ordinary plane marker
    }
    for (int i = 0; i < 23; ++i) {
        write_huff4_table(bw_out, tables[static_cast<size_t>(i)]);
    }

    const uint32_t max_type = ((bw + 527u) & ~15u);
    const uint32_t max_type16 = (((w >> 4) + 527u) & ~15u);
    const uint32_t max_color = ((bw << 6) + 527u) & ~15u;
    const uint32_t lb_type = bit_width_u32(bw + 511u);
    const uint32_t lb_type16 = bit_width_u32((w >> 4) + 511u);
    const uint32_t lb_color = bit_width_u32((bw << 6) + 511u);
    const uint32_t lb_bits2 = bit_width_u32(8u * bw + 511u);
    const uint32_t lb_motion = bit_width_u32(bw + 511u);
    const uint32_t lb_dct = bit_width_u32(bw + 511u);
    const uint32_t lb_pat = bit_width_u32(48u * bw + 511u);
    auto count_limit = [](uint32_t bits) -> uint32_t {
        return bits >= 32u ? 0xFFFFFFFFu : ((1u << bits) - 1u);
    };
    std::vector<uint32_t> rc_type(rows);
    std::vector<uint32_t> rc_type16(rows);
    std::vector<uint32_t> rc_color(rows);
    std::vector<uint32_t> rc_bits2(rows);
    std::vector<uint32_t> rc_dct(rows);
    std::vector<uint32_t> rc_mx(rows);
    std::vector<uint32_t> rc_my(rows);
    std::vector<uint32_t> rc_mdct(rows);
    std::vector<uint32_t> rc_pat(rows);

    for (uint32_t r = 0; r < rows; ++r) {
        rc_type[r] = static_cast<uint32_t>(plans[r].type.size());
        rc_type16[r] = static_cast<uint32_t>(plans[r].type16.size());
        rc_color[r] = static_cast<uint32_t>(plans[r].color.size());
        rc_bits2[r] = static_cast<uint32_t>(plans[r].bits2.size());
        rc_dct[r] = static_cast<uint32_t>(plans[r].dct.size());
        rc_mx[r] = static_cast<uint32_t>(plans[r].mx.size());
        rc_my[r] = static_cast<uint32_t>(plans[r].my.size());
        rc_mdct[r] = static_cast<uint32_t>(plans[r].mdct.size());
        rc_pat[r] = static_cast<uint32_t>(plans[r].pat.size());
    }

    Bink1BundleWriter b_type(bw_out);
    Bink1BundleWriter b_type16(bw_out);
    Bink1BundleWriter b_color(bw_out);
    Bink1BundleWriter b_bits2(bw_out);
    Bink1BundleWriter b_mx(bw_out);
    Bink1BundleWriter b_my(bw_out);
    Bink1BundleWriter b_dct(bw_out);
    Bink1BundleWriter b_mdct(bw_out);
    Bink1BundleWriter b_pat(bw_out);

    b_type.plan(
        std::move(all_types),
        std::move(rc_type),
        max_type,
        lb_type,
        count_limit(lb_type),
        modern_format,
        Bink1BundleWriter::Mode::RleHuff4,
        &tables[0]);
    b_type16.plan(
        std::move(all_subtypes),
        std::move(rc_type16),
        max_type16,
        lb_type16,
        count_limit(lb_type16),
        modern_format,
        Bink1BundleWriter::Mode::RleHuff4,
        &tables[1]);
    b_color.plan(
        std::move(all_colors),
        std::move(rc_color),
        max_color,
        lb_color,
        count_limit(lb_color),
        false,
        Bink1BundleWriter::Mode::Color8,
        nullptr,
        &tables[18],
        &color_hi);
    b_bits2.plan(
        std::move(all_bits2),
        std::move(rc_bits2),
        (8u * bw + 527u) & ~15u,
        lb_bits2,
        count_limit(lb_bits2),
        false,
        Bink1BundleWriter::Mode::PairHuff4,
        &tables[19]);
    b_mx.plan(
        std::move(all_mx),
        std::move(rc_mx),
        max_type,
        lb_motion,
        count_limit(lb_motion),
        false,
        Bink1BundleWriter::Mode::SignedHuff4,
        &tables[20]);
    b_my.plan(
        std::move(all_my),
        std::move(rc_my),
        max_type,
        lb_motion,
        count_limit(lb_motion),
        false,
        Bink1BundleWriter::Mode::SignedHuff4,
        &tables[21]);
    b_dct.plan(
        std::move(all_dct),
        std::move(rc_dct),
        ((2u * bw + 1039u) & ~15u) >> 1,
        lb_dct,
        count_limit(lb_dct),
        false,
        Bink1BundleWriter::Mode::Delta16Unsigned);
    b_mdct.plan(
        std::move(all_mdct),
        std::move(rc_mdct),
        ((2u * bw + 1039u) & ~15u) >> 1,
        lb_dct,
        count_limit(lb_dct),
        false,
        Bink1BundleWriter::Mode::Delta16Signed);
    b_pat.plan(
        std::move(all_pat),
        std::move(rc_pat),
        ((48u * bw) + 527u) & ~15u,
        lb_pat,
        count_limit(lb_pat),
        false,
        Bink1BundleWriter::Mode::Huff4,
        &tables[22]);

    for (uint32_t row = 0; row < rows; ++row) {
        b_type.begin_row();
        b_type16.begin_row();
        b_color.begin_row();
        b_bits2.begin_row();
        b_mx.begin_row();
        b_my.begin_row();
        b_dct.begin_row();
        b_mdct.begin_row();
        b_pat.begin_row();

        b_type.consume(static_cast<uint32_t>(plans[row].type.size()));
        b_type16.consume(static_cast<uint32_t>(plans[row].type16.size()));
        b_color.consume(static_cast<uint32_t>(plans[row].color.size()));
        b_bits2.consume(static_cast<uint32_t>(plans[row].bits2.size()));
        b_mx.consume(static_cast<uint32_t>(plans[row].mx.size()));
        b_my.consume(static_cast<uint32_t>(plans[row].my.size()));
        b_dct.consume(static_cast<uint32_t>(plans[row].dct.size()));
        b_mdct.consume(static_cast<uint32_t>(plans[row].mdct.size()));
        b_pat.consume(static_cast<uint32_t>(plans[row].pat.size()));

        for (const DctPlan& dp : plans[row].inline_dct) {
            write_bink1_dct(bw_out, dp);
            bw_out.write_bits(dp.q, 4u);
        }
    }

    Bink1BundleWriter* bundles[9] =
        {&b_type, &b_type16, &b_color, &b_bits2, &b_mx, &b_my, &b_dct, &b_mdct, &b_pat};
    if (stats_out != nullptr) {
        for (int i = 0; i < 9; ++i) {
            stats_out->count[static_cast<size_t>(i)] = bundles[i]->stat_count();
            stats_out->bits[static_cast<size_t>(i)] = bundles[i]->stat_bits();
        }
    }

    return bw_out.finish(false);
}

}  // namespace bink2::bink1_encoder_detail

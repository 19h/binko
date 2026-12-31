#include "video/bink2/encoder/rate.hpp"

#include "bink2/video/input_normalize.hpp"
#include "core/parallel_grid.hpp"
#include "core/runtime_math.hpp"
#include "video/bink2/decoder_simd.hpp"
#include "video/bink2/encoder_simd.hpp"
#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <numbers>
#include <utility>
#include <vector>

namespace bink2::encoder_detail {

using namespace detail;

uint32_t b2_effective_slices(uint32_t requested, uint32_t height) {
    const uint32_t ah = (height + 31u) & ~31u;

    if (ah < 128u) {
        return 1u;
    }
    uint32_t n = requested == 1u ? 4u : requested;

    if (n >= 8u && ah < 512u) {
        n = 4u;
    }
    if (n == 4u && ah < 256u) {
        n = 3u;
    }
    if (n == 3u && ah < 192u) {
        n = 2u;
    }

    return n;
}

uint32_t b2_slice_flags(uint32_t actual) {
    if (actual == 3u) {
        return 1u;
    }
    if (actual == 4u) {
        return 2u;
    }
    if (actual == 8u) {
        return 3u;
    }

    return 0u;
}

double RateSearch::thr() const {
    return idx == 0 ? thr0 : thr1;
}

double RateSearch::hist_rate_at(int i) const {
    return i >= 0 && i < static_cast<int>(hist.size()) ? hist[static_cast<size_t>(i)].rate : 0.0;
}

double RateSearch::hist_lam_at(int i) const {
    return i >= 0 && i < static_cast<int>(hist.size()) ? hist[static_cast<size_t>(i)].lam : 0.0;
}

// log2 as RAD has it, log(x) / ln 2; std::log2 rounds differently.
double RateSearch::lg(double x) {
    return runtime::log(x) / std::numbers::ln2;
}

void RateSearch::init(uint32_t min_inter_bytes, uint32_t min_key_bytes) {
    thr0 = lg(static_cast<double>(min_inter_bytes));
    thr1 = lg(static_cast<double>(min_key_bytes));
}

void RateSearch::begin(bool keyframe, uint32_t target_bytes) {
    idx = keyframe ? 1 : 0;
    target_log = lg(static_cast<double>(target_bytes));
    count = 0;
    mode = 0;

    next_lambda();
}

double RateSearch::lambda() const {
    return runtime::pow(2.0, exp);
}

int RateSearch::next_lambda() {
    for (;;) {
        if (count != 0) {
            if (mode == 10) {
                return 0;
            }
            if (exp == -12.0 && hist[static_cast<size_t>(count - 1)].rate > target_log) {
                break;
            }
            if (exp == 15.0 && target_log > hist[static_cast<size_t>(count - 1)].rate) {
                break;
            }
        }
        const int md = mode;

        if (md == 0) {
            if (target_log < thr()) {
                exp = -12.0;
                mode = 10;
            } else {
                exp = lastlam;
                mode = 1;
            }

            return 1;
        } else if (md == 1) {
            const double r0 = hist[0].rate;
            double guess = lastlam + 2.0;

            if (r0 > target_log || r0 > thr() + 1.0) {
                guess = (target_log - r0) / slope + lastlam;
            }
            exp = std::min(15.0, std::max(guess, -12.0));
            mode = 2;

            return 1;
        } else if (md == 2) {
            const double t = target_log;
            const double l0 = hist[0].lam;
            const double r0 = hist[0].rate;
            const double l1 = hist[1].lam;
            const double r1 = hist[1].rate;

            if (t <= r0 || t <= r1) {
                if (r0 <= t || r1 <= t) {
                    if (l1 <= l0) {
                        A = l1;
                        E = r1 - t;
                        B = l0;
                        F = r0 - t;
                    } else {
                        A = l0;
                        E = r0 - t;
                        B = l1;
                        F = r1 - t;
                    }
                } else {
                    A = -12.0;
                    E = thr() - t;
                    if (l1 <= l0) {
                        B = l1;
                        F = r1 - t;
                    } else {
                        B = l0;
                        F = r0 - t;
                    }
                }

                mode = 4;
            } else {
                mode = 3;
                continue;
            }
        } else if (md == 3) {
            const double t = target_log;
            const double lastr = hist_rate_at(count - 1);

            if (lastr <= t) {
                if (count == 2) {
                    exp = std::min(15.0, std::max(lastlam + 2.0, -12.0));
                } else {
                    exp = 15.0;
                }
                return 1;
            }

            mode = 4;
            A = hist_lam_at(count - 2);
            E = hist_rate_at(count - 2) - t;
            B = hist_lam_at(count - 1);
            F = hist_rate_at(count - 1) - t;
        } else if (md == 4) {
            mode = 5;
            C = B - (B - A) * F / (F - E);
            exp = C;

            return 1;
        } else if (md == 5 || md == 7) {
            mode = 8;
            G = hist_rate_at(count - 1) - target_log;
            continue;
        } else if (md == 6) {
            C = (B + A) * 0.5;
            exp = C;
            mode = 7;

            return 1;
        } else if (md == 8) {
            // Inverse quadratic interpolation through A, B and C, where E, F and G are
            // the distances to the target; or a secant if that leaves the bracket.
            bool inside = false;

            if (E != G && F != G) {
                D = A * F * G / ((E - F) * (E - G)) + B * E * G / ((F - G) * (F - E))
                    + E * C * F / ((G - F) * (G - E));
                inside = !(D <= A || B <= D);
            }

            if (!inside) {
                if (G * E >= 0.0) {
                    D = B - (B - C) * F / (F - G);
                } else {
                    D = C - (C - A) * G / (G - E);
                }
            }

            exp = D;
            mode = 9;

            return 1;
        } else if (md == 9) {
            // Makes C and D the lower and the upper of both, with the distances G and H.
            H = hist_rate_at(count - 1) - target_log;

            if (!(C <= D)) {
                std::swap(C, D);
                std::swap(G, H);
            }

            if (G * H > 0.0) {
                if (G * E >= 0.0) {
                    A = D;
                    E = H;
                } else {
                    B = C;
                    F = G;
                }
            } else {
                A = C;
                E = G;
                B = D;
                F = H;
            }

            mode = 6;
            continue;
        } else if (md == 10) {
            return 0;
        }
    }

    mode = 10;
    return 0;
}

bool RateSearch::add(double lam, uint32_t bytes) {
    const int trial = count;
    lastlam = lg(lam);
    if (trial < static_cast<int>(hist.size())) {
        hist[static_cast<size_t>(trial)] = {lastlam, lg(static_cast<double>(bytes))};
    }
    ++count;

    // The slope between the trials next to this one, or between it and one of them.
    const double least_rate = thr() + 1.0;

    if (trial > 0) {
        int below = trial;
        int above = trial;

        for (int i = 0; i < trial; ++i) {
            const Hist& h = hist[i];
            if (h.lam < lastlam && h.rate >= least_rate
                && (below == trial || h.lam > hist[below].lam)) {
                below = i;
            }
            if (h.lam > lastlam && (above == trial || h.lam < hist[above].lam)) {
                above = i;
            }
        }

        if (below != above && hist[below].rate > least_rate) {
            slope = (hist[above].rate - hist[below].rate) / (hist[above].lam - hist[below].lam);
        }
    }

    return next_lambda() != 0;
}

// Which rows of superblocks are the first of a slice.
std::vector<bool> slice_top_rows(const Slices& slices, uint32_t sb_rows) {
    std::vector<bool> is_top(sb_rows, false);
    is_top[0] = true;

    for (uint32_t sl = 0; sl + 1 < slices.slice_count; ++sl) {
        if (const uint32_t row = slices.slices[sl] >> 5; row < sb_rows) {
            is_top[row] = true;
        }
    }

    return is_top;
}

std::array<int16_t, 6> compute_hdr_metadata(uint32_t nits) {
    const RadHdrMetadata md = rad_hdr_metadata(nits);
    return {md.values[0], md.values[1], md.values[2], md.values[3], md.values[4], md.values[5]};
}

void copy_plane_owned(
    const Plane& src,
    uint32_t width,
    uint32_t rows,
    uint32_t height,
    PaddedPlane& dst) {
    dst.width = width;
    dst.height = height;
    dst.pixels.clear();
    dst.pixels.reserve(static_cast<size_t>(width) * height);

    if (src.buffer) {
        const uint32_t n = src.width != 0 ? std::min(width, src.width) : width;

        for (uint32_t y = 0; y < std::min(rows, src.height); ++y) {
            dst.pixels.insert(dst.pixels.end(), src.row(y), src.row(y) + n);
            dst.pixels.resize(static_cast<size_t>(width) * (y + 1u), 0);
        }
    }

    dst.pixels.resize(static_cast<size_t>(width) * height, 0);
}

}  // namespace bink2::encoder_detail

namespace bink2 {

using namespace encoder_detail;

Expected<Bink2SourceFrame> Bink2SourceFrame::prepare(
    const VideoFrameView& frame,
    uint32_t width,
    uint32_t height,
    const Bink2EncoderOptions& options) {
    if (width == 0 || height == 0) {
        return std::unexpected(Error{ErrorCode::InvalidState, "Encoder was not initialized."});
    }
    const uint32_t luma_w = (width + 31u) & ~31u;
    const uint32_t luma_h = (height + 31u) & ~31u;
    const uint32_t chroma_w = (width + 1u) >> 1;
    const uint32_t chroma_h = (height + 1u) >> 1;

    if (auto v = validate_plane(frame.y, width, height, "Y"); !v) {
        return std::unexpected(v.error());
    }
    if (auto v = validate_plane(frame.cr, chroma_w, chroma_h, "Cr"); !v) {
        return std::unexpected(v.error());
    }
    if (auto v = validate_plane(frame.cb, chroma_w, chroma_h, "Cb"); !v) {
        return std::unexpected(v.error());
    }

    Bink2SourceFrame out;
    auto& [y, cr, cb, alpha, hdr] = out.planes;
    y = pad_plane(frame.y, luma_w, luma_h);
    cr = pad_plane(frame.cr, luma_w >> 1, luma_h >> 1);
    cb = pad_plane(frame.cb, luma_w >> 1, luma_h >> 1);

    if (options.encode_alpha) {
        if (auto v = validate_plane(frame.alpha, width, height, "A"); !v) {
            return std::unexpected(v.error());
        }
        alpha = pad_plane(frame.alpha, luma_w, luma_h);
        out.constant_alpha = plane_is_constant(alpha);
        out.alpha_active = !out.constant_alpha;

        if (out.constant_alpha) {
            out.alpha_value = alpha.pixels[0];
        }
    }

    out.hdr_active = options.encode_hdr;
    if (out.hdr_active) {
        if (frame.hdr.data != nullptr) {
            if (auto v = validate_plane(frame.hdr, width, height, "H"); !v) {
                return std::unexpected(v.error());
            }
            hdr = pad_plane(frame.hdr, luma_w, luma_h);
        } else {
            hdr.width = luma_w;
            hdr.height = luma_h;
            hdr.pixels.assign(static_cast<size_t>(luma_w) * luma_h, 0);
        }
    }

    if (out.alpha_active && options.alpha_weight_mode) {
        out.weights = make_alpha_weights(alpha);
        fill_transparent(y, alpha, 0);
        if (out.hdr_active) {
            fill_transparent(hdr, alpha, 0);
        }
        fill_transparent(cr, alpha, 128);
        fill_transparent(cb, alpha, 128);
    }

    const bool all_transparent =
        out.constant_alpha && options.alpha_weight_mode && out.alpha_value == 0;

    out.superblocks.resize(static_cast<size_t>(luma_w >> 5) * (luma_h >> 5));
    out.transforms =
        std::make_unique_for_overwrite<BlockDct[]>(out.superblocks.size() * out.quadrants());

    const std::vector<bool> any_order(luma_h >> 5, true);

    for_each_cell(
        any_order,
        luma_w >> 5,
        threads_for(options.threads, out.superblocks.size()),
        [&](uint32_t sby, uint32_t sbx) {
            out.prepare_superblock(sbx, sby, width, height, all_transparent);
        });

    return out;
}

void Bink2SourceFrame::prepare_superblock(
    uint32_t sbx,
    uint32_t sby,
    uint32_t width,
    uint32_t height,
    bool all_transparent) {
    const size_t index = static_cast<size_t>(sby) * (planes[0].width >> 5) + sbx;
    Superblock& sb = superblocks[index];
    BlockDct* transform = transforms.get() + index * quadrants();

    for (int p = 0; p < 5; ++p) {
        if ((p == 3 && !alpha_active) || (p == 4 && !hdr_active)) {
            continue;
        }
        const bool chroma = p == 1 || p == 2;
        const uint32_t size = chroma ? 16u : 32u;
        const int stride = static_cast<int>(planes[p].width);
        const uint8_t* base = planes[p].row(sby * size) + sbx * size;
        sb.dct[p] = {chroma ? 1 : 4, transform};

        for (int q = 0; q < sb.dct[p].quads; ++q) {
            const uint8_t* quad = base + (q & 1) * 16 + (q >> 1) * 16 * stride;
            forward_dct_quadrant(quad, stride, *transform++);

            for (int b = 0; b < 4; ++b) {
                const uint8_t* block = quad + (b & 1) * 8 + (b >> 1) * 8 * stride;
                sb.premetric[p][q][b] = simd::texture_8x8({block, stride});
            }
        }
    }

    sb.activity = compute_activity(sb.dct, alpha_active, hdr_active);

    // Quadrants outside the picture or without any visible pixel.
    sb.edge_byte = all_transparent ? 15 : 0;
    if (sbx * 32u + 16u >= width) {
        sb.edge_byte = all_transparent ? 15 : 10;
    }
    if (sby * 32u + 16u >= height) {
        sb.edge_byte |= 0x0C;
    }
    if (weights.active()) {
        sb.edge_byte |= transparent_quadrants(planes[3], sbx, sby);
    }
}

}  // namespace bink2

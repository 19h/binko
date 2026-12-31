#include "video/bink2/encoder/sb.hpp"

#include "video/bink2/encoder_tables.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace bink2::encoder_detail {

using namespace detail;

// Build a neighbor struct from spatial DC grids. Returns predictor table index.
std::array<uint8_t, 16> build_neighbor(
    const PlaneState& ps,
    int sb_x,
    int sb_y,
    int sb_cols,
    bool has_left,
    bool has_up,
    int nb[9]) {
    std::fill(nb, nb + 9, 0);

    if (!ps.chroma) {
        if (has_left) {
            const auto& L = ps.dc_spatial[(sb_y * sb_cols) + sb_x - 1];
            nb[0] = L[3];
            nb[1] = L[7];
            nb[2] = L[11];
            nb[3] = L[15];
        }

        if (has_up) {
            const auto& U = ps.dc_spatial[((sb_y - 1) * sb_cols) + sb_x];
            nb[4] = U[12];
            nb[5] = U[13];
            nb[6] = U[14];
            nb[7] = U[15];
            if (has_left) {
                const auto& UL = ps.dc_spatial[((sb_y - 1) * sb_cols) + sb_x - 1];
                nb[8] = UL[15];
            }
        }
    } else {
        if (has_left) {
            const auto& L = ps.dc_spatial[(sb_y * sb_cols) + sb_x - 1];
            nb[0] = L[1];
            nb[1] = L[5];
        }

        if (has_up) {
            const auto& U = ps.dc_spatial[((sb_y - 1) * sb_cols) + sb_x];
            nb[4] = U[4];
            nb[5] = U[5];
            if (has_left) {
                const auto& UL = ps.dc_spatial[((sb_y - 1) * sb_cols) + sb_x - 1];
                nb[8] = UL[5];
            }
        }
    }

    if (!has_left && !has_up) {
        return kB2PredTables[0];
    }
    if (!has_left && has_up) {
        return kB2PredTables[1];
    }
    if (has_left && !has_up) {
        return kB2PredTables[2];
    }
    return kB2PredTables[3];
}

int q_delta_bits(int prev, int target) {
    BitVec bw;
    int diff = target - prev;
    int mag = std::abs(diff);

    if (mag == 0) {
        bw.put_bit(true);
    } else if (mag == 1) {
        bw.put_bit(false);
        bw.put_bit(true);
    } else if (mag == 2) {
        bw.put_bit(false);
        bw.put_bit(false);
        bw.put_bit(true);
    } else if (mag == 3) {
        bw.put(8, 5);
    } else if (mag == 4) {
        bw.put(24, 5);
    } else {
        bw.put(static_cast<uint32_t>((16 * mag - 80) & 0x1FF), 9);
    }

    if (diff != 0) {
        bw.put_bit(diff < 0);
    }

    return static_cast<int>(bw.size());
}

void write_q_delta(BitVec& bw, int prev, int target) {
    int diff = target - prev;
    int mag = std::abs(diff);

    if (mag == 0) {
        bw.put_bit(true);
    } else if (mag == 1) {
        bw.put_bit(false);
        bw.put_bit(true);
    } else if (mag == 2) {
        bw.put_bit(false);
        bw.put_bit(false);
        bw.put_bit(true);
    } else if (mag == 3) {
        bw.put(8, 5);
    } else if (mag == 4) {
        bw.put(24, 5);
    } else {
        bw.put(static_cast<uint32_t>((16 * mag - 80) & 0x1FF), 9);
    }

    if (diff != 0) {
        bw.put_bit(diff < 0);
    }
}

// ---- Deblock pass ----

std::vector<uint8_t> deblock_mask_lr(const DeblockCtx& c, int nseams) {
    std::vector<uint8_t> bits(static_cast<size_t>(nseams), 0);
    const int S = c.stride;
    const int W = c.width;

    // How much closer p1 is to p2 than p0 is: the largest sum of 8 pixels of a row.
    auto rowmetric = [&](int row) {
        int most = 0;
        int sum = 0;
        const size_t ro = static_cast<size_t>(row) * S;
        const uint8_t* p0 = c.p0 + ro;
        const uint8_t* p1 = c.p1 + ro;
        const uint8_t* p2 = c.p2 + ro;
        const uint8_t* al = c.alpha ? c.alpha + ro : nullptr;

        for (int x = 0; x < W; ++x) {
            const int closer = std::abs(p0[x] - p2[x]) - std::abs(p1[x] - p2[x]);
            sum += al ? closer * (al[x] + (al[x] >> 7)) / 256 : closer;
            if ((x & 7) == 7) {
                most = std::max(most, sum);
                sum = 0;
            }
        }

        return most;
    };

    for (int i = 0; i < nseams; ++i) {
        const int r0 = (8 * i) | 6;
        const int most =
            std::max({rowmetric(r0), rowmetric(r0 + 1), rowmetric(r0 + 2), rowmetric(r0 + 3)});

        bits[i] = (static_cast<unsigned>(most - 16) > 0x30u) ? 1 : 0;
    }

    return bits;
}

std::vector<uint8_t> deblock_mask_ud(const DeblockCtx& c, int nseams) {
    std::vector<uint8_t> bits(static_cast<size_t>(nseams), 0);
    const int S = c.stride;
    const int H = c.height16;

    for (int i = 0; i < nseams; ++i) {
        const int x0 = (8 * i) | 6;

        // The largest sum of 8 pixels of a column. Here it counts too if p1 is further away.
        int most = 0;
        std::array<int, 4> sums{};

        for (int row = 0; row < H; ++row) {
            const size_t ro = static_cast<size_t>(row) * S;
            const uint8_t* p0 = c.p0 + ro + x0;
            const uint8_t* p1 = c.p1 + ro + x0;
            const uint8_t* p2 = c.p2 + ro + x0;
            const uint8_t* al = c.alpha ? c.alpha + ro + x0 : nullptr;
            for (size_t x = 0; x < sums.size(); ++x) {
                const int change = std::abs(std::abs(p0[x] - p2[x]) - std::abs(p1[x] - p2[x]));
                sums[x] += al ? change * (al[x] + (al[x] >> 7)) / 256 : change;
            }
            if ((row & 7) == 7) {
                most = std::max(most, *std::max_element(sums.begin(), sums.end()));
                sums.fill(0);
            }
        }

        bits[i] = (static_cast<unsigned>(most - 16) > 0x30u) ? 1 : 0;
    }

    return bits;
}

// The form of a deblocking mask that uses runs.
BitVec deblock_mask_runs(const std::vector<uint8_t>& bits) {
    BitVec comp;
    comp.put_bit(1);
    int rem = static_cast<int>(bits.size());
    int pos = 0;
    int prev = 0;

    while (rem > 0) {
        int nb = (rem < 4) ? 2 : ((rem < 16) ? 4 : 5);
        int win = nb + ((prev != 3) ? 1 : 0) + 1;
        int wlen = std::min(rem, win);
        uint32_t val = 0;

        for (int i = 0; i < wlen; ++i) {
            if (bits[pos + i]) {
                val |= (1u << i);
            }
        }

        const uint32_t all = (wlen == 32) ? 0xFFFFFFFFu : ((1u << wlen) - 1u);
        if (val == 0u || val == all) {
            comp.put_bit(1);
            if (prev != 3) {
                comp.put_bit(val & 1u);
            }
            pos += wlen;
            rem -= wlen;
            if (rem == 0) {
                break;
            }

            int maxextra = (1 << nb) - 1;
            int limit = std::min(rem, maxextra);
            int cnt = 0;

            while (cnt < limit && bits[pos + cnt] == (val & 1u)) {
                ++cnt;
            }

            comp.put(static_cast<uint32_t>(cnt), nb);
            pos += cnt;
            rem -= cnt;

            prev = (cnt == limit) ? 1 : 3;
        } else {
            comp.put_bit(0);
            if (prev != 3) {
                comp.put_bit(val & 1u);
            }

            int k = std::min(rem - 1, 4);
            uint32_t b = (val >> 1) & ((1u << k) - 1u);

            comp.put(b, k);
            int used = 1 + k;
            pos += used;
            rem -= used;
            prev = 2;
        }
    }

    return comp;
}

// Puts the deblocking masks in front of the first slice, of which bits_of_first count.
// The slices fill whole words. A direction without a mask has none.
//
// RAD first moves the slices back to make room, and then tries to write a mask
// with runs. If that takes more bits than the plain mask, it writes that one over it. But
// an irregular mask can need 6 bits for 5 flags that way, so for pictures with about 12000
// pixels in one direction and little in the other the attempt goes past the room and
// leaves its last words in the first bytes of the slices. Such a frame is broken for good.
std::vector<BitVec> add_deblock_masks(
    std::vector<BitVec> slices,
    size_t bits_of_first,
    const std::vector<uint8_t>* rows,
    const std::vector<uint8_t>* columns) {
    size_t room = 32u * 8u;

    for (const auto* mask : {rows, columns}) {
        if (mask != nullptr) {
            room += (mask->size() + 1u + 7u) / 8u * 8u;
        }
    }

    const auto overwrite = [&](size_t at, uint8_t bit) {
        for (BitVec& slice : slices) {
            if (at < slice.bits.size()) {
                slice.bits[at] = bit;
                return;
            }
            at -= slice.bits.size();
        }
    };

    BitVec first;

    for (const auto* mask : {rows, columns}) {
        if (mask == nullptr) {
            continue;
        }
        const BitVec runs = deblock_mask_runs(*mask);
        const size_t written = (first.bits.size() + runs.bits.size()) / 32u * 32u;
        for (size_t at = room; at < written; ++at) {
            overwrite(at - room, runs.bits[at - first.bits.size()]);
        }

        if (runs.bits.size() < mask->size()) {
            first.append(runs);
        } else {
            first.put_bit(false);
            first.append(*mask);
        }
    }

    std::vector<uint8_t>& old = slices[0].bits;
    first.bits.insert(
        first.bits.end(),
        old.begin(),
        old.begin() + static_cast<ptrdiff_t>(std::min(bits_of_first, old.size())));
    first.align32();
    slices[0] = std::move(first);

    return slices;
}

// Luma of a decoded candidate, tightly packed.
[[nodiscard]] std::vector<uint8_t> packed_luma(const FramePlaneSet& planes) {
    const Plane& y = planes.y;
    std::vector<uint8_t> out;

    out.reserve(static_cast<size_t>(y.width) * y.height);

    for (uint32_t row = 0; row < y.height; ++row) {
        out.insert(out.end(), y.row(row), y.row(row) + y.width);
    }

    return out;
}

namespace {

void put_dword(uint8_t* at, uint32_t value) {
    for (int i = 0; i < 4; ++i) {
        at[i] = static_cast<uint8_t>(value >> (8 * i));
    }
}

}  // namespace

// A packet starts with the flags and where each slice but the first begins. It has room
// for two slices at least.
[[nodiscard]] std::vector<uint8_t> assemble_packet(
    uint32_t flags,
    uint32_t unused_offset,
    const std::vector<BitVec>& slices) {
    std::vector<uint8_t> packet(std::max<size_t>(slices.size(), 2) * 4u);

    put_dword(packet.data(), flags);
    put_dword(packet.data() + 4, unused_offset);

    for (size_t s = 0; s < slices.size(); ++s) {
        if (s > 0) {
            put_dword(packet.data() + 4 * s, static_cast<uint32_t>(packet.size()));
        }
        const std::vector<uint8_t>& bits = slices[s].bits;

        for (size_t i = 0; i < bits.size(); i += 8) {
            const size_t count = std::min<size_t>(bits.size() - i, 8);
            unsigned byte = 0;

            for (size_t k = 0; k < count; ++k) {
                byte |= static_cast<unsigned>(bits[i + k]) << k;
            }
            packet.push_back(static_cast<uint8_t>(byte));
        }
    }

    return packet;
}

}  // namespace bink2::encoder_detail

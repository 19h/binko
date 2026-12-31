#include "formats/common/media_format.hpp"

#include "formats/common/riff.hpp"

#include <algorithm>
#include <bit>
#include <cstddef>
#include <iterator>
#include <utility>

namespace bink2 {
namespace {

using riff::Bytes;
using riff::le16;
using riff::le32;

constexpr bool is_sample_size(uint32_t bits) noexcept {
    return bits == 8 || bits == 16 || bits == 24 || bits == 32;
}

void resolve(WaveFormat& f, uint16_t tag, Bytes extra);

// Formats with a tag of 32 bits and a tail that says what kind of tag that is.
void resolve_extensible(WaveFormat& f, Bytes extra) {
    f.tag = 0;

    if (extra.size() < 22 || le32(extra, 10) != 0x00100000 || le32(extra, 14) != 0xAA000080
        || le32(extra, 18) != 0x719B3800) {
        return;
    }

    const uint32_t sub = le32(extra, 6);

    if (sub == 1 || sub == 3) {
        if (f.block == 0 || f.channels == 0 || f.rate == 0) {
            return;
        }

        f.bits = f.block * 8 / f.channels;
        if (sub == 3 && f.bits != 32) {
            f.bits = 64;
        }

        // RAD hangs with other sizes, so that they stay an unsupported format.
        f.tag = sub == 3 || is_sample_size(f.bits) ? static_cast<uint16_t>(sub) : uint16_t{0xFFFE};
    } else if (sub != 6 && sub != 7 && (sub & 0xFFFF) != 0xFFFE) {
        // GStreamer loses the rate of A-law and mu-law here, so that nothing can play it.
        resolve(f, static_cast<uint16_t>(sub), extra);
    }
}

Speakers speakers_of(uint32_t channels, uint32_t mask) noexcept {
    // Its numbers for the 18 speakers of the mask. If they aren't in the same order, it mixes
    // the channels into the usual places. The ceiling, which starts at bit 11, has none.
    static constexpr uint8_t kPlaces[] =
        {0, 1, 2, 3, 4, 5, 6, 7, 8, 10, 11, 15, 12, 14, 13, 16, 20, 17};
    static constexpr uint32_t kBelowCeiling = (1u << 11) - 1;

    mask &= (1u << std::size(kPlaces)) - 1;
    const auto count = static_cast<uint32_t>(std::popcount(mask));

    if (count == 0 || count > channels) {
        return Speakers::kUsual;  // The mask is ignored.
    }

    if (count < channels) {
        return Speakers::kSilent;
    }

    int last = -1;

    for (size_t i = 0; i < std::size(kPlaces); ++i) {
        if ((mask >> i & 1) != 0 && std::exchange(last, int{kPlaces[i]}) > kPlaces[i]) {
            return (mask & kBelowCeiling) != 0 ? Speakers::kMixed : Speakers::kSilent;
        }
    }

    return Speakers::kUsual;
}

void resolve(WaveFormat& f, uint16_t tag, Bytes extra) {
    f.tag = tag;

    switch (tag) {
        case 1:
            // The size of a block counts more than the bits.
            f.bits = f.block != 0 && f.block <= 4 * f.channels ? f.block * 8 / f.channels
                                                               : (f.bits + 7) & ~7u;
            if (!is_sample_size(f.bits)) {
                f.tag = 0;
            }
            break;
        case 3:
            if (f.channels != 0 && (f.block == 4 * f.channels || f.block == 8 * f.channels)) {
                f.bits = f.block * 8 / f.channels;
            } else {
                f.tag = 0;
            }
            break;
        case 6:
        case 7:
            if (f.bits != 8 || f.byte_rate == 0 || f.block == 0) {
                f.bits = 8;
                f.block = f.channels;
                f.byte_rate = f.channels * f.rate;
            }
            break;
        case 0xFFFE:
            resolve_extensible(f, extra);
            break;
        default: {
            static constexpr uint16_t kCompressed[] = {
                0x02,   0x0A,   0x11,   0x22,   0x31,   0x32,   0x45,   0x50,   0x55,
                0x57,   0x58,   0x61,   0x62,   0x69,   0x70,   0x71,   0x72,   0x73,
                0x74,   0x75,   0x76,   0x77,   0x78,   0x79,   0x81,   0xFF,   0x160,
                0x161,  0x162,  0x163,  0x270,  0x28E,  0x28F,  0x2000, 0x2001, 0x4143,
                0x674F, 0x6750, 0x6751, 0x676F, 0x6770, 0x6771, 0x706D};

            if (std::ranges::find(kCompressed, tag) == std::end(kCompressed)) {
                f.tag = 0;
            }
        }
    }
}

}  // namespace

MediaFormat media_format(const WaveFormat& stated, std::span<const uint8_t> chunk) {
    Bytes extra;

    if (chunk.size() > 18) {
        extra = chunk.subspan(18, std::min<size_t>(le16(chunk, 16), chunk.size() - 18));
    }

    MediaFormat f{stated};
    f.is_extensible = stated.tag == 0xFFFE;
    resolve(f, stated.tag, extra);

    if (f.is_extensible && f.tag != 0) {
        f.speakers = speakers_of(f.channels, le32(extra, 2));
    }

    return f;
}

}  // namespace bink2

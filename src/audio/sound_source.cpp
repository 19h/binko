// Results depend on the order of the float operations, and for resampled sound on
// the pieces the file is read in: the phase between two samples is a running
// float sum that starts again with each piece.
#include "bink2/audio/sound_source.hpp"
#include "core/runtime_math.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>

namespace bink2 {
namespace {

constexpr uint32_t kUnit = 0x800000;  // one source sample in the resampler's phase

uint16_t le16(const uint8_t* p) noexcept {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

uint32_t le32(const uint8_t* p) noexcept {
    return le16(p) | (static_cast<uint32_t>(le16(p + 2)) << 16);
}

std::unexpected<Error> bad_sound(const char* message) {
    return std::unexpected(Error{ErrorCode::UnsupportedFeature, message});
}

// One sample on the 16-bit scale.
float decode_sample(const uint8_t* p, uint32_t bits, bool is_float) noexcept {
    if (is_float) {
        if (bits == 64) {
            double v;

            std::memcpy(&v, p, sizeof v);

            return static_cast<float>(v * 32767.0);
        }

        float v;

        std::memcpy(&v, p, sizeof v);

        return v * 32767.0f;
    }

    switch (bits) {
        case 8:
            return static_cast<float>(p[0] - 128) * 256.0f;
        case 16:
            return static_cast<float>(static_cast<int16_t>(le16(p)));
        case 24:
            return static_cast<float>(
                       static_cast<int32_t>((le16(p) | (uint32_t{p[2]} << 16)) << 8) >> 8)
                * 0.00390625f;
        default:
            return static_cast<float>(static_cast<int32_t>(le32(p))) * 0.0000152587890625f;
    }
}

// ITU-T G.711, on the 16-bit scale.
int16_t decode_alaw(uint8_t code) noexcept {
    code ^= 0x55;
    const int exponent = (code >> 4) & 7;
    int v = ((code & 15) << 4) + 8;

    if (exponent != 0) {
        v = (v + 0x100) << (exponent - 1);
    }

    return static_cast<int16_t>((code & 0x80) != 0 ? v : -v);
}

int16_t decode_mulaw(uint8_t code) noexcept {
    code = static_cast<uint8_t>(~code);
    const int v = ((((code & 15) << 3) + 0x84) << ((code >> 4) & 7)) - 0x84;

    return static_cast<int16_t>((code & 0x80) != 0 ? -v : v);
}

int16_t to_int16(float v) noexcept {
    return static_cast<int16_t>(std::nearbyint(std::max(-32768.0f, std::min(32767.0f, v))));
}

// Appends samples to a track as 16-bit values.
class PcmWriter {
public:
    explicit PcmWriter(SoundTrack& track)
        : pcm_(track.pcm)
        , not_numbers_(track.not_numbers) {
    }

    void put(float v) {
        if (std::isnan(v)) {
            not_numbers_.push_back(pcm_.size());
        }
        pcm_.push_back(std::isnan(v) ? INT16_MIN : to_int16(v));
    }

    void reserve(size_t more) {
        pcm_.reserve(pcm_.size() + more);
    }

    [[nodiscard]] size_t size() const noexcept {
        return pcm_.size();
    }

    void shrink(size_t size) {
        pcm_.resize(size);

        while (!not_numbers_.empty() && not_numbers_.back() >= size) {
            not_numbers_.pop_back();
        }
    }

private:
    std::vector<int16_t>& pcm_;
    std::vector<uint64_t>& not_numbers_;
};

// Hands out the samples of the listed ranges in the pieces RAD reads them in. The first of
// the channels starts at the offset in each block.
class PieceReader {
public:
    PieceReader(
        const SoundClip& clip,
        std::vector<SampleRange> ranges,
        uint32_t offset,
        uint32_t channels)
        : clip_(clip)
        , ranges_(std::move(ranges))
        , block_(clip.block_bytes())
        , sample_(clip.bits / 8u)
        , offset_(offset)
        , channels_(channels)
        , left_(clip.total_bytes) {
    }

    [[nodiscard]] bool has_failed() const noexcept {
        return has_failed_;
    }

    // Appends the next piece as interleaved floats and returns its length.
    size_t read(std::vector<float>& out) {
        while (!ranges_.empty()) {
            fill();

            size_t n = static_cast<size_t>((end_ - begin_) / block_);
            if (n == 0) {
                return 0;
            }

            while (range_ < ranges_.size() && position_ >= ranges_[range_].end) {
                ++range_;
            }
            if (range_ >= ranges_.size()) {
                return 0;
            }

            const SampleRange& r = ranges_[range_];
            if (position_ < r.begin) {
                advance(static_cast<size_t>(std::min<uint64_t>(r.begin - position_, n)));
                continue;
            }

            n = static_cast<size_t>(std::min<uint64_t>(r.end - position_, n));
            decode(n, out);
            advance(n);

            return n;
        }

        return 0;
    }

private:
    void fill() {
        if (clip_.pieces) {
            while (end_ - begin_ < block_) {
                has_failed_ = has_failed_ || piece_ == clip_.failing_piece;
                if (piece_ == clip_.pieces->size()) {
                    break;
                }
                end_ += (*clip_.pieces)[piece_++];
            }

            return;
        }

        while (end_ - begin_ < block_ && left_ != 0) {
            uint64_t n = std::min<uint64_t>(clip_.buffer_bytes - (end_ - begin_), left_);
            if (clip_.silence_bytes == 0) {
                n -= n % block_;
            }
            if (end_ < clip_.data.size()) {
                n = std::min<uint64_t>(n, clip_.data.size() - end_);
            } else if (clip_.silence_bytes != 0) {
                n = std::min<uint64_t>(n, clip_.silence_bytes);
            }
            if (n == 0) {
                left_ = 0;
            }

            end_ += n;
            left_ -= n;
        }
    }

    void advance(size_t n) {
        position_ += n;
        begin_ += static_cast<uint64_t>(n) * block_;
    }

    void decode(size_t n, std::vector<float>& out) {
        uint8_t block[64];
        out.reserve(out.size() + n * channels_);

        for (size_t i = 0; i < n; ++i) {
            const uint64_t at = begin_ + static_cast<uint64_t>(i) * block_;
            const uint8_t* p = clip_.data.data() + at;
            if (at + block_ > clip_.data.size()) {
                std::fill_n(block, block_, uint8_t{0});
                if (at < clip_.data.size()) {
                    std::copy(p, clip_.data.data() + clip_.data.size(), block);
                }
                p = block;
            }

            const auto sample = [&](uint32_t c) {
                return decode_sample(p + offset_ + c * sample_, clip_.bits, clip_.is_float);
            };

            if (channels_ == 1 && clip_.channels == 2) {
                out.push_back((sample(1) + sample(0)) * 0.5f);
            } else {
                for (uint32_t c = 0; c < channels_; ++c) {
                    out.push_back(sample(std::min(c, clip_.channels - 1)));
                }
            }
        }
    }

    const SoundClip& clip_;
    std::vector<SampleRange> ranges_;
    uint32_t block_, sample_, offset_, channels_;

    size_t range_{0};
    size_t piece_{0};
    uint64_t position_{0};        // in samples
    uint64_t begin_{0}, end_{0};  // buffered bytes
    uint64_t left_;               // bytes not buffered yet

    bool has_failed_{false};
};

// To be called after every step of a conversion, with the number of samples
// before it. RAD takes a step when it is asked for more than that, but also when it has
// just handed out the last of them.
void note_failure(const PieceReader& source, uint64_t samples_before, SoundTrack& track) {
    if (source.has_failed() && !track.fails_at) {
        track.fails_at = std::max<uint64_t>(samples_before, 1);
    }
}

// Kaiser-windowed low-pass filter in front of the interpolation when the rate is
// at least halved.
std::vector<float> lowpass_taps(uint32_t source_rate, uint32_t rate, uint32_t taps) {
    const auto bessel = [](double x) {
        double sum = 1.0, term = 1.0, k = 1.0;
        do {
            const double f = x / k;
            k += 1.0;
            term = term * (f * f);
            sum = sum + term;
        } while (term > sum * 1.0e-12);

        return sum;
    };
    const double scale = 1.0 / bessel(3.5);
    const double half = static_cast<double>(taps - 1) * 0.5;
    const double cutoff = static_cast<double>(rate) * 0.475 / static_cast<double>(source_rate);
    const double omega = cutoff * 6.283185307179586;
    std::vector<float> out(taps);
    double total = 0.0;

    for (uint32_t i = 0; i < taps; ++i) {
        const double x = static_cast<double>(i) - half;
        const double u = x / half;
        const double sinc =
            x == 0.0 ? cutoff + cutoff : runtime::sin(omega * x) / (x * 3.141592653589793);
        const double v = bessel(std::sqrt(1.0 - u * u) * 7.0 * 0.5) * sinc * scale;
        total = total + v;
        out[i] = static_cast<float>(v);
    }

    for (float& v : out) {
        v = static_cast<float>(static_cast<double>(v) / total);
    }

    return out;
}

class Resampler {
public:
    Resampler(uint32_t source_rate, uint32_t rate, uint32_t channels)
        : channels_(channels)
        , ratio_(
              static_cast<uint32_t>(
                  ((static_cast<uint64_t>(source_rate) << 23) + (rate >> 1)) / rate))
        , step_(ratio_) {
        size_t lead = 2;
        if (ratio_ >= 2 * kUnit) {
            decimate_ = ratio_ >> 23;
            const uint32_t divisor = decimate_ * rate;
            step_ = static_cast<uint32_t>(
                ((static_cast<uint64_t>(source_rate) << 23) + (divisor >> 1)) / divisor);
            taps_ = lowpass_taps(source_rate, rate, 32 * decimate_);
            raw_.assign((taps_.size() / 2 - 1) * channels_, 0.0f);
            phase_ = kUnit - kUnit / (2 * decimate_);
            lead = 3;
        }

        stage_.assign(lead * channels_, 0.0f);
    }

    // The number of samples that so many give.
    [[nodiscard]] uint64_t converted(uint64_t samples) const noexcept {
        return (ratio_ + (samples << 23) - 1) / ratio_;
    }

    // Converts until the source ends.
    void run(PieceReader& source, SoundTrack& track) {
        PcmWriter out(track);

        while (true) {
            while (!ended_ && frames() < ((phase_ + 4 * uint64_t{step_}) >> 23) + 4) {
                pull(source);
            }
            note_failure(source, produced_, track);

            uint64_t samples = 0;
            uint64_t groups = 0;
            if (ended_) {
                const uint64_t total = converted(consumed_);
                if (total <= produced_) {
                    return;
                }

                samples = total - produced_;
                groups = (samples + 3) / 4;

                const size_t need = static_cast<size_t>(((4 * groups * step_ + phase_) >> 23) + 4);
                if (need > frames()) {
                    stage_.resize(need * channels_, 0.0f);
                }
            } else {
                groups = ((static_cast<uint64_t>(frames() - 4) << 23) - phase_ + (kUnit - 1))
                    / step_ / 4;
                samples = 4 * groups;
            }

            const size_t start = out.size();

            interpolate(static_cast<size_t>(groups), out);
            out.shrink(start + static_cast<size_t>(samples) * channels_);
            produced_ += samples;
        }
    }

private:
    [[nodiscard]] size_t frames() const noexcept {
        return stage_.size() / channels_;
    }

    void pull(PieceReader& source) {
        if (taps_.empty()) {
            const size_t n = source.read(stage_);
            consumed_ += n;
            ended_ = n == 0;

            return;
        }

        const size_t n = source.read(raw_);
        consumed_ += n;
        ended_ = n == 0;
        if (ended_) {
            raw_.resize(raw_.size() + (taps_.size() - 1) * channels_, 0.0f);
        }

        lowpass();
    }

    void lowpass() {
        const size_t width = taps_.size() * channels_;
        size_t at = 0;

        for (; raw_.size() - at >= width; at += decimate_ * channels_) {
            std::array<float, 4> sum{};
            for (size_t i = 0; i < width; ++i) {
                sum[i & 3] = sum[i & 3] + raw_[at + i] * taps_[i / channels_];
            }

            const float even = sum[0] + sum[2];
            const float odd = sum[1] + sum[3];
            if (channels_ == 1) {
                stage_.push_back(even + odd);
            } else {
                stage_.push_back(even);
                stage_.push_back(odd);
            }
        }

        raw_.erase(raw_.begin(), raw_.begin() + static_cast<ptrdiff_t>(std::min(at, raw_.size())));
    }

    // Cubic B-spline-like interpolation, four output samples per group.
    void interpolate(size_t groups, PcmWriter& out) {
        constexpr float kSixth = 0.16666667f;
        constexpr float kThird = 0.33333334f;
        constexpr float kPhase = 0.00000011920929f;
        const uint32_t fraction = step_ & (kUnit - 1);
        std::array<float, 4> t{};
        for (uint32_t k = 0; k < 4; ++k) {
            t[k] = static_cast<float>((k * fraction) & (kUnit - 1)) * kPhase
                + static_cast<float>(phase_) * kPhase;
            t[k] -= static_cast<float>(static_cast<int32_t>(t[k]));
        }

        const float advance = static_cast<float>((4 * fraction) & (kUnit - 1)) * kPhase;
        size_t at = 0;
        out.reserve(groups * 4 * channels_);
        for (size_t g = 0; g < groups; ++g) {
            for (float& x : t) {
                const float x2 = x * x;
                const float x3 = x2 * x;
                const float w0 = x * kSixth - x3 * kSixth;
                const float w1 = ((0.0f - x) + x2 * 0.5f) + x3 * 0.5f;
                const float w2 = ((x * 0.5f + 1.0f) - x2) - x3 * 0.5f;
                const float w3 = (kThird * x + x2 * 0.5f) + x3 * kSixth;
                const float* s = stage_.data() + at * channels_;

                for (uint32_t c = 0; c < channels_; ++c, ++s) {
                    const float v = (s[0] * w0 + s[channels_] * w1)
                        + (s[2 * channels_] * w2 + s[3 * channels_] * w3);
                    out.put(v);
                }

                phase_ += step_;
                at += phase_ >> 23;
                phase_ &= kUnit - 1;
                x += advance;
                x -= static_cast<float>(static_cast<int32_t>(x));
            }
        }

        stage_.erase(
            stage_.begin(),
            stage_.begin() + static_cast<ptrdiff_t>(std::min(at * channels_, stage_.size())));
    }

    uint32_t channels_;
    uint32_t ratio_, step_;
    uint32_t phase_{0};
    uint32_t decimate_{1};
    std::vector<float> taps_, raw_, stage_;  // raw_ is only used in front of the filter
    uint64_t consumed_{0}, produced_{0};
    bool ended_{false};
};

struct Biquad {
    double b0, b1, b2, a1, a2;
};

Biquad loudness_filter(double frequency, double gain_db, double q, bool shelf, uint32_t rate) {
    const double k = runtime::tan(frequency * 3.141592653589793 / static_cast<double>(rate));
    const double kk = k * k;
    const double a0 = k / q + 1.0 + kk;
    Biquad f{};

    f.a1 = (kk - 1.0 + (kk - 1.0)) / a0;
    f.a2 = (1.0 - k / q + kk) / a0;
    if (shelf) {
        const double vh = runtime::pow(10.0, gain_db / 20.0);
        const double vb = runtime::pow(vh, 0.4996667741545416) * k / q;

        f.b0 = (vb + vh + kk) / a0;
        f.b1 = (kk - vh + (kk - vh)) / a0;
        f.b2 = ((vh - vb) + kk) / a0;
    } else {
        double b = 1.0;
        if (rate != 48000) {
            const double k48 = runtime::tan(frequency * 3.141592653589793 / 48000.0);
            b = (k48 / q + 1.0 + k48 * k48) / a0;
        }

        f.b0 = b;
        f.b1 = b * -2.0;
        f.b2 = b;
    }

    return f;
}

// K-weighted energy of 400 ms blocks every 100 ms, per channel.
std::vector<double> loudness_blocks(const SoundTrack& track) {
    const Biquad shelf =
        loudness_filter(1681.974450955533, 3.999843853973347, 0.7071752369554196, true, track.rate);
    const Biquad high =
        loudness_filter(38.13547087602444, 0.0, 0.5003270373238773, false, track.rate);

    struct State {
        double x1{}, x2{}, y1{}, y2{}, u1{}, u2{}, v1{}, v2{};
    };

    const uint32_t channels = track.channels;
    const uint32_t hop = track.rate / 10;
    std::vector<State> state(channels);
    std::vector<double> sum(channels);
    std::vector<double> blocks;
    std::vector<double> last(size_t{4} * channels);  // the last four hops
    uint32_t in_hop = 0;
    uint32_t slot = 0;
    uint32_t hops = 0;
    const size_t samples = track.samples();

    for (size_t n = 0; n < samples; ++n) {
        for (uint32_t c = 0; c < channels; ++c) {
            State& s = state[c];
            const double x = static_cast<double>(track.pcm[n * channels + c]) * 0.000030517578125;
            const double y = s.x1 * shelf.b1 + x * shelf.b0 + s.x2 * shelf.b2 - s.y1 * shelf.a1
                - s.y2 * shelf.a2;

            s.x2 = s.x1;
            s.x1 = x;
            s.y2 = s.y1;
            s.y1 = y;

            const double v =
                s.u1 * high.b1 + y * high.b0 + s.u2 * high.b2 - s.v1 * high.a1 - s.v2 * high.a2;
            s.u2 = s.u1;
            s.u1 = y;
            s.v2 = s.v1;
            s.v1 = v;
            sum[c] = v * v + sum[c];
        }
        if (++in_hop != hop) {
            continue;
        }

        for (uint32_t c = 0; c < channels; ++c) {
            last[slot * channels + c] = sum[c];
            sum[c] = 0.0;
        }

        in_hop = 0;
        slot = (slot + 1) & 3;
        if (++hops < 4) {
            continue;
        }

        for (uint32_t c = 0; c < channels; ++c) {
            blocks.push_back(
                last[c] + 0.0 + last[channels + c] + last[2 * channels + c]
                + last[3 * channels + c]);
        }
    }

    return blocks;
}

// Integrated loudness in LUFS (BS.1770 gating); -100 when nothing is measured.
double integrated_loudness(std::span<const SoundTrack> tracks) {
    static constexpr double kWeights6[] = {1.0, 1.0, 1.0, 0.0, 1.41, 1.41};
    static constexpr double kWeights8[] = {1.0, 1.0, 1.0, 0.0, 1.41, 1.41, 1.41, 1.41};
    uint32_t channels = 0;
    size_t count = 0;
    std::vector<std::vector<double>> energy;

    for (const SoundTrack& t : tracks) {
        if (t.channels == 0 || t.rate < 0xD24) {
            return -100.0;
        }
        energy.push_back(loudness_blocks(t));
        count = std::max(count, energy.back().size() / t.channels);
        channels += t.channels;
    }

    const double* weights = channels == 6 ? kWeights6 : channels == 8 ? kWeights8 : nullptr;
    std::vector<double> blocks(count);
    for (size_t b = 0; b < count; ++b) {
        uint32_t w = 0;
        double sum = 0.0;

        for (size_t i = 0; i < tracks.size(); ++i) {
            const uint32_t ch = tracks[i].channels;
            const double samples = static_cast<double>(4 * (tracks[i].rate / 10));

            for (uint32_t c = 0; c < ch; ++c, ++w) {
                if ((b + 1) * ch <= energy[i].size()) {
                    sum = sum
                        + (weights != nullptr ? weights[w] : 1.0) * energy[i][b * ch + c] / samples;
                }
            }
        }

        blocks[b] = sum;
    }

    const auto mean_above = [&](double gate) {
        double sum = 0.0;
        uint32_t n = 0;

        for (const double e : blocks) {
            if (e < gate) {
                continue;
            }
            sum = sum + e;
            ++n;
        }

        return n != 0 ? sum / static_cast<double>(n) : -1.0;
    };
    const double absolute = runtime::pow(10.0, -6.930899999999999);
    const double loud = mean_above(absolute);
    if (loud < 0.0) {
        return -100.0;
    }

    const double gated = mean_above(std::fmax(absolute, runtime::pow(10.0, -1.0) * loud));

    return gated < 0.0 ? -100.0 : runtime::log10(gated) * 10.0 - 0.691;
}

}  // namespace

bool SoundClip::is_supported() const noexcept {
    const bool bits_ok =
        is_float ? bits == 32 || bits == 64 : bits == 8 || bits == 16 || bits == 24 || bits == 32;

    return bits_ok && rate >= 1 && rate <= 1000000 && channels >= 1 && channels <= 8;
}

std::optional<WaveFormat> WaveFormat::parse(std::span<const uint8_t> chunk) {
    if (chunk.size() < 16) {
        return std::nullopt;
    }

    const uint8_t* p = chunk.data();

    return WaveFormat{le16(p), le16(p + 2), le32(p + 4), le32(p + 8), le16(p + 12), le16(p + 14)};
}

std::optional<SoundClip> media_sound(
    const WaveFormat& format,
    std::vector<uint8_t> data,
    uint64_t ticks) {
    SoundClip clip;
    clip.rate = format.rate;
    clip.channels = format.channels;
    clip.bits = format.bits;
    clip.is_float = format.tag == 3;
    clip.data = std::move(data);

    if (format.tag == 6 || format.tag == 7) {
        if (format.channels > 2 || format.bits != 8) {
            return std::nullopt;
        }

        std::vector<uint8_t> pcm;
        pcm.reserve(clip.data.size() * 2);

        for (const uint8_t code : clip.data) {
            const auto v =
                static_cast<uint16_t>(format.tag == 6 ? decode_alaw(code) : decode_mulaw(code));
            pcm.push_back(static_cast<uint8_t>(v));
            pcm.push_back(static_cast<uint8_t>(v >> 8));
        }

        clip.data = std::move(pcm);
        clip.bits = 16;
    } else if (format.tag != 1 && format.tag != 3) {
        return std::nullopt;
    }

    if (!clip.is_supported()) {
        return std::nullopt;
    }

    // RAD keeps only 32 bits.
    const auto bytes =
        static_cast<uint32_t>(ticks * clip.rate * clip.channels * clip.bits / (8 * kMediaTicks));
    clip.total_bytes = bytes - bytes % clip.block_bytes();
    clip.buffer_bytes = 0x10000;
    clip.silence_bytes = 128;

    return clip;
}

Expected<SoundClip> read_raw_sound(
    std::span<const uint8_t> file,
    uint32_t type,
    uint32_t rate,
    uint64_t skip) {
    if (type < 1 || type > 5 || rate == 0) {
        return bad_sound("Unknown raw sound type.");
    }

    SoundClip clip;
    clip.rate = rate & 0xFFFFF;
    clip.channels = ((type - 1) & 1) + 1;
    clip.bits = ((type - 1) & 2) != 0 ? 16 : 8;

    if (!file.empty()) {
        file = file.subspan(static_cast<size_t>(std::min<uint64_t>(skip, file.size() - 1)));
    }

    clip.data.assign(file.begin(), file.end());
    clip.total_bytes = clip.data.size();
    clip.buffer_bytes = 0x8000 - 0x8000 % clip.block_bytes();

    return clip;
}

namespace {

bool is_surround(uint32_t channels) noexcept {
    return channels == 6 || channels == 8;
}

// Where a channel starts in a block. RAD multiplies 32-bit numbers and checks
// only the result, so that some huge channel numbers name a place in the block, too.
uint32_t channel_offset(const SoundClip& clip, uint32_t channel) noexcept {
    return (clip.bits * channel) >> 3;
}

}  // namespace

std::vector<uint32_t> sound_track_channels(const SoundClip& clip, uint32_t first) {
    std::vector<uint32_t> out{first};

    if (!is_surround(clip.channels)) {
        return out;
    }
    if (channel_offset(clip, first) + clip.bits / 8u > clip.block_bytes()) {
        return {};
    }

    const uint32_t count = clip.channels - first;
    if (!is_surround(count)) {
        return out;
    }

    for (uint32_t c = 1; c < count; ++c) {
        out.push_back(first + c);
    }

    return out;
}

Expected<SoundTrack> make_sound_track(const SoundClip& clip, const SoundTrackOptions& options) {
    const uint32_t block = clip.block_bytes();
    const bool surround = options.channels == 0 && is_surround(clip.channels);
    SoundTrack track;
    track.rate = options.rate != 0 ? options.rate : clip.rate;
    track.channels = surround || clip.channels < 2 ? 1 : 2;
    if (options.channels != 0) {
        track.channels = std::min(options.channels, 2u);
    }

    const uint32_t offset = surround ? channel_offset(clip, options.channel) : 0;
    if (!clip.is_supported() || clip.rate >= 511 * uint64_t{track.rate}
        || ((uint64_t{clip.rate} << 23) + (track.rate >> 1)) / track.rate == 0
        || offset + std::min(track.channels, clip.channels) * (clip.bits / 8) > block) {
        return bad_sound("Unsupported audio format in the input file.");
    }

    // Without ranges, there may be more than announced.
    if (options.ranges) {
        for (const SampleRange& r : *options.ranges) {
            track.length += r.end - r.begin;
        }
    } else {
        track.length = clip.samples();
    }

    PieceReader source(
        clip,
        options.ranges.value_or(std::vector<SampleRange>{{0, UINT64_MAX}}),
        offset,
        track.channels);
    if (track.rate != clip.rate) {
        Resampler resampler(clip.rate, track.rate, track.channels);
        track.length = resampler.converted(track.length);
        resampler.run(source, track);

        return track;
    }

    std::vector<float> piece;
    PcmWriter out(track);

    while (true) {
        const size_t n = source.read(piece);
        note_failure(source, track.samples(), track);
        if (n == 0) {
            break;
        }

        for (const float v : piece) {
            out.put(v);
        }
        piece.clear();
    }

    return track;
}

float sound_gain(std::span<const SoundTrack> tracks, SoundNormalize mode, float level) {
    int32_t peak = 0;

    for (const SoundTrack& t : tracks) {
        for (const int16_t v : t.pcm) {
            peak = std::max(peak, std::min<int32_t>(std::abs(int32_t{v}), 32767));
        }
    }
    if (mode == SoundNormalize::kNone || peak == 0) {
        return 1.0f;
    }

    level = std::fabs(level);
    if (mode == SoundNormalize::kPeak) {
        const double target =
            runtime::pow(10.0, static_cast<double>(-(level == 0.0f ? 1.0f : level)) / 20.0)
            * 32767.0;

        return static_cast<float>(target) / static_cast<float>(peak);
    }

    const double loudness = integrated_loudness(tracks);
    float gain = 1.0f;
    if (loudness > -99.0) {
        const double target = static_cast<double>(-(level == 0.0f ? 16.0f : level));
        gain = static_cast<float>(runtime::pow(10.0, (target - loudness) / 20.0));
    }
    if (static_cast<float>(peak) * gain > 32767.0f) {
        gain = static_cast<float>(32767.0 / static_cast<double>(peak));
    }

    return gain;
}

void apply_sound_gain(std::span<int16_t> pcm, float gain) {
    if (gain == 1.0f) {
        return;
    }

    for (int16_t& v : pcm) {
        v = to_int16(static_cast<float>(v) * gain);
    }
}

void SoundTrack::set_start_offset(float milliseconds) {
    if (milliseconds == 0.0f) {
        return;
    }

    const double exact = static_cast<double>(rate) * static_cast<double>(milliseconds) / 1000.0;
    offset =
        static_cast<int64_t>(std::clamp(exact >= 0.0 ? exact + 0.5 : exact - 0.5, -1.0e18, 1.0e18));
}

size_t SoundTrack::read(uint64_t at, std::span<int16_t> out) const {
    const uint64_t end = offset ? length : samples();
    const auto n =
        static_cast<size_t>(std::min<uint64_t>(out.size() / channels, end - std::min(at, end)));
    const int64_t first = static_cast<int64_t>(at) + offset.value_or(0);
    const int64_t from = std::max<int64_t>(first, 0);
    const int64_t to = std::min(first + static_cast<int64_t>(n), static_cast<int64_t>(samples()));

    if (from >= to) {
        std::fill_n(out.begin(), n * channels, int16_t{0});

        return n;
    }

    const auto skip = static_cast<size_t>(from - first) * channels;
    const auto copied = static_cast<size_t>(to - from) * channels;

    std::fill_n(out.begin(), skip, int16_t{0});
    copy(static_cast<uint64_t>(from), out.subspan(skip, copied));
    std::fill_n(
        out.begin() + static_cast<ptrdiff_t>(skip + copied),
        n * channels - skip - copied,
        int16_t{0});

    return n;
}

void SoundTrack::copy(uint64_t from, std::span<int16_t> out) const {
    const uint64_t begin = from * channels;

    copy_sound(pcm, not_numbers, begin, begin + out.size() / 8 * 8, out);
}

void copy_sound(
    std::span<const int16_t> pcm,
    std::span<const uint64_t> not_numbers,
    uint64_t from,
    uint64_t rest,
    std::span<int16_t> out) {
    std::ranges::copy(pcm.subspan(static_cast<size_t>(from), out.size()), out.begin());
    for (auto at = std::ranges::lower_bound(not_numbers, std::max(from, rest));
         at != not_numbers.end() && *at < from + out.size();
         ++at) {
        out[static_cast<size_t>(*at - from)] = 0;
    }
}

bool SoundTrack::fails_within(uint64_t asked) const noexcept {
    if (!fails_at || asked == 0) {
        return false;
    }
    if (!offset) {
        return asked >= *fails_at;
    }

    const uint64_t distance = static_cast<uint64_t>(std::abs(*offset));
    const uint64_t used = std::min(asked, length);

    return *offset >= 0 ? used + distance >= *fails_at
                        : used > distance && used - distance >= *fails_at;
}

}  // namespace bink2

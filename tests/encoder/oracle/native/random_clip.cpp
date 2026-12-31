#include "random_clip.hpp"

#include "random.hpp"
#include "core/runtime_math.hpp"

#include "bink2/encoder/clip_sound.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/container/sequence_encoder.hpp"
#include "bink2/core/types.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <numbers>
#include <utility>

namespace clips {
namespace {

namespace runtime = bink2::runtime;  // the same everywhere, unlike the C library's functions

// A picture larger than the frame, through which the frame moves.
struct Texture {
    int width;
    int height;

    std::vector<uint8_t> pixels;

    [[nodiscard]] uint8_t at(int x, int y) const {
        return pixels
            [static_cast<size_t>(std::clamp(y, 0, height - 1)) * static_cast<size_t>(width)
             + static_cast<size_t>(std::clamp(x, 0, width - 1))];
    }

    // In half pixels.
    [[nodiscard]] uint8_t at_half(int x2, int y2) const {
        const int x = x2 >> 1;
        const int y = y2 >> 1;
        const int dx = x2 & 1;
        const int dy = y2 & 1;

        return static_cast<uint8_t>(
            (at(x, y) + at(x + dx, y) + at(x, y + dy) + at(x + dx, y + dy) + 2) >> 2);
    }
};

uint8_t to_byte(double v) {
    return static_cast<uint8_t>(std::clamp(std::nearbyint(v), 0.0, 255.0));
}

void paint(Random& r, Texture& t, int x0, int y0, int x1, int y1) {
    const uint32_t kind = r.below(13);
    const double base = r.uniform(0.0, 255.0);
    const double other = r.uniform(0.0, 255.0);
    const double amount = runtime::pow(10.0, r.uniform(0.0, 2.2));
    const double gx = r.uniform(-4.0, 4.0);
    const double gy = r.uniform(-4.0, 4.0);
    const double fx = r.uniform(0.0, 1.6);
    const double fy = r.uniform(0.0, 1.6);
    const double phase = r.uniform(0.0, 6.28);
    const int cell = r.pick({1, 2, 3, 4, 7, 8, 16});
    const int period = r.between(1, 12);
    std::array<uint8_t, 64> tile{};

    for (uint8_t& v : tile) {
        v = to_byte(r.chance(0.5) ? base : other);
    }

    double walk = base;
    for (int y = y0; y < y1; ++y) {
        for (int x = x0; x < x1; ++x) {
            double v = base;

            switch (kind) {
                case 0:
                    break;
                case 1:
                    v = base + gx * (x - x0) + gy * (y - y0);
                    break;
                case 2:
                    v = r.uniform(0.0, 256.0);
                    break;
                case 3:
                    v = base + r.uniform(-amount, amount);
                    break;
                case 4:
                    v = base + amount * runtime::sin(fx * x + fy * y + phase);
                    break;
                case 5:
                    v = ((x / cell) + (y / cell)) % 2 != 0 ? base : other;
                    break;
                case 6:
                    v = (x / period) % 2 != 0 ? base : other;
                    break;
                case 7:
                    v = (y / period) % 2 != 0 ? base : other;
                    break;
                case 8:
                    v = tile[static_cast<size_t>((y & 7) * 8 + (x & 7))];
                    break;
                case 9:
                    v = r.chance(0.03) ? other : base;
                    break;
                case 10:
                    v = walk = std::clamp(walk + r.uniform(-amount, amount) * 0.2, 0.0, 255.0);
                    break;
                case 11:
                    v = r.chance(0.5) ? 0.0 : 255.0;
                    break;
                default:
                    v = base + amount * runtime::sin(fx * x + phase) * runtime::cos(fy * y)
                        + r.uniform(-2.0, 2.0);
            }
            t.pixels
                [static_cast<size_t>(y) * static_cast<size_t>(t.width) + static_cast<size_t>(x)] =
                to_byte(v);
        }
    }
}

Texture make_texture(Random& r, int width, int height) {
    Texture t{
        width,
        height,
        std::vector<uint8_t>(static_cast<size_t>(width) * static_cast<size_t>(height))};

    paint(r, t, 0, 0, width, height);

    for (uint32_t n = r.below(12); n != 0; --n) {
        const int x = r.between(0, width - 1);
        const int y = r.between(0, height - 1);

        const int w = r.between(1, width);
        const int h = r.between(1, height);

        paint(r, t, x, y, std::min(width, x + w), std::min(height, y + h));
    }

    return t;
}

// The frames of one plane: a texture that moves, things on it that move on their
// own, noise, fades, cuts and standstill.
class PlaneSource {
public:
    PlaneSource(Random& r, uint32_t width, uint32_t height, bool is_alpha)
        : width_(static_cast<int>(width))
        , height_(static_cast<int>(height))
        , is_alpha_(is_alpha) {
        cut(r);
    }

    std::vector<uint8_t> next(Random& r, bool is_cut) {
        if (is_cut) {
            cut(r);
        } else if (r.chance(0.1)) {
            set_speed(r);
        }

        std::vector<uint8_t> out(static_cast<size_t>(width_) * static_cast<size_t>(height_));

        if (is_constant_) {
            if (r.chance(0.05)) {
                constant_ = static_cast<uint8_t>(r.below(256));
            }

            std::fill(out.begin(), out.end(), constant_);
            return out;
        }

        for (int y = 0; y < height_; ++y) {
            for (int x = 0; x < width_; ++x) {
                int v = background_.at_half(2 * x + x_, 2 * y + y_);

                for (const Sprite& s : sprites_) {
                    if (x >= s.x && y >= s.y && x < s.x + s.w && y < s.y + s.h) {
                        v = sprite_.at(x - s.x, y - s.y);
                    }
                }

                out[static_cast<size_t>(y) * static_cast<size_t>(width_) + static_cast<size_t>(x)] =
                    static_cast<uint8_t>(v);
            }
        }

        if (noise_ != 0) {
            for (uint8_t& v : out) {
                if (r.chance(noise_share_)) {
                    v = to_byte(v + r.between(-noise_, noise_));
                }
            }
        }

        if (fade_ != 0.0) {
            for (uint8_t& v : out) {
                v = to_byte(v + fade_ * age_);
            }
        }

        ++age_;
        x_ += dx_;
        y_ += dy_;
        for (Sprite& s : sprites_) {
            s.x += s.dx, s.y += s.dy;
        }

        return out;
    }

private:
    struct Sprite {
        int x;
        int y;
        int w;
        int h;
        int dx;
        int dy;
    };

    void set_speed(Random& r) {
        const int reach = r.pick({0, 1, 3, 8, 20, 60});

        dx_ = r.between(-reach, reach);
        dy_ = r.between(-reach, reach);

        for (Sprite& s : sprites_) {
            s.dx = r.between(-6, 6), s.dy = r.between(-6, 6);
        }
    }

    void cut(Random& r) {
        background_ = make_texture(r, width_ + 48, height_ + 48);
        x_ = y_ = 48;
        sprite_ = make_texture(r, 40, 40);
        sprites_.resize(r.below(4));

        for (Sprite& s : sprites_) {
            s = {
                r.between(0, width_ - 1),
                r.between(0, height_ - 1),
                r.between(4, 40),
                r.between(4, 40),
                0,
                0};
        }

        set_speed(r);
        noise_ = r.chance(0.5) ? 0 : r.pick({1, 2, 4, 12, 60});
        noise_share_ = runtime::pow(10.0, r.uniform(-3.0, 0.0));
        fade_ = r.chance(0.15) ? r.uniform(-8.0, 8.0) : 0.0;
        age_ = 0;
        is_constant_ = r.chance(is_alpha_ ? 0.3 : 0.05);
        constant_ = is_alpha_ && r.chance(0.5) ? (r.chance(0.5) ? 0 : 255)
                                               : static_cast<uint8_t>(r.below(256));
    }

    int width_;
    int height_;
    bool is_alpha_;

    Texture background_{};
    Texture sprite_{};
    std::vector<Sprite> sprites_;

    int x_{0};
    int y_{0};
    int dx_{0};
    int dy_{0};

    int noise_{0};
    double noise_share_{0.0};
    double fade_{0.0};

    int age_{0};
    bool is_constant_{false};
    uint8_t constant_{0};
};

void choose_codec(Random& r, Settings& s) {
    s.version = r.pick({200u, 200u, 200u, 200u, 201u, 101u, 101u, 101u, 100u});
    if (s.version == 200) {
        s.flags |= kNewest;
    }
    if (r.chance(0.35)) {
        s.flags |= kAlpha | r.pick({0u, kAlphaWeight, kAlphaWeight});
    }
    if (s.is_bink1()) {
        return;
    }

    if (r.chance(0.25)) {
        s.flags |= kHdr;
        s.nits = r.pick({80u, 100u, 400u, 1000u, 4321u, 10000u});
    }
    s.flags |= r.below(4);
    if (r.chance(0.2)) {
        s.flags |= r.below(4) << 14;
    }
    if (r.chance(0.3)) {
        s.flags |= r.below(4) << 24;
    }
}

void choose_size(Random& r, Settings& s, uint32_t& frames) {
    const auto side = [&] {
        const uint32_t limit = r.pick({8u, 40u, 100u, 100u, 200u});

        return r.chance(0.4) ? 16 * (1 + r.below(limit / 16 + 1)) : 1 + r.below(limit);
    };

    s.width = side();
    s.height = side();
    frames = 1 + r.below(r.chance(0.1) ? 40 : 10);

    const double kind = r.uniform(0.0, 1.0);
    if (kind < 0.06) {  // many rows, for the slices
        s.height = 200 + r.below(1200);
        s.width = 1 + r.below(80);
    } else if (kind < 0.09) {
        s.width = 200 + r.below(1200);
        s.height = 1 + r.below(80);
    } else if (kind < 0.12) {  // many frames, for the rate control
        s.width = 1 + r.below(48);
        s.height = 1 + r.below(48);
        frames = 40 + r.below(160);
    }
}

// From far too little to more than anything needs.
void choose_rates(Random& r, Settings& s, uint32_t frames) {
    // RAD stores reduced fractions.
    static constexpr std::array<std::array<uint32_t, 2>, 12> kRates{
        {{15, 1},
         {25, 1},
         {30, 1},
         {30000, 1001},
         {24, 1},
         {60, 1},
         {7, 3},
         {24000, 1001},
         {120, 1},
         {1, 1},
         {2469, 200},
         {50, 1}}};

    const auto rate = kRates[r.below(kRates.size())];
    s.fps_num = rate[0];
    s.fps_den = rate[1];
    if (r.chance(0.2)) {
        s.key_every = 1 + r.below(8);
    }

    const double pixels = static_cast<double>(s.width) * s.height;
    const double exponent = r.chance(0.85) ? r.uniform(-2.2, 0.5) : r.uniform(-4.0, 1.5);
    const double base = std::max(1.0, pixels * runtime::pow(10.0, exponent));
    const bool is_steady = r.chance(0.7);
    const double peak = r.chance(0.6) ? 3.0 : r.uniform(1.0, r.chance(0.2) ? 20.0 : 4.0);
    for (uint32_t i = 0; i < frames; ++i) {
        const double target = is_steady ? base : base * runtime::pow(4.0, r.uniform(-1.0, 1.0));

        s.frames.push_back(
            {static_cast<uint32_t>(target), static_cast<uint32_t>(target * peak), r.chance(0.04)});
    }

    s.two_pass = r.chance(0.6);
    if (s.two_pass) {
        return;
    }

    if (r.chance(0.4)) {
        s.quality =
            static_cast<float>(r.pick({0.01, 0.05, 0.1, 0.2, 0.3, 0.5, 0.7, 1.0, 1.5, 3.0, 8.0}));
    }
    if (r.chance(0.25)) {
        s.key_rate = 1 + r.below(static_cast<uint32_t>(base * 10.0) + 1);
    }
}

SoundTrack make_sound(Random& r, const Settings& s, bool allows_oldest) {
    SoundTrack track;
    track.id = r.below(100);
    track.rate = r.pick({8000u, 11025u, 22050u, 32000u, 44100u, 48000u});
    track.channels = 1 + r.below(2);
    track.level = r.pick({0u, 2u, 4u, 4u, 4u, 9u, 20u});
    if (allows_oldest && r.chance(0.3)) {
        track.level += 100;
    }

    const double seconds =
        std::min(8.0, static_cast<double>(s.frames.size()) * s.fps_den / s.fps_num);
    const size_t samples = static_cast<size_t>(seconds * track.rate * r.uniform(0.2, 1.3)) + 1;
    const double step = 2.0 * std::numbers::pi * r.uniform(50.0, track.rate * 0.4) / track.rate;
    const double level = runtime::pow(10.0, r.uniform(1.0, 4.4));
    const double noise = r.uniform(0.0, 0.5);

    track.pcm.reserve(samples * track.channels);
    for (size_t i = 0; i < samples; ++i) {
        for (uint32_t c = 0; c < track.channels; ++c) {
            const double v =
                runtime::sin(step * static_cast<double>(i) + c) + r.uniform(-noise, noise);

            track.pcm.push_back(static_cast<int16_t>(std::clamp(level * v, -32768.0, 32767.0)));
        }
    }

    return track;
}

bink2::ClipSound encode_sound(const Settings& s) {
    bink2::ClipSound all;

    for (const SoundTrack& t : s.sound) {
        bink2::SoundClip pcm;
        pcm.rate = t.rate;
        pcm.channels = t.channels;
        pcm.bits = 16;

        for (const int16_t v : t.pcm) {
            pcm.data.push_back(static_cast<uint8_t>(v));
            pcm.data.push_back(static_cast<uint8_t>(v >> 8));
        }
        pcm.total_bytes = pcm.data.size();

        bink2::ClipSoundOptions options;
        options.level = t.level % 100;
        options.audio_flags = s.version == 200
            ? bink2::audio_flags::kDCT | bink2::audio_flags::kVersion2
            : t.level < 100 ? bink2::audio_flags::kDCT
                            : 0;
        options.track_id = t.id;
        options.fps_num = s.fps_num;
        options.fps_den = s.fps_den;
        options.frame_count = static_cast<uint32_t>(s.frames.size());

        auto one = bink2::encode_clip_sound(bink2::ClipSoundSource(std::move(pcm)), options);
        if (!one) {
            continue;
        }

        all.tracks.insert(all.tracks.end(), one->tracks.begin(), one->tracks.end());
        all.chunks.insert(all.chunks.end(), one->chunks.begin(), one->chunks.end());
        all.budget.insert(all.budget.end(), one->budget.begin(), one->budget.end());
        all.analysis_bytes += one->analysis_bytes;
    }

    return all;
}

}  // namespace

std::string Settings::description() const {
    char out[400];

    std::snprintf(
        out,
        sizeof(out),
        "version %u flags %x, %ux%u, %zu frames at %u/%u, key every %u, key rate %u, quality %g, "
        "nits %u, %s, "
        "%zu tracks, %zu letters",
        version,
        flags,
        width,
        height,
        frames.size(),
        fps_num,
        fps_den,
        key_every,
        key_rate,
        static_cast<double>(quality),
        nits,
        two_pass ? "two passes" : "one pass",
        sound.size(),
        text.size());

    return out;
}

Clip make(uint64_t seed) {
    Random r(seed);
    Clip clip;
    Settings& s = clip.settings;
    uint32_t frames = 0;

    choose_codec(r, s);
    choose_size(r, s, frames);
    choose_rates(r, s, frames);

    if (r.chance(0.1)) {
        for (uint32_t n = 1 + r.below(60); n != 0; --n) {
            s.text += static_cast<char>(r.between(' ', '~'));
        }
    }

    for (uint32_t t = r.chance(0.25) ? 1 + r.below(3) : 0; t != 0; --t) {
        s.sound.push_back(make_sound(r, s, s.version != 200));
    }

    const bool has_alpha = (s.flags & kAlpha) != 0;
    const bool has_hdr = (s.flags & kHdr) != 0;
    std::vector<PlaneSource> sources;

    for (int p = 0; p < 5; ++p) {
        const bool is_chroma = p == 1 || p == 2;
        sources.emplace_back(
            r,
            is_chroma ? (s.width + 1) / 2 : s.width,
            is_chroma ? (s.height + 1) / 2 : s.height,
            p == 3);
    }

    const double still = r.pick({0.0, 0.0, 0.1, 0.5});
    const double cut = r.pick({0.0, 0.05, 0.3});

    for (uint32_t i = 0; i < frames; ++i) {
        if (i != 0 && r.chance(still)) {
            clip.planes.push_back(clip.planes.back());
            continue;
        }

        const bool is_cut = i != 0 && r.chance(cut);
        auto& planes = clip.planes.emplace_back();
        for (size_t p = 0; p < 5; ++p) {
            if ((p != 3 || has_alpha) && (p != 4 || has_hdr)) {
                planes[p] = sources[p].next(r, is_cut);
            }
        }
    }

    return clip;
}

uint64_t hash(const Clip& clip) {
    const Settings& s = clip.settings;
    Hash h;

    for (const uint32_t v :
         {s.version,
          s.flags,
          s.width,
          s.height,
          s.fps_num,
          s.fps_den,
          s.key_every,
          s.key_rate,
          s.nits,
          std::bit_cast<uint32_t>(s.quality),
          s.two_pass ? 1u : 0u}) {
        h.add(v);
    }

    for (const char c : s.text) {
        h.add(static_cast<uint64_t>(c));
    }

    for (const FrameRequest& f : s.frames) {
        h.add(f.target), h.add(f.peak), h.add(f.is_key ? 1 : 0);
    }

    for (const SoundTrack& t : s.sound) {
        h.add(t.id), h.add(t.rate), h.add(t.channels), h.add(t.level);
        for (const int16_t v : t.pcm) {
            h.add(static_cast<uint64_t>(v));
        }
    }

    for (const auto& planes : clip.planes) {
        for (const auto& plane : planes) {
            h.add(plane);
        }
    }

    return h.value();
}

std::vector<uint8_t> encode(const Clip& clip) {
    const Settings& s = clip.settings;
    const uint32_t cw = (s.width + 1) / 2;
    const uint32_t ch = (s.height + 1) / 2;
    std::vector<bink2::VideoFrameView> views;

    for (const auto& p : clip.planes) {
        bink2::VideoFrameView& v = views.emplace_back();
        v.y = {p[0].data(), s.width, s.height, s.width};
        v.cr = {p[1].data(), cw, ch, cw};
        v.cb = {p[2].data(), cw, ch, cw};
        if (!p[3].empty()) {
            v.alpha = {p[3].data(), s.width, s.height, s.width};
        }
        if (!p[4].empty()) {
            v.hdr = {p[4].data(), s.width, s.height, s.width};
        }
    }

    bink2::ClipSound sound = encode_sound(s);

    bink2::SequenceRateOptions rates;
    rates.fps_num = s.fps_num;
    rates.fps_den = s.fps_den;

    for (const FrameRequest& f : s.frames) {
        rates.targets.push_back(f.target);
        rates.peaks.push_back(f.peak);
        rates.keyframes.push_back(f.is_key ? 1 : 0);
    }

    rates.key_frame_every = s.key_every;
    rates.key_rate = s.key_rate;
    rates.two_pass = s.two_pass;
    rates.audio = sound.budget;
    rates.analysis_audio_bytes = sound.analysis_bytes;

    bool has_alpha = (s.flags & kAlpha) != 0;
    const bool has_hdr = (s.flags & kHdr) != 0;
    bink2::ContainerOptions container;
    container.width = s.width;
    container.height = s.height;
    container.frame_rate = s.fps_num;
    container.frame_rate_div = s.fps_den;
    container.tracks = sound.tracks;
    std::vector<bink2::ContainerFrame> frames;

    if (s.is_bink1()) {
        bink2::Bink1SequenceOptions options{rates, {}};
        options.video.marker = s.version == 100 ? bink2::marker::kBink1i : bink2::marker::kBink1k;
        options.video.encode_alpha = has_alpha;
        options.video.quality_override = s.quality;

        auto coded = bink2::encode_bink1_sequence(
            options,
            s.width,
            s.height,
            views.size(),
            bink2::read_from(views));
        if (!coded) {
            return {};
        }

        frames = std::move(*coded);
        container.marker = options.video.marker;
        if (s.version != 100) {
            container.extended_header.assign(
                bink2::kExtendedHeaderEnd.begin(),
                bink2::kExtendedHeaderEnd.end());
        }
    } else {
        static constexpr uint32_t kSlices[] = {2, 3, 4, 8};
        bink2::Bink2SequenceOptions options{rates, {}, {}};
        options.video.marker = s.version == 200 ? bink2::marker::kBink27n
            : has_hdr                           ? bink2::marker::kBink27
                                                : bink2::marker::kBink25;
        options.video.encode_alpha = has_alpha;
        options.video.encode_hdr = has_hdr;
        options.video.hdr_nits = s.nits;
        options.video.slice_count = kSlices[s.flags & 3];
        options.video.deb_flags = s.flags & 0xC000;
        options.video.vaq_mode = s.flags >> 24 & 3;
        options.video.alpha_weight_mode = (s.flags & kAlphaWeight) != 0;
        options.video.quality_override = s.quality;

        auto coded = bink2::encode_bink2_sequence(
            options,
            s.width,
            s.height,
            views.size(),
            bink2::read_from(views));
        if (!coded) {
            return {};
        }

        frames = std::move(coded->frames);
        has_alpha = coded->alpha;
        container.marker = options.video.marker;
        container.extended_header = std::move(coded->extended_header);
        container.flags |= bink2::bink2_container_slice_flags(options.video.slice_count, s.height);
        if (s.version == 200) {
            container.flags |= static_cast<uint32_t>(bink2::OpenFlags::AudioV2);
        }
    }

    bink2::add_header_text(container.extended_header, s.text);
    if (has_alpha) {
        container.flags |= static_cast<uint32_t>(bink2::OpenFlags::Alpha);
    }
    if (has_hdr) {
        container.flags |= static_cast<uint32_t>(bink2::OpenFlags::Hdr);
    }
    if (s.version != 100) {
        container.flags |= static_cast<uint32_t>(bink2::OpenFlags::YCrCbNew);
    }
    sound.add_to(frames);

    auto file = bink2::build_bink_container(container, frames);

    return file ? std::move(*file) : std::vector<uint8_t>();
}

}  // namespace clips

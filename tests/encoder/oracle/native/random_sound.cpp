#include "random_sound.hpp"

#include "random.hpp"
#include "core/runtime_math.hpp"

#include "bink2/audio/audio_encoder.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <numbers>

namespace sounds {
namespace {

namespace runtime = bink2::runtime;  // the same everywhere, unlike the C library's functions

// A few seconds of something: tones, noise, clicks and silence with sudden changes.
std::vector<int16_t> make_signal(Random& r, uint32_t rate, uint32_t channels, size_t samples) {
    std::vector<int16_t> out(samples * channels);
    const bool is_same = r.below(3) == 0;

    for (uint32_t c = 0; c < channels; ++c) {
        if (c != 0 && is_same) {
            for (size_t i = 0; i < samples; ++i) {
                out[i * channels + c] = out[i * channels];
            }

            break;
        }

        double low = 0.0;
        for (size_t at = 0; at < samples;) {
            const size_t end = std::min(samples, at + 1 + r.below(static_cast<uint32_t>(samples)));
            const double level = runtime::pow(10.0, r.uniform(-0.3, 4.8));
            const uint32_t kind = r.below(9);
            double f = r.uniform(10.0, rate * 0.5);
            const double sweep = r.uniform(-1.0, 1.0) * f / static_cast<double>(end - at);
            const double smooth = runtime::pow(10.0, r.uniform(-3.0, 0.0));
            const uint32_t period = 1 + r.below(2000);
            double phase = r.uniform(0.0, 6.28);

            for (size_t i = at; i < end; ++i) {
                double v = 0.0;

                switch (kind) {
                    case 0:
                        break;
                    case 1:
                        v = level * runtime::sin(phase += 2.0 * std::numbers::pi * f / rate);
                        break;
                    case 2:
                        v = level
                            * runtime::sin(
                                phase += 2.0 * std::numbers::pi * std::fabs(f += sweep) / rate);
                        break;
                    case 3:
                        v = r.uniform(-level, level);
                        break;
                    case 4:
                        v = low += smooth * (r.uniform(-level, level) - low);
                        break;
                    case 5:
                        v = (i / period) % 2 != 0 ? level : -level;
                        break;
                    case 6:
                        v = i % period == 0 ? level : 0.0;
                        break;
                    case 7:
                        v = r.between(-1, 1);
                        break;
                    default:
                        phase += 2.0 * std::numbers::pi * f / rate;
                        v = level
                            * (runtime::sin(phase) + 0.5 * runtime::sin(3.01 * phase)
                               + 0.001 * r.uniform(-1.0, 1.0));
                }

                out[i * channels + c] =
                    static_cast<int16_t>(std::clamp(std::nearbyint(v), -32768.0, 32767.0));
            }
            at = end;
        }
    }

    return out;
}

bink2::Expected<bink2::BinkAudioEncoder> make_encoder(const Stream& s) {
    return bink2::BinkAudioEncoder::create(
        {s.rate, s.channels, s.flags, static_cast<uint32_t>(s.level)});
}

}  // namespace

std::string Stream::description() const {
    char out[120];

    std::snprintf(
        out,
        sizeof(out),
        "%u Hz, %u channels, flags %u, level %d",
        rate,
        channels,
        flags,
        level);

    return out;
}

Stream make(uint64_t seed) {
    Random r(seed);
    Stream s;

    s.rate = r.pick(
        {8000u, 11025u, 16000u, 22050u, 24000u, 32000u, 44100u, 48000u, 88200u, 96000u, 192000u});
    if (r.below(5) == 0) {
        s.rate = 3000 + r.below(190000);
    }

    s.channels = 1 + r.below(2);
    s.flags = r.pick({0u, 1u, 1u, 5u});
    s.level = r.pick({4, 4, 0, 1, 2, 3, 5, 6, 8, 10, 15, 25, 40, 99, -1});
    s.blocks = 24;

    const auto encoder = make_encoder(s);
    if (encoder) {
        s.pcm = make_signal(
            r,
            s.rate,
            s.channels,
            encoder->frame_samples() + size_t{encoder->hop_samples()} * (s.blocks - 1));
    }

    return s;
}

uint64_t hash(const Stream& s) {
    Hash h;

    for (const uint32_t v :
         {s.rate, s.channels, s.flags, static_cast<uint32_t>(s.level), s.blocks}) {
        h.add(v);
    }

    for (const int16_t v : s.pcm) {
        h.add(static_cast<uint64_t>(v));
    }

    return h.value();
}

std::vector<std::vector<uint8_t>> encode(const Stream& s) {
    std::vector<std::vector<uint8_t>> packets;
    auto encoder = make_encoder(s);

    if (!encoder || s.pcm.empty()) {
        return packets;
    }

    const size_t window = size_t{encoder->frame_samples()} * s.channels;
    const size_t hop = size_t{encoder->hop_samples()} * s.channels;

    for (uint32_t b = 0; b < s.blocks; ++b) {
        auto packet = encoder->encode_frame(std::span(s.pcm).subspan(b * hop, window));
        if (!packet) {
            break;
        }
        packets.push_back(std::move(*packet));
    }

    return packets;
}

}  // namespace sounds

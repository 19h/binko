// The sound of a clip as RAD encodes it: opening the tracks, their common gain, and
// encoding them.
#include "bink2/encoder/clip_sound.hpp"

#include "bink2/audio/sound_list.hpp"

#include <algorithm>
#include <memory>
#include <utility>

namespace bink2 {
namespace {

constexpr size_t kBuffer = 0x2000;  // 16 KB, in which RAD reads what it only measures or skips

// A track, or a list with the samples to use and the format of the track.
struct Voice {
    SoundTrack track;
    std::shared_ptr<SoundList> list{};
    std::vector<SampleRange> ranges{};
    // the track after going back to the start, if it isn't the same
    std::optional<SoundTrack> restart{};
};

// Reads a voice from its start.
class VoiceReader {
public:
    explicit VoiceReader(const Voice& voice)
        : track_(&voice.track)
        , restart_(voice.restart ? &*voice.restart : nullptr) {
        if (voice.list != nullptr) {
            list_.emplace(*voice.list, voice.ranges, voice.track.offset);
        }
    }

    // Gets everything that RAD measures the sound level of, from now on.
    void set_listener(std::vector<int16_t>* heard) noexcept {
        heard_ = heard;
        if (list_) {
            list_->set_listener(heard);
        }
    }

    // Goes on until there is nothing to read, without regard to the offset.
    void read_rest() {
        if (list_) {
            return list_->read_rest();
        }
        while (heard_to_ < track_->samples()) {
            hear(heard_to_ + kBuffer / track_->channels);
        }
    }

    // That a list gets when it is read; for a track, see apply_sound_gain.
    void set_list_gain(float gain) noexcept {
        list_gain_ = gain;
    }

    // Goes back to the start. If a Bink or Smacker file ended too early for what was read
    // of it, RAD gets nothing from it any more.
    void rewind() {
        if (list_) {
            return list_->rewind();
        }
        if (has_failed()) {
            lose_sound();
        }
        if (restart_ != nullptr) {
            track_ = restart_;
        }
        at_ = asked_ = 0;
    }

    [[nodiscard]] bool has_failed() const noexcept {
        return lost_ || track_->fails_within(asked_);
    }

    void lose_sound() {
        lost_ = SoundTrack{
            track_->rate,
            track_->channels,
            {},
            track_->length,
            std::nullopt,
            track_->offset};
    }

    // Reads up to out.size() values of the interleaved track.
    size_t read(std::span<int16_t> out) {
        if (list_) {
            const size_t got = list_->read(out);
            apply_sound_gain(out.first(got), list_gain_);

            return got;
        }

        asked_ += out.size() / track_->channels;
        const size_t n = (lost_ ? *lost_ : *track_).read(at_, out);
        const int64_t offset = track_->offset.value_or(0);

        if (heard_ != nullptr && at_ == 0) {  // what is skipped counts, too
            while (std::cmp_less(
                heard_to_,
                std::min<int64_t>(offset, static_cast<int64_t>(track_->samples())))) {
                hear(
                    std::min(
                        heard_to_ + kBuffer / track_->channels,
                        static_cast<uint64_t>(offset)));
            }
        }
        at_ += n;
        if (heard_ != nullptr) {
            hear(static_cast<uint64_t>(std::max<int64_t>(static_cast<int64_t>(at_) + offset, 0)));
        }

        return n * track_->channels;
    }

private:
    // Hands the samples up to `end` to the listener, read in one request.
    void hear(uint64_t end) {
        end = std::min<uint64_t>(end, track_->samples());
        if (heard_to_ >= end) {
            return;
        }

        const size_t before = heard_->size();
        const size_t count = static_cast<size_t>(end - heard_to_) * track_->channels;

        heard_->resize(before + count);
        track_->copy(heard_to_, std::span(*heard_).subspan(before));
        heard_to_ = end;
    }

    const SoundTrack* track_;
    const SoundTrack* restart_;       // in its place after going back
    std::optional<SoundTrack> lost_;  // or this, once there is nothing to read
    uint64_t at_{0}, asked_{0};       // in samples, since the start
    std::vector<int16_t>* heard_{nullptr};
    uint64_t heard_to_{0};  // samples of the track that the listener has
    std::optional<SoundListReader> list_;
    float list_gain_{1.0f};
};

Expected<std::vector<Voice>> open_voices(
    const ClipSoundSource& source,
    const ClipSoundOptions& options) {
    std::vector<Voice> voices;
    if (source.parts.empty()) {
        return voices;
    }

    const ClipSoundSource::Part* first_part = &source.parts.front();
    while (first_part->list != nullptr) {
        first_part = &first_part->list->parts.front();
    }
    const SoundClip& first = first_part->clip;

    const auto included = [&](uint32_t rate, uint64_t samples) {
        return options.include.sample_ranges(
            static_cast<int32_t>(options.input_frames),
            options.input_fps_num,
            options.input_fps_den,
            rate,
            samples);
    };
    const auto add = [&](const ClipSoundSource::Part& part, uint32_t channel) -> Expected<void> {
        SoundTrackOptions how{options.rate, channel, 0, std::nullopt};
        if (options.input_frames != 0) {
            how.ranges = included(part.clip.rate, part.clip.samples());
        }

        const auto open = [&](const SoundClip& clip) {
            auto track = make_sound_track(clip, how);
            if (track) {
                track->set_start_offset(options.start_offset_ms);
            }

            return track;
        };
        auto track = open(part.clip);
        if (!track) {
            return std::unexpected(track.error());
        }

        Voice voice{std::move(*track)};
        if (!part.clip.restart.empty()) {
            SoundClip clip = part.clip;
            clip.data = std::move(clip.restart);
            voice.restart = std::move(*open(clip));  // works like the first time
        }
        voices.push_back(std::move(voice));

        return {};
    };

    if (source.layout == ClipSoundSource::Layout::kTracks) {
        for (const auto& part : source.parts) {
            if (auto added = add(part, 0); !added) {
                return std::unexpected(added.error());
            }
        }

        return voices;
    }

    if (source.layout == ClipSoundSource::Layout::kClip) {
        for (const uint32_t channel : sound_track_channels(first, options.input_track)) {
            if (auto added = add(source.parts.front(), channel); !added) {
                return std::unexpected(added.error());
            }
        }

        return voices;
    }

    auto list = SoundList::open(
        source,
        options.rate != 0 ? options.rate : first.rate,
        first.channels < 2 ? 1 : 2);
    if (!list) {
        return std::unexpected(list.error());
    }

    Voice voice;
    voice.track.rate = list->rate();
    voice.track.channels = list->channels();
    voice.track.length = list->length();
    voice.track.set_start_offset(options.start_offset_ms);
    voice.ranges = included(list->rate(), list->length());
    voice.list = std::make_shared<SoundList>(std::move(*list));

    voices.push_back(std::move(voice));
    return voices;
}

// The length of the silence before the source, in int16 values.
uint64_t silent_values(const SoundTrack& track, const ClipSoundOptions& options) {
    const uint64_t byte_rate = 2u * track.rate * track.channels;
    const auto start = static_cast<uint32_t>(options.start_frame);
    // The lowest number has no positive counterpart and stays negative.
    const auto milliseconds = static_cast<uint64_t>(int64_t{static_cast<int32_t>(0u - start)});
    const uint64_t bytes = options.start_frame > 0
        ? byte_rate * (start - 1u) * options.fps_den / options.fps_num
        : milliseconds * byte_rate / 1000u;

    return (static_cast<uint32_t>(bytes) & ~3u) / 2u;
}

Expected<std::vector<BinkAudioChunk>> encode_voice(
    BinkAudioEncoder& encoder,
    VoiceReader& reader,
    const SoundTrack& track,
    const ClipSoundOptions& options) {
    encoder.reset();
    bool is_endless = false;

    const auto read_source = [&](std::span<int16_t> out) {
        size_t got = reader.read(out);
        size_t last = got;

        // RAD starts over after every read that comes up short, also when more
        // files of a list would follow.
        while (options.loop && last < out.size() && !is_endless) {
            out = out.subspan(last);
            reader.rewind();
            last = reader.read(out);
            is_endless = last == 0;
            got += last;
        }

        return got;
    };
    const auto read = [&read_source,
                       silent = silent_values(track, options)](std::span<int16_t> out) mutable {
        const size_t n = static_cast<size_t>(std::min<uint64_t>(silent, out.size()));
        std::fill_n(out.begin(), n, int16_t{0});
        silent -= n;

        return n < out.size() ? n + read_source(out.subspan(n)) : n;
    };

    auto chunks =
        encoder.encode_stream(read, options.fps_num, options.fps_den, options.frame_count);
    if (is_endless) {
        return std::unexpected(
            Error{ErrorCode::InvalidArgument, "RAD never finishes: there is no sound to repeat."});
    }

    return chunks;
}

// The gain when RAD measures the level in advance. It reads several tracks like the encoder
// does, but a single one without its offset, since it opens the file again for that.
float voices_gain(const std::vector<Voice>& voices, const ClipSoundOptions& options) {
    std::vector<SoundTrack> heard(voices.size());
    for (size_t i = 0; i < voices.size(); ++i) {
        heard[i].rate = voices[i].track.rate;
        heard[i].channels = voices[i].track.channels;

        VoiceReader reader(voices[i]);
        reader.set_listener(&heard[i].pcm);
        std::vector<int16_t> buffer(voices.size() > 1 ? kBuffer : 0);

        while (!buffer.empty() && reader.read(buffer) != 0) {
        }
        reader.read_rest();
    }

    return sound_gain(heard, options.normalize, options.normalize_level);
}

// The gain for a voice when RAD measures another clip than the one it reads.
float other_gain(
    const ClipSoundSource& source,
    const Voice& voice,
    const ClipSoundOptions& options) {
    const auto clip = source.open_measured();
    if (!clip) {
        return 1.0f;
    }

    SoundTrackOptions how{voice.track.rate, 0, voice.track.channels, std::nullopt};
    if (options.input_frames != 0) {
        const SoundClip& read = source.parts.front().clip;
        how.ranges = options.include.sample_ranges(
            static_cast<int32_t>(options.input_frames),
            options.input_fps_num,
            options.input_fps_den,
            read.rate,
            read.samples());
    }

    auto track = make_sound_track(*clip, how);
    if (!track) {
        return 1.0f;
    }

    std::vector<Voice> voices;
    voices.push_back({std::move(*track)});

    return voices_gain(voices, options);
}

RateAudioStep budget_step(const BinkAudioChunk& chunk) {
    RateAudioStep step;

    if (chunk.data.empty()) {
        return step;
    }

    step.read_bytes = chunk.read_bytes;
    step.coded_bytes = static_cast<uint32_t>(chunk.data.size()) - 4u;
    step.consumed_bytes = chunk.unpacked_bytes;
    step.is_last = chunk.is_last;
    step.block_bytes = static_cast<uint32_t>(chunk.data.size()) + 4u;

    return step;
}

}  // namespace

Expected<ClipSound> encode_clip_sound(
    const ClipSoundSource& source,
    const ClipSoundOptions& options) {
    auto voices = open_voices(source, options);
    if (!voices) {
        return std::unexpected(voices.error());
    }

    // To measure the level, RAD reads all of the sound in the first pass, or in advance if
    // there is only one. A list may start over in the first pass, so that some of
    // its sound counts twice.
    const bool is_measured = options.normalize != SoundNormalize::kNone;
    const bool is_read_twice = is_measured && (options.two_pass || voices->size() > 1);
    const bool is_list = source.layout == ClipSoundSource::Layout::kList;
    float gain = 1.0f;

    if (is_measured && !options.two_pass && !voices->empty()) {
        gain = voices->size() == 1 && source.open_measured
            ? other_gain(source, voices->front(), options)
            : voices_gain(*voices, options);
    }

    struct FirstPass {
        BinkAudioEncoder encoder;
        VoiceReader reader;
        std::vector<BinkAudioChunk> chunks;
    };

    std::vector<FirstPass> passes;
    std::vector<SoundTrack> heard(voices->size());
    for (const Voice& voice : *voices) {
        const SoundTrack& sound = voice.track;
        auto encoder = BinkAudioEncoder::create(
            {sound.rate, sound.channels, options.audio_flags, options.level});
        if (!encoder) {
            return std::unexpected(encoder.error());
        }

        SoundTrack& level = heard[passes.size()];
        level.rate = sound.rate;
        level.channels = sound.channels;
        FirstPass& pass = passes.emplace_back(std::move(*encoder), VoiceReader(voice));
        if (is_measured && options.two_pass) {
            pass.reader.set_listener(&level.pcm);
        }

        auto chunks = encode_voice(pass.encoder, pass.reader, sound, options);
        if (!chunks) {
            return std::unexpected(chunks.error());
        }

        pass.chunks = std::move(*chunks);
        if (is_measured && options.two_pass) {
            pass.reader.read_rest();
        }
        pass.reader.set_listener(nullptr);
    }

    if (is_measured && options.two_pass) {
        gain = sound_gain(heard, options.normalize, options.normalize_level);
    }
    heard.clear();

    ClipSound out;
    for (size_t i = 0; i < voices->size(); ++i) {
        Voice& voice = (*voices)[i];
        SoundTrack& sound = voice.track;
        auto& [encoder, reader, chunks] = passes[i];
        const bool is_lost =
            is_read_twice ? sound.fails_at.has_value() : options.two_pass && reader.has_failed();

        RateAudioTrack budget;
        budget.byte_rate = 2u * sound.rate * sound.channels;
        budget.total_bytes =
            encoder.stream_bytes(options.fps_num, options.fps_den, options.frame_count);

        const auto set_steps = [&budget, &from = chunks] {
            budget.steps.clear();
            for (const auto& chunk : from) {
                budget.steps.push_back(budget_step(chunk));
            }
        };
        set_steps();
        for (const RateAudioStep& step : budget.steps) {
            out.analysis_bytes += step.block_bytes;
        }

        // What the first pass leaves behind can change the walk through a list, or the start
        // of the sound.
        if (gain != 1.0f || is_lost || (options.two_pass && (is_list || voice.restart))) {
            apply_sound_gain(sound.pcm, gain);
            if (voice.restart) {
                apply_sound_gain(voice.restart->pcm, gain);
            }

            if (options.two_pass) {
                reader.rewind();
            } else {
                reader = VoiceReader(voice);
            }
            if (is_lost) {
                reader.lose_sound();
            }
            reader.set_list_gain(gain);

            auto again = encode_voice(encoder, reader, sound, options);
            if (!again) {
                return std::unexpected(again.error());
            }

            chunks = std::move(*again);
            if (!options.two_pass) {
                set_steps();
            }
        }

        ContainerTrack track;
        // A sum in RAD, too, which matters from 2^28 Hz on.
        track.type = sound.rate + 0x40000000u + (encoder.is_rdft() ? 0x80000000u : 0x10000000u)
            + (sound.channels == 2 ? 0x20000000u : 0u);
        track.track_id = options.track_id + static_cast<uint32_t>(out.tracks.size());

        for (const auto& chunk : chunks) {
            track.max_size = std::max(track.max_size, chunk.unpacked_bytes);
        }

        out.tracks.push_back(track);
        out.budget.push_back(std::move(budget));
        out.chunks.push_back(std::move(chunks));
    }

    return out;
}

void ClipSound::add_to(std::vector<ContainerFrame>& frames) {
    for (auto& track : chunks) {
        for (size_t i = 0; i < frames.size(); ++i) {
            frames[i].audio_chunks.push_back(
                i < track.size() ? std::move(track[i].data) : std::vector<uint8_t>{});
        }
    }
}

}  // namespace bink2

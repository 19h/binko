#include "bink2/encoder/clip_encoder.hpp"

#include "bink2/encoder/clip_source.hpp"
#include "bink2/container/container_writer.hpp"
#include "bink2/encoder/encoder.hpp"
#include "bink2/video/frame_converter.hpp"
#include "bink2/encoder/rate_control.hpp"
#include "bink2/container/sequence_encoder.hpp"

#include <algorithm>
#include <cstddef>
#include <memory>
#include <set>
#include <span>
#include <utility>

namespace bink2 {
namespace {

constexpr uint32_t kMaxFrames = 100'000'000;

std::unexpected<Error> failure(ErrorCode code, std::string message) {
    return std::unexpected(Error{code, std::move(message)});
}

class ClipEncoder {
public:
    explicit ClipEncoder(ClipEncodeOptions options)
        : options_(std::move(options)) {
    }

    Expected<EncodedClip> encode(const std::string& input) {
        if (auto ok = open(input); !ok) {
            return std::unexpected(ok.error());
        }
        if (auto ok = encode_sound(); !ok) {
            return std::unexpected(ok.error());
        }

        auto coded = options_.codec.bink1 ? encode_bink1() : encode_bink2();
        if (!coded) {
            return std::unexpected(coded.error());
        }

        return write(std::move(*coded));
    }

private:
    [[nodiscard]] bool is_old_bink1() const noexcept {
        return options_.codec.bink1 && options_.codec.marker != marker::kBink1k;
    }

    Expected<void> open(const std::string& input) {
        // The forced rate also counts for /AdjustFrameRate and for times in frame lists.
        auto source = open_clip(input, options_.force_rate);
        if (!source) {
            return std::unexpected(source.error());
        }
        source_ = std::move(*source);
        if (options_.threads != 0) {
            source_->use_rad_threads(options_.threads);
        }
        clip_ = source_->info();

        if (auto ok = check_raw_planes(); !ok) {
            return ok;
        }
        if (auto ok = choose_frames(); !ok) {
            return ok;
        }

        listed_key_frames_ = options_.rates.key_frames(
            static_cast<int32_t>(clip_.frame_count),
            clip_.fps_num,
            clip_.fps_den);

        // /NoAlphaWeight cancels both premultiply switches.
        if (options_.alpha.no_alpha_weight) {
            options_.alpha.premul_in = options_.alpha.premul_out = false;
        }
        has_alpha_ = !options_.raw_alpha.empty()
            || (options_.use_alpha && clip_.has_alpha && options_.raw_planes.empty());

        // 8-bit pictures always get 80 nits. The peak of floats is measured in the
        // first pass, which assumes the highest possible one. /Nits can only lower it.
        if (options_.codec.hdr) {
            nits_ = clip_.is_float ? rad_clamp_hdr_nits(clip_.peak_nits) : rad_sdr_hdr_nits();
            if (options_.nits != 0) {
                nits_ = std::min(nits_, rad_clamp_hdr_nits(options_.nits));
            }
        }

        FrameConversion conversion;
        conversion.filters = options_.filters.filters();
        conversion.alpha = options_.alpha;
        conversion.use_alpha = options_.use_alpha || has_alpha_;
        conversion.has_alpha = has_alpha_;
        conversion.force_rec709 = options_.force_rec709;
        conversion.rec2020 = options_.codec.hdr_version();
        conversion.hdr = options_.codec.hdr;
        conversion.bink1_old = is_old_bink1();
        conversion.nits = nits_;
        converter_.emplace(clip_, included_.front(), std::move(conversion));

        if (converter_->width() > 16384u || converter_->height() > 16384u) {
            return failure(
                ErrorCode::InvalidArgument,
                "Bink video must be between 1 and 16384 pixels in width and height.");
        }

        return {};
    }

    Expected<void> check_raw_planes() {
        const size_t luma = size_t{clip_.width} * clip_.height;
        const size_t chroma = (size_t{clip_.width} + 1u) / 2u * ((size_t{clip_.height} + 1u) / 2u);

        if (!options_.raw_planes.empty()) {
            if (!options_.filters.filters().empty()) {
                return failure(ErrorCode::InvalidArgument, "Raw planes cannot be filtered.");
            }
            clip_.frame_count =
                static_cast<uint32_t>(options_.raw_planes.size() / (luma + 2u * chroma));
        }

        if (!options_.raw_alpha.empty() && options_.raw_alpha.size() / luma < clip_.frame_count) {
            return failure(
                ErrorCode::InvalidArgument,
                "The alpha file has fewer frames than the video.");
        }

        return {};
    }

    // Applies /Include and /AdjustFrameRate.
    Expected<void> choose_frames() {
        const auto spans = options_.include.resolve(
            static_cast<int32_t>(clip_.frame_count),
            clip_.fps_num,
            clip_.fps_den);
        // RAD has no limit, but would need days for that many, and there is something to
        // remember for each of them.
        const auto too_many = [] {
            return failure(
                ErrorCode::InvalidArgument,
                "There would be more than 100 million frames.");
        };

        for (uint32_t f = 0; f < clip_.frame_count; ++f) {
            if (find_span(spans, static_cast<int32_t>(f)) == nullptr) {
                continue;
            }

            if (included_.size() == kMaxFrames) {
                return too_many();
            }
            included_.push_back(f);
        }

        if (included_.empty()) {
            return failure(
                ErrorCode::InvalidArgument,
                clip_.frame_count == 0 ? "The input has no frames."
                                       : "The include list holds no frame of the input.");
        }

        // The number of frames, and which one is shown. The products
        // wrap at 64 bits, which happens even without a change of the rate when the
        // numerator and the denominator are huge.
        rate_ = reduced_rate(clip_.rate());
        clip_.set_rate(rate_);
        const auto count_at = [this](RadFrameRate rate) {
            return static_cast<uint32_t>(
                uint64_t{clip_.fps_den} * rate.num * included_.size()
                / (uint64_t{clip_.fps_num} * rate.den));
        };

        const RadFrameRate wanted = reduced_rate(options_.adjust_rate);
        if (wanted.num != 0 && count_at(wanted) != 0) {
            rate_ = wanted;
        }
        const uint32_t count = std::max(1u, count_at(rate_));
        if (count > kMaxFrames) {
            return too_many();
        }
        shown_.resize(count);

        for (size_t i = 0; i < count; ++i) {
            const auto shown = static_cast<uint32_t>(
                uint64_t{clip_.fps_num} * rate_.den * i / (uint64_t{clip_.fps_den} * rate_.num));
            shown_[i] = std::min<size_t>(shown, included_.size() - 1);
        }

        return {};
    }

    // The planes of an output frame, which must be asked for in order. Frames that
    // /AdjustFrameRate drops still run through the filters.
    Expected<VideoFrameView> frame(size_t index) {
        for (; converted_ <= shown_[index]; ++converted_) {
            auto view = convert(included_[converted_]);
            if (!view) {
                return view;
            }
            view_ = *view;
        }

        return view_;
    }

    void rewind() {
        converted_ = 0;
        converter_->restart();
    }

    Expected<VideoFrameView> convert(uint32_t index) {
        const size_t luma = size_t{clip_.width} * clip_.height;
        const std::span<const uint8_t> alpha = options_.raw_alpha.empty()
            ? std::span<const uint8_t>()
            : std::span<const uint8_t>(options_.raw_alpha).subspan(index * luma, luma);

        if (!options_.raw_planes.empty()) {
            const uint32_t cw = (clip_.width + 1u) / 2u;
            const uint32_t ch = (clip_.height + 1u) / 2u;
            const size_t chroma = size_t{cw} * ch;
            const uint8_t* const planes = options_.raw_planes.data() + index * (luma + 2u * chroma);
            VideoFrameView view;

            view.y = {planes, clip_.width, clip_.height, clip_.width};
            view.cr = {planes + luma, cw, ch, cw};
            view.cb = {planes + luma + chroma, cw, ch, cw};

            if (!alpha.empty()) {
                view.alpha = {alpha.data(), clip_.width, clip_.height, clip_.width};
            }

            return view;
        }

        auto picture = source_->read(index);
        if (!picture) {
            return std::unexpected(picture.error());
        }

        const std::string filler =
            picture->older ? "Like RAD, this shows an older picture there." : "They are black.";
        if (picture->exr && !picture->exr->has_row.empty()) {
            warn(
                index,
                "cannot be read completely (possibly corrupted). Some rows are missing. " + filler);
        } else if (picture->has_unknown_pixels) {
            warn(
                index,
                "cannot be read (possibly corrupted). RAD shows what its memory happens to hold, "
                "and this zeros.");
        } else if (picture->is_damaged) {
            warn(
                index,
                picture->older || picture->is_older
                    ? "cannot be read (possibly corrupted). Like RAD, this shows an older one in "
                      "its place."
                    : "cannot be read (possibly corrupted). A black frame takes its place.");
        }
        if (picture->exr && picture->exr->has_unknown_pixels) {
            warn(
                index,
                "has parts that RAD cannot decode either; its output for them changes from run to "
                "run.");
        }

        if (!alpha.empty() && picture->bgra.size() == 4u * luma) {
            for (size_t i = 0; i < luma; ++i) {
                picture->bgra[4u * i + 3u] = alpha[i];
            }
            picture->has_alpha = true;
        }

        const bool is_listed_key_frame =
            index < listed_key_frames_.size() && listed_key_frames_[index] != 0;

        return converter_->convert(std::move(*picture), index, is_listed_key_frame);
    }

    // Both passes read the frames, but a warning is given once.
    void warn(uint32_t index, const std::string& problem) {
        if (warned_.insert(index).second) {
            warnings_.push_back(
                "The picture of frame " + std::to_string(index + 1) + " " + problem);
        }
    }

    // The input frame that every output frame shows.
    [[nodiscard]] std::vector<size_t> input_frames() const {
        std::vector<size_t> frames;
        frames.reserve(shown_.size());

        for (const size_t i : shown_) {
            frames.push_back(included_[i]);
        }

        return frames;
    }

    Expected<void> encode_sound() {
        if (!options_.use_sound) {
            return {};
        }

        const bool is_extra = options_.extra_sound.has_value();
        const auto sound =
            is_extra ? std::move(options_.extra_sound) : source_->sound(options_.sound.input_track);
        if (!sound) {
            return {};
        }

        ClipSoundOptions settings = options_.sound;
        settings.audio_flags = options_.codec.audio_flags;
        settings.fps_num = rate_.num;
        settings.fps_den = rate_.den;
        settings.frame_count = static_cast<uint32_t>(shown_.size());
        settings.two_pass = rate_control().two_pass;
        if (!is_extra) {
            settings.include = options_.include;
            settings.input_frames = clip_.frame_count;
            settings.input_fps_num = clip_.fps_num;
            settings.input_fps_den = clip_.fps_den;
        }

        auto encoded = encode_clip_sound(*sound, settings);
        if (encoded) {
            sound_ = std::move(*encoded);
        } else if (!is_extra && encoded.error().code == ErrorCode::UnsupportedFeature) {
            // Like RAD, go on without the sound of the input itself.
            warnings_.push_back("The sound is left out: " + encoded.error().message);
        } else {
            return std::unexpected(encoded.error());
        }

        return {};
    }

    [[nodiscard]] SequenceRateOptions rate_control() {
        RateClip rates;
        rates.input_frames = static_cast<int32_t>(clip_.frame_count);
        rates.input_bytes = clip_.file_bytes;
        rates.input_fps_num = clip_.fps_num;
        rates.input_fps_den = clip_.fps_den;
        rates.fps_num = rate_.num;
        rates.fps_den = rate_.den;
        rates.automatic_rate = automatic_data_rate(
            options_.codec.bink2_data_rate(),
            converter_->width(),
            converter_->height(),
            rate_.num,
            rate_.den,
            shown_.size(),
            clip_.file_bytes);

        SequenceRateOptions result;
        result.fps_num = rate_.num;
        result.fps_den = rate_.den;
        result.two_pass = options_.quality <= 0.0 && options_.key_rate == 0;

        for (const FrameRateTarget& target : options_.rates.targets(rates, input_frames())) {
            result.targets.push_back(target.budget);
            result.peaks.push_back(target.peak);
            // RAD skips the analysis pass when a frame has no rate.
            result.two_pass = result.two_pass && static_cast<int32_t>(target.rate) > 0;
        }

        for (const size_t f : input_frames()) {
            result.keyframes.push_back(f < listed_key_frames_.size() ? listed_key_frames_[f] : 0);
        }

        result.key_frame_every = options_.key_frame_every;
        result.key_rate = options_.key_rate;
        result.audio = sound_.budget;
        result.analysis_audio_bytes = sound_.analysis_bytes;
        result.before_final_pass = [this] {
            source_->start_second_pass();
        };

        return result;
    }

    Expected<std::vector<ContainerFrame>> encode_bink1() {
        Bink1SequenceOptions settings{rate_control(), {}};
        settings.video.marker = options_.codec.marker;
        settings.video.encode_alpha = has_alpha_;
        settings.video.quality_override = options_.quality;
        settings.video.threads = options_.threads;

        return encode_bink1_sequence(
            settings,
            converter_->width(),
            converter_->height(),
            shown_.size(),
            reader());
    }

    // Every pass reads the input again.
    FrameReader reader() {
        return [this](size_t index) {
            if (index == 0) {
                rewind();
            }

            return frame(index);
        };
    }

    Expected<std::vector<ContainerFrame>> encode_bink2() {
        Bink2SequenceOptions settings{rate_control(), {}, {}};
        settings.video.marker = options_.codec.marker;
        settings.video.quality_override = options_.quality;
        settings.video.encode_alpha = has_alpha_;
        settings.video.encode_hdr = options_.codec.hdr;
        settings.video.hdr_nits = nits_;
        settings.video.slice_count = options_.codec.slices;
        settings.video.deb_flags = options_.codec.deblock_flags;
        settings.video.vaq_mode = options_.codec.vaq_mode;
        settings.video.threads = options_.threads;
        // Premultiplied output needs no alpha weighting, even when /AlphaPremulIn
        // means that no conversion happens.
        settings.video.alpha_weight_mode =
            !options_.alpha.no_alpha_weight && !options_.alpha.premul_out;

        if (options_.codec.hdr && clip_.is_float && options_.nits == 0) {
            settings.after_analysis = [this](Bink2EncoderOptions& video) {
                const uint32_t measured = rad_hdr_auto_nits(converter_->max_linear());

                if (measured == 0 || measured >= clip_.peak_nits) {
                    return;
                }
                converter_->set_nits(measured);
                video.hdr_nits = measured;
            };
        }

        auto sequence = encode_bink2_sequence(
            settings,
            converter_->width(),
            converter_->height(),
            shown_.size(),
            reader());
        if (!sequence) {
            return std::unexpected(sequence.error());
        }
        extended_header_ = std::move(sequence->extended_header);
        has_alpha_ = sequence->alpha;

        return std::move(sequence->frames);
    }

    Expected<EncodedClip> write(std::vector<ContainerFrame> frames) {
        sound_.add_to(frames);

        ContainerOptions container;
        container.marker = options_.codec.marker;
        container.width = converter_->width();
        container.height = converter_->height();
        container.frame_rate = rate_.num;
        container.frame_rate_div = rate_.den;
        container.tracks = std::move(sound_.tracks);

        OpenFlags flags = OpenFlags::None;
        if (has_alpha_) {
            flags = flags | OpenFlags::Alpha;
        }
        if (options_.codec.hdr) {
            flags = flags | OpenFlags::Hdr;
        }
        if (!is_old_bink1()) {
            flags = flags | OpenFlags::YCrCbNew;
            container.extended_header = std::move(extended_header_);
            if (options_.codec.bink1) {
                container.extended_header.assign(
                    kExtendedHeaderEnd.begin(),
                    kExtendedHeaderEnd.end());
            }
        }

        container.flags = static_cast<uint32_t>(flags);
        if (!options_.codec.bink1) {
            container.flags |= bink2_container_slice_flags(options_.codec.slices, container.height);
            if (options_.codec.marker == marker::kBink27n) {
                container.flags |= static_cast<uint32_t>(OpenFlags::AudioV2);
            }
        }
        add_header_text(container.extended_header, options_.text);

        auto file = build_bink_container(container, frames);
        if (!file) {
            return std::unexpected(file.error());
        }

        return EncodedClip{
            std::move(*file),
            container.marker,
            container.width,
            container.height,
            static_cast<uint32_t>(frames.size()),
            std::move(warnings_)};
    }

    ClipEncodeOptions options_;
    std::unique_ptr<ClipSource> source_;
    ClipInfo clip_;
    RadFrameRate rate_;                       // of the output
    std::vector<uint32_t> included_;          // input frames that /Include leaves
    std::vector<size_t> shown_;               // the included frame of every output frame
    std::vector<uint8_t> listed_key_frames_;  // by input frame
    bool has_alpha_{false};
    uint32_t nits_{0};

    std::optional<FrameConverter> converter_;
    size_t converted_{0};  // included frames so far
    VideoFrameView view_;  // of the last one

    ClipSound sound_;
    std::vector<uint8_t> extended_header_;
    std::vector<std::string> warnings_;
    std::set<uint32_t> warned_;
};

}  // namespace

Expected<EncodedClip> encode_clip(const std::string& input, ClipEncodeOptions options) {
    return ClipEncoder(std::move(options)).encode(input);
}

}  // namespace bink2

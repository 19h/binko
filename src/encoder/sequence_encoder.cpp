#include "bink2/container/sequence_encoder.hpp"

#include "encoder/frame_queue.hpp"
#include "core/parallel_grid.hpp"

#include <algorithm>
#include <utility>

namespace bink2 {

namespace {

constexpr double kAnalysisQuality = 0.2;

// Whether it is worth to have the frames of a pass read by another thread.
bool reads_ahead(uint32_t wanted_threads, uint32_t width, uint32_t height) {
    return threads_for(wanted_threads, size_t{(width + 31u) >> 5} * ((height + 31u) >> 5)) > 1;
}

// Without a plan, RAD weighs the frames by how much they change.
FrameQueue::Weigh frame_weigher(
    const RateBudgetConfig& config,
    const std::vector<uint8_t>& keys,
    bool hdr) {
    if (config.planned || config.key_bonus != 0) {
        return {};
    }

    return [&config,
            &keys,
            hdr](size_t index, const VideoFrameView& frame, const VideoFrameView* previous) {
        return source_complexity(
            frame,
            previous,
            keys[index] != 0,
            config.luma_width,
            config.luma_height,
            config.chroma_width,
            config.chroma_height,
            config.alpha,
            hdr);
    };
}

// The budget of a frame, which depends on the weight of this one and the next.
Expected<uint32_t> weighed_target(
    RateBudget& budget,
    FrameQueue& queue,
    size_t index,
    size_t frame_count) {
    for (size_t i = index; i < std::min(index + 2, frame_count); ++i) {
        const auto weight = queue.weight(i);
        if (!weight) {
            return std::unexpected(weight.error());
        }
        budget.set_weight(i, *weight);
    }

    return budget.target(index);
}

// Encodes for a quality threshold, unless it is 0, and within a budget, if any.
Expected<std::vector<ContainerFrame>> run_bink1_pass(
    const Bink1EncoderOptions& video,
    uint32_t width,
    uint32_t height,
    const std::vector<uint8_t>& keys,
    const FrameReader& read,
    double threshold,
    RateBudget* budget,
    FrameQueue::Weigh weigh) {
    const auto encoder = Bink1Encoder::create(video, width, height);
    if (!encoder) {
        return std::unexpected(encoder.error());
    }

    std::vector<ContainerFrame> frames;
    frames.reserve(keys.size());
    FrameQueue queue(
        read,
        keys.size(),
        std::move(weigh),
        reads_ahead(video.threads, width, height));

    for (size_t i = 0; i < keys.size(); ++i) {
        const auto view = queue.frame(i);
        if (!view) {
            return std::unexpected(view.error());
        }

        Bink1FrameParams params;
        params.keyframe = keys[i] != 0;
        params.quality_mode = threshold > 0.0;
        params.quality_threshold = threshold;
        if (budget != nullptr) {
            const auto target = weighed_target(*budget, queue, i, keys.size());
            if (!target) {
                return std::unexpected(target.error());
            }
            params.target_bytes = *target;
        }

        auto packet = encoder->encode_frame(*view, params);
        if (!packet) {
            return std::unexpected(packet.error());
        }
        if (budget != nullptr) {
            budget->complete(i, static_cast<uint32_t>(packet->size()));
        }

        ContainerFrame& added = frames.emplace_back();
        added.video_packet = std::move(*packet);
        added.keyframe = encoder->last_frame_keyframe();
    }

    return frames;
}

struct Pass {
    std::vector<ContainerFrame> frames;
    std::vector<uint32_t> payload_bytes;  // packet sizes without deblock masks
    std::vector<uint8_t> keyframes;       // including promoted frames

    std::vector<uint8_t> extended_header;
    bool constant_alpha{false};  // one alpha value in the whole clip
};

Expected<Pass> run_pass(
    const Bink2SequenceOptions& options,
    const Bink2EncoderOptions& video,
    uint32_t width,
    uint32_t height,
    size_t frame_count,
    const FrameReader& read,
    std::span<const uint32_t> targets,
    std::span<const uint8_t> planned_keys) {
    auto created = Bink2Encoder::create(video, width, height);
    if (!created) {
        return std::unexpected(created.error());
    }
    const Bink2Encoder encoder = std::move(*created);

    RateBudgetConfig config;
    config.bink2 = true;
    config.alpha = video.encode_alpha;
    config.luma_width = (width + 31u) & ~31u;
    config.luma_height = (height + 31u) & ~31u;
    config.chroma_width = config.luma_width >> 1;
    config.chroma_height = config.luma_height >> 1;
    config.fps_num = options.fps_num;
    config.fps_den = options.fps_den;
    config.key_bonus = key_rate_bonus(options.key_rate, options.fps_num, options.fps_den);
    config.planned = !planned_keys.empty();

    const std::vector<uint8_t> keys =
        schedule_keyframes(frame_count, options.keyframes, options.key_frame_every, planned_keys);
    std::vector<RateFrame> budget_frames(frame_count);
    for (size_t i = 0; i < frame_count; ++i) {
        RateFrame& f = budget_frames[i];
        f.target = i < targets.size() ? targets[i] : 0u;
        f.peak = i < options.peaks.size() ? options.peaks[i] : f.target;
        f.keyframe = keys[i] != 0;
    }

    RateBudget budget(config, std::move(budget_frames), options.audio);
    FrameQueue queue(
        read,
        frame_count,
        frame_weigher(config, keys, video.encode_hdr),
        reads_ahead(video.threads, width, height));
    Pass out;
    out.frames.reserve(frame_count);
    out.constant_alpha = video.encode_alpha && frame_count != 0;
    uint8_t alpha_value = 0;

    for (size_t i = 0; i < frame_count; ++i) {
        const auto view = queue.frame(i);
        if (!view) {
            return std::unexpected(view.error());
        }
        const auto target = weighed_target(budget, queue, i, frame_count);
        if (!target) {
            return std::unexpected(target.error());
        }

        Bink2FrameParams params;
        params.keyframe = keys[i] != 0;
        params.target_bytes = *target;
        auto packet = encoder.encode_frame(*view, params);
        if (!packet) {
            return std::unexpected(packet.error());
        }

        // The analysis pass never writes deblock masks.
        const bool analysis = (video.deb_flags & 0xC000u) == 0xC000u;
        const uint32_t payload = encoder.last_frame_counted_bytes();
        if (i == 0) {
            alpha_value = (*packet)[3];
        }
        out.constant_alpha = out.constant_alpha && encoder.last_frame_constant_alpha()
            && (*packet)[3] == alpha_value;

        budget.complete(i, analysis ? payload : static_cast<uint32_t>(packet->size()));
        out.payload_bytes.push_back(payload);
        out.keyframes.push_back(encoder.last_frame_keyframe() ? 1 : 0);

        ContainerFrame frame;
        frame.keyframe = encoder.last_frame_keyframe();
        frame.video_packet = std::move(*packet);
        out.frames.push_back(std::move(frame));
    }

    if (frame_count != 0) {
        out.extended_header = encoder.build_extended_header(out.constant_alpha);
    }

    return out;
}

}  // namespace

FrameReader read_from(std::vector<VideoFrameView> frames) {
    return [frames = std::move(frames)](size_t index) -> Expected<VideoFrameView> {
        return frames[index];
    };
}

Expected<std::vector<ContainerFrame>> encode_bink1_sequence(
    const Bink1SequenceOptions& options,
    uint32_t width,
    uint32_t height,
    size_t frame_count,
    const FrameReader& read) {
    const std::vector<uint8_t> keys =
        schedule_keyframes(frame_count, options.keyframes, options.key_frame_every);
    const auto run = [&](double threshold, RateBudget* budget, FrameQueue::Weigh weigh = {}) {
        return run_bink1_pass(
            options.video,
            width,
            height,
            keys,
            read,
            threshold,
            budget,
            std::move(weigh));
    };

    std::vector<uint32_t> targets = options.targets;
    std::vector<uint32_t> peaks = options.peaks;
    targets.resize(frame_count, targets.empty() ? 0u : targets.back());
    for (size_t i = peaks.size(); i < frame_count; ++i) {
        peaks.push_back(targets[i]);
    }

    const auto whole_blocks = [](uint32_t size) {
        return (size + 7u) & ~7u;
    };

    RateBudgetConfig config;
    config.bink2 = false;
    config.alternate_targets = options.video.marker == marker::kBink1k;
    config.alpha = options.video.encode_alpha;
    config.luma_width = whole_blocks(width);
    config.luma_height = whole_blocks(height);
    config.chroma_width = whole_blocks((width + 1u) / 2u);
    config.chroma_height = whole_blocks((height + 1u) / 2u);
    config.fps_num = options.fps_num;
    config.fps_den = options.fps_den;
    config.key_bonus = key_rate_bonus(options.key_rate, options.fps_num, options.fps_den);

    std::vector<RateFrame> frames;
    frames.reserve(frame_count);
    for (size_t i = 0; i < frame_count; ++i) {
        frames.push_back({targets[i], peaks[i], keys[i] != 0, 0});
    }

    // A quality of 0.000001 or less means none, but still a single pass.
    const double quality = options.video.quality_override;
    const double threshold = bink1_quality_threshold(quality);
    if (threshold > 0.0 && options.key_rate == 0) {
        return run(threshold, nullptr);
    }
    if (quality > 0.0 || options.key_rate != 0 || !options.two_pass) {
        RateBudget budget(config, std::move(frames), options.audio);

        return run(threshold, &budget, frame_weigher(config, keys, false));
    }

    // The analysis pass is a plain encode at a fixed quality.
    const auto analysed = run(bink1_quality_threshold(kAnalysisQuality), nullptr);
    if (!analysed) {
        return analysed;
    }
    if (options.before_final_pass) {
        options.before_final_pass();
    }

    std::vector<uint32_t> sizes;
    sizes.reserve(frame_count);
    for (const ContainerFrame& f : *analysed) {
        sizes.push_back(static_cast<uint32_t>(f.video_packet.size()));
    }
    const std::vector<uint32_t> planned =
        plan_two_pass_targets(sizes, targets, peaks, options.analysis_audio_bytes);
    for (size_t i = 0; i < frame_count; ++i) {
        frames[i].target = planned[i];
    }

    config.planned = true;
    RateBudget budget(config, std::move(frames), options.audio);

    return run(0.0, &budget);
}

Expected<Bink2Sequence> encode_bink2_sequence(
    const Bink2SequenceOptions& options,
    uint32_t width,
    uint32_t height,
    size_t frame_count,
    const FrameReader& read) {
    std::vector<uint32_t> targets = options.targets;
    targets.resize(frame_count, targets.empty() ? 0u : targets.back());
    std::vector<uint8_t> planned_keys;
    Bink2EncoderOptions video = options.video;

    if (options.two_pass && options.video.quality_override <= 0.0 && options.key_rate == 0
        && frame_count != 0) {
        Bink2EncoderOptions analysis = options.video;
        analysis.quality_override = kAnalysisQuality;
        analysis.deb_flags = 0xC000u;

        auto first = run_pass(options, analysis, width, height, frame_count, read, targets, {});
        if (!first) {
            return std::unexpected(first.error());
        }
        if (options.before_final_pass) {
            options.before_final_pass();
        }
        if (options.after_analysis) {
            options.after_analysis(video);
        }

        targets = plan_two_pass_targets(
            first->payload_bytes,
            targets,
            options.peaks,
            options.analysis_audio_bytes);
        planned_keys = std::move(first->keyframes);
        if (first->constant_alpha) {
            video.encode_alpha = false;
        }
    }

    auto last = run_pass(options, video, width, height, frame_count, read, targets, planned_keys);
    if (!last) {
        return std::unexpected(last.error());
    }

    return Bink2Sequence{
        std::move(last->frames),
        std::move(last->extended_header),
        video.encode_alpha && !last->constant_alpha};
}

}  // namespace bink2

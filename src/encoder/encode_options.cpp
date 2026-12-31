#include "bink2/encoder/encode_options.hpp"

#include "bink2/encoder/clip_source.hpp"
#include "bink2/formats/image_reader.hpp"
#include "bink2/audio/sound_mixer.hpp"
#include "bink2/audio/sound_source.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <set>
#include <string_view>
#include <utility>
#include <vector>

namespace bink2 {
namespace {

constexpr const char* kHelp =
    "Codec/profile:\n"
    "  --bink1                 Encode Bink 1 (BIKk)\n"
    "  --bink2                 Encode Bink 2 (KB2n), the default\n"
    "  --bink1-old             RAD /Bink1Old (BIKi)\n"
    "  --bink1-marker <k|i|f|g|h>  Bink 1 container/profile marker\n"
    "  --v <n>                 RAD /V codec version number\n"
    "  --slices <2|3|4|8>      Bink 2 slice count (default 4)\n"
    "  --no-deblock | --no-deblock-up-down | --no-deblock-left-right\n"
    "  --no-vaq | --light-vaq | --heavy-vaq   VAQ/deblock controls\n"
    "  --bink2-hdr             RAD /Bink2HDR (Bink 2 HDR profile)\n"
    "  --nits <n>              RAD /Nits peak-light value (default: measured for EXR)\n"
    "  --force-rec709-input    RAD /ForceRec709Input HDR colorspace\n"
    "Video quality/rate:\n"
    "  --quality-value <q>     RAD /DataRateByQuality factor 0.001..1.0\n"
    "  --data-rate <n>         RAD /D data rate in bytes per second (0=auto)\n"
    "  --data-rate-long <n>    RAD /DataRate in bytes per second (0=auto)\n"
    "  --data-rate-percent <n> RAD /DataRateByPercent percentage\n"
    "  --data-rate-automatic   RAD /DataRateAutomatic\n"
    "  --peak-rate <n>         RAD /PeakDataRate in bytes per second\n"
    "  --peak-mult <n>         RAD /PeakDataRateMult (default 3)\n"
    "  --key-rate <n>          RAD /KeyRate extra bytes/sec on key frames\n"
    "  --key-frame-every <n>   RAD /KeyFrameEvery interval\n"
    "  --key-frames <spec>     RAD /KeyFrames frame list/step\n"
    "  --include <spec>        RAD /Include frame list\n"
    "Video geometry/color filters:\n"
    "  --force-frame-rate <r>  RAD /ForceFrameRate output rate override. Negative numbers are\n"
    "                          milliseconds per frame or, below -1500, hundredths of them\n"
    "  --adjust-frame-rate <r> RAD /AdjustFrameRate drop/duplicate frames\n"
    "  --crop x,y,w,h          RAD /Crop window (0 w/h = full frame)\n"
    "  --scale w,h             RAD /Scale (Catmull-Rom/Mitchell resample). 0 keeps the shape,\n"
    "                          -1 is the size of the input, -n is n times the current size\n"
    "  --point-scale w,h       RAD /PointScale (nearest-neighbour)\n"
    "  --point-sample          Make existing --scale operations point sampled\n"
    "  --pad w,h               RAD /Pad center on black frame\n"
    "  --flip-h | --flip-v     Mirror horizontally/vertically\n"
    "  --rotate-left | --rotate-right  Quarter-turn geometry\n"
    "  --gamma x               RAD /Gamma sRGB-domain power\n"
    "  --black-clamp x         RAD /BlackClamp [0,1]\n"
    "  --contrast x            RAD /Contrast [0,0.5]\n"
    "  --brightness x[,y]      RAD /Brightness (constant or fade)\n"
    "  --saturation x          RAD /Saturation (1=unchanged)\n"
    "  --smooth <pct>          RAD /Smooth percentage\n"
    "  --denoise [s][,r]       RAD /Denoise (strength 0..1, radius 1..8)\n"
    "  --temporal-denoise [s]  RAD /TemporalDenoise strength 0..1\n"
    "  --deinterlace <mode>    RAD /Deinterlace (bit3 = blend)\n"
    "Alpha/metadata:\n"
    "  --alpha [raw]           Use input alpha, or read raw alpha planes\n"
    "  --alpha-raw <file>      Raw alpha planes (w*h bytes/frame)\n"
    "  --alpha-premul-in       RAD /AlphaPremulIn (input is premultiplied)\n"
    "  --alpha-premul-out      RAD /AlphaPremulOut (output is premultiplied)\n"
    "  --no-alpha-weight       RAD /NoAlphaWeight (disable alpha weighting)\n"
    "  --no-alpha-warn         RAD /NoAlphaWarn\n"
    "  --text <string>         RAD /Text metadata string after header\n"
    "Audio:\n"
    "  --mix <sound|->         RAD BinkMix: put this sound into a Bink file, or remove a track.\n"
    "                          The pictures stay; only sound options and --force-frame-rate "
    "apply.\n"
    "                          The input can be <file>|<offset>, a Bink file inside of another "
    "file\n"
    "  --audio <sound>         Encode with this sound instead of that of the input. As for --mix,\n"
    "                          any input with sound or, with the options below, a raw file\n"
    "  --sound-compress n      RAD /SoundCompress level 0..99 (default 4), with --mix up to 199\n"
    "  --bink-audio-v1         RAD /BinkAudio1Deprecated (RDFT v1 audio, KB2j)\n"
    "  --bink-audio-11         RAD /BinkAudio11Deprecated (DCT v1 audio, KB2j)\n"
    "  --bink-audio-2          RAD /BinkAudio2\n"
    "  --no-audio              Drop input sound (RAD /NoSound)\n"
    "  --track-id <n>          RAD /TrackID (default 0)\n"
    "  --input-track <n>       RAD /InputTrack\n"
    "  --output-rate <n>       RAD /OutputSndRate resample\n"
    "  --audio-start-offset <ms>  RAD /AudioStartOffset (drop/insert)\n"
    "  --normalize-peak [dB]   RAD /NormalizePeak (default 1 dB)\n"
    "  --normalize-loudness [LUFS]  RAD /NormalizeLoudness (default 16)\n"
    "  --loop                  RAD /Loop wrap audio source (of --mix or --audio)\n"
    "  --start-frame <n>       RAD /StartFrame at which it starts (negative: milliseconds)\n"
    "  --input-force-type <1..4>  RAD raw audio (1=u8 mono,2=u8 st,3=s16 mo,4=s16 st)\n"
    "  --input-force-rate <hz> RAD raw input sample rate\n"
    "  --input-skip <bytes>    RAD raw input skip\n"
    "Misc:\n"
    "  --raw-rad <file>        Y/Cr/Cb planes that replace the input's pictures\n"
    "  --cpus <n>              RAD /CPUs, the number of threads (default: one per processor).\n"
    "                          The file only depends on it for damaged Bink input, and for BIKf,\n"
    "                          BIKg and BIKh input: RAD reads its colors correctly with 1\n"
    "  --help | -h             Show this help\n";

enum class Value {
    kNone,
    kOptional,
    kRequired
};

// An option that is passed on to a switch class under RAD's name.
struct SwitchOption {
    std::string_view option;
    const char* rad_name;
    Value value;
};

constexpr SwitchOption kCodecOptions[] = {
    {"--v", "V", Value::kRequired},
    {"--slices", "Slices", Value::kRequired},
    {"--bink1", "Bink1", Value::kNone},
    {"--bink1-old", "Bink1Old", Value::kNone},
    {"--bink2", "Bink2", Value::kNone},
    {"--bink2-hdr", "Bink2HDR", Value::kNone},
    {"--bink-audio-v1", "BinkAudio1Deprecated", Value::kNone},
    {"--bink-audio-11", "BinkAudio11Deprecated", Value::kNone},
    {"--bink-audio-2", "BinkAudio2", Value::kNone},
    {"--no-vaq", "NoVAQ", Value::kNone},
    {"--light-vaq", "LightVAQ", Value::kNone},
    {"--heavy-vaq", "HeavyVAQ", Value::kNone},
    {"--no-deblock", "NoDeblock", Value::kNone},
    {"--no-deblock-up-down", "NoDeblockUpDown", Value::kNone},
    {"--no-deblock-left-right", "NoDeblockLeftRight", Value::kNone},
};

constexpr SwitchOption kRateOptions[] = {
    {"--data-rate", "D", Value::kOptional},
    {"--data-rate-long", "DataRate", Value::kOptional},
    {"--data-rate-percent", "DataRateByPercent", Value::kOptional},
    {"--data-rate-automatic", "DataRateAutomatic", Value::kOptional},
    {"--peak-rate", "PeakDataRate", Value::kOptional},
    {"--peak-mult", "PeakDataRateMult", Value::kOptional},
    {"--m", "M", Value::kOptional},
    {"--key-frames", "KeyFrames", Value::kOptional},
    {"--keyframes", "KeyFrames", Value::kOptional},
};

// Without a value, these can still have a frame list.
constexpr SwitchOption kFilterOptions[] = {
    {"--crop", "Crop", Value::kRequired},
    {"--crop-window", "Crop", Value::kRequired},
    {"--crop-x", "X", Value::kRequired},
    {"--x", "X", Value::kRequired},
    {"--crop-y", "Y", Value::kRequired},
    {"--y", "Y", Value::kRequired},
    {"--crop-w", "W", Value::kRequired},
    {"--w", "W", Value::kRequired},
    {"--crop-h", "H", Value::kRequired},
    {"--h", "H", Value::kRequired},
    {"--scale", "Scale", Value::kRequired},
    {"--point-scale", "PointScale", Value::kRequired},
    {"--pad", "Pad", Value::kRequired},
    {"--flip-h", "FlipH", Value::kNone},
    {"--flip-v", "FlipV", Value::kNone},
    {"--rotate-left", "RotateLeft", Value::kNone},
    {"--rotate-right", "RotateRight", Value::kNone},
    {"--smooth", "Smooth", Value::kRequired},
    {"--denoise", "Denoise", Value::kOptional},
    {"--temporal-denoise", "TemporalDenoise", Value::kOptional},
    {"--deinterlace", "Deinterlace", Value::kRequired},
    {"--gamma", "Gamma", Value::kRequired},
    {"--black-clamp", "BlackClamp", Value::kRequired},
    {"--contrast", "Contrast", Value::kRequired},
    {"--brightness", "Brightness", Value::kRequired},
    {"--saturation", "Saturation", Value::kRequired},
};

constexpr std::string_view kMixOptions[] = {
    "--mix",
    "--sound-compress",
    "--track-id",
    "--input-track",
    "--output-rate",
    "--start-frame",
    "--loop",
    "--audio-start-offset",
    "--normalize-peak",
    "--normalize-loudness",
    "--input-force-type",
    "--input-force-rate",
    "--input-skip",
    "--force-frame-rate",
    "--force-rate",
    "--cpus"};

constexpr std::pair<std::string_view, std::string_view> kOtherNames[] = {
    {"--include-frames", "--include"},
    {"--force-rate", "--force-frame-rate"},
    {"--adjust-rate", "--adjust-frame-rate"}};

template<size_t N>
const SwitchOption* find_option(const SwitchOption (&options)[N], std::string_view name) {
    const auto* const found =
        std::find_if(std::begin(options), std::end(options), [&](const SwitchOption& o) {
            return o.option == name;
        });

    return found != std::end(options) ? found : nullptr;
}

// RAD reads only the number of some switches; a frame list after it is ignored.
std::string_view without_frame_list(std::string_view text) {
    return text.substr(0, text.find('('));
}

class Parser {
public:
    explicit Parser(std::span<const std::string> arguments)
        : arguments_(arguments) {
    }

    Expected<ParsedEncodeOptions> parse() {
        while (at_ < arguments_.size()) {
            const std::string& option = arguments_[at_++];

            if (option == "--help" || option == "-h") {
                parsed_.wants_help = true;
                return std::move(parsed_);
            }
            if (!check_first(option) || !add(option)) {
                return std::unexpected(std::move(error_));
            }

            const bool is_for_mix =
                std::find(std::begin(kMixOptions), std::end(kMixOptions), option)
                != std::end(kMixOptions);
            if (!is_for_mix && not_for_mix_.empty()) {
                not_for_mix_ = option;
            }
        }

        if (parsed_.is_mix && !not_for_mix_.empty()) {
            (void)fail(not_for_mix_ + " does not apply to --mix.");
            return std::unexpected(std::move(error_));
        }
        if (!use_level()) {
            return std::unexpected(std::move(error_));
        }

        if (parsed_.is_mix) {
            options_.force_rate = mix_rate_;
        }
        options_.codec = codec_.choice();
        if (options_.codec.bink1 && bink1_marker_ != 0) {
            options_.codec.marker = bink1_marker_;
        }

        if (!read_files()) {
            return std::unexpected(std::move(error_));
        }

        return std::move(parsed_);
    }

private:
    bool fail(std::string message, ErrorCode code = ErrorCode::InvalidArgument) {
        error_ = {code, std::move(message)};

        return false;
    }

    [[nodiscard]] bool has_value() const {
        return at_ < arguments_.size();
    }

    [[nodiscard]] bool has_optional_value() const {
        return has_value() && !arguments_[at_].starts_with("--");
    }

    std::string take_optional() {
        return has_optional_value() ? arguments_[at_++] : std::string();
    }

    // RAD takes a second one only of the switches with frame lists: data rates, peaks, key
    // frames and filters.
    bool check_first(std::string_view option) {
        if (find_option(kRateOptions, option) != nullptr
            || find_option(kFilterOptions, option) != nullptr) {
            return true;
        }

        for (const auto& [other, name] : kOtherNames) {
            if (option == other) {
                option = name;
            }
        }

        return seen_.insert(option).second || fail(std::string(option) + " is given twice.");
    }

    bool add(const std::string& option) {
        if (const auto* const codec = find_option(kCodecOptions, option)) {
            if (codec->value == Value::kRequired && !has_value()) {
                return fail(option + " needs a value.");
            }

            return codec_.add(
                       codec->rad_name,
                       codec->value == Value::kRequired ? arguments_[at_++] : "")
                || fail("Invalid version or slice count.");
        }
        if (const auto* const rate = find_option(kRateOptions, option)) {
            return options_.rates.add(rate->rad_name, take_optional())
                || fail("Invalid data rate, percentage, peak or frame list.");
        }
        if (const auto* const filter = find_option(kFilterOptions, option)) {
            const bool takes = filter->value == Value::kNone
                ? has_value() && arguments_[at_].starts_with("(")
                : has_optional_value();

            if (!takes && filter->value == Value::kRequired) {
                return fail(option + " needs a value.");
            }

            return options_.filters.add(filter->rad_name, takes ? arguments_[at_++] : "")
                || fail("Invalid filter value or frame list.");
        }
        if (option == "--normalize-peak") {
            return add_normalize(SoundNormalize::kPeak, 1.0f);
        }
        if (option == "--normalize-loudness") {
            return add_normalize(SoundNormalize::kLoudness, 16.0f);
        }
        if (option == "--alpha") {
            if (has_value() && !arguments_[at_].starts_with("-")) {
                raw_alpha_ = arguments_[at_++];
            } else {
                options_.use_alpha = true;
            }

            return true;
        }

        return add_flag(option) || add_value(option);
    }

    bool add_flag(const std::string& option) {
        if (option == "--force-rec709-input") {
            options_.force_rec709 = true;
        } else if (option == "--no-alpha-warn") {
            // RAD's question about HDR and alpha; nothing asks here
        } else if (option == "--no-alpha") {
            options_.use_alpha = false, raw_alpha_.clear();
        } else if (option == "--alpha-premul-in") {
            options_.alpha.premul_in = true;
        } else if (option == "--alpha-premul-out") {
            options_.alpha.premul_out = true;
        } else if (option == "--no-alpha-weight") {
            options_.alpha.no_alpha_weight = true;
        } else if (option == "--no-audio") {
            options_.use_sound = false;
        } else if (option == "--loop") {
            options_.sound.loop = true;
        } else if (option == "--point-sample") {
            options_.filters.use_point_sampling();
        } else {
            return false;
        }

        return true;
    }

    bool add_normalize(SoundNormalize kind, float default_level) {
        const std::string text = take_optional();
        size_t end = 0;
        const auto level = read_rad_fraction(text, end);

        if (!text.empty() && !level) {
            return fail("Invalid normalize value.");
        }
        // Loudness wins when both are given.
        if (kind == SoundNormalize::kPeak
            && options_.sound.normalize == SoundNormalize::kLoudness) {
            return true;
        }

        options_.sound.normalize = kind;
        options_.sound.normalize_level = level ? level->value() : default_level;

        return true;
    }

    bool add_value(const std::string& option) {
        static constexpr std::string_view kNames[] = {
            "--quality-value",
            "--audio",
            "--sound-compress",
            "--text",
            "--track-id",
            "--cpus",
            "--nits",
            "--key-rate",
            "--alpha-raw",
            "--raw-rad",
            "--bink1-marker",
            "--audio-start-offset",
            "--output-rate",
            "--input-track",
            "--input-force-type",
            "--input-force-rate",
            "--input-skip",
            "--key-frame-every",
            "--include",
            "--mix",
            "--start-frame",
            "--include-frames",
            "--force-frame-rate",
            "--force-rate",
            "--adjust-frame-rate",
            "--adjust-rate"};

        if (std::find(std::begin(kNames), std::end(kNames), option) == std::end(kNames)) {
            return fail("Unknown option: " + option);
        }
        if (!has_value()) {
            return fail(option + " needs a value.");
        }

        const std::string& value = arguments_[at_++];

        if (option == "--audio") {
            extra_sound_ = value;
        } else if (option == "--mix") {
            extra_sound_ = value, parsed_.is_mix = true;
        } else if (option == "--alpha-raw") {
            raw_alpha_ = value;
        } else if (option == "--raw-rad") {
            raw_planes_ = value;
        } else if (option == "--cpus") {
            return read_integer(value, options_.threads);
        } else if (option == "--text") {
            options_.text = value, parsed_.text_is_command_line = value == "-";
        } else if (option == "--track-id") {
            return read_integer(value, options_.sound.track_id);
        } else if (option == "--nits") {
            return read_integer(value, options_.nits);
        } else if (option == "--key-rate") {
            return read_integer(without_frame_list(value), options_.key_rate);
        } else if (option == "--input-track") {
            return read_integer(value, options_.sound.input_track);
        } else if (option == "--input-force-type") {
            return read_integer(value, force_type_.emplace());
        } else if (option == "--input-force-rate") {
            return read_integer(value, force_rate_.emplace());
        } else if (option == "--input-skip") {
            return read_integer(value, skip_.emplace());
        } else if (option == "--output-rate") {
            return read_integer(value, options_.sound.rate);
        } else if (option == "--key-frame-every") {
            return read_integer(without_frame_list(value), options_.key_frame_every);
        } else if (option == "--sound-compress") {
            level_ = parse_rad_integer(value);
            if (!level_) {
                return fail("Invalid sound compress level.");
            }
        } else if (option == "--start-frame") {
            const auto start = parse_rad_integer(value);

            if (!start) {
                return fail("Invalid start frame.");
            }

            options_.sound.start_frame = *start;
        } else if (option == "--quality-value") {
            const auto quality = parse_rad_fraction(without_frame_list(value));

            if (!quality) {
                return fail("Invalid quality value.");
            }

            // RAD takes the numerator for unsigned, so negative values are huge ones.
            options_.quality = static_cast<float>(static_cast<uint32_t>(quality->num))
                / static_cast<float>(quality->den);
        } else if (option == "--audio-start-offset") {
            size_t end = 0;
            const auto offset = read_rad_fraction(value, end);

            if (!offset) {
                return fail("Invalid audio start offset.");
            }

            options_.sound.start_offset_ms = offset->value();
        } else if (option == "--include" || option == "--include-frames") {
            const auto list = FrameList::parse(value);

            if (!list) {
                return fail("Invalid include list.");
            }

            options_.include = *list;
        } else if (option == "--bink1-marker") {
            return read_marker(value);
        } else {
            const auto rate = parse_rad_fraction(without_frame_list(value));

            if (!rate) {
                return fail("Invalid frame rate.");
            }

            const bool is_forced = option.starts_with("--force");
            (is_forced ? options_.force_rate : options_.adjust_rate) = rad_frame_rate(*rate);
            if (is_forced) {
                mix_rate_ = {static_cast<uint32_t>(rate->num), rate->den};
            }
        }

        return true;
    }

    bool read_integer(std::string_view text, uint32_t& out) {
        const auto value = parse_rad_integer(text);

        if (!value) {
            return fail("Invalid number: " + std::string(text));
        }

        out = static_cast<uint32_t>(*value);

        return true;
    }

    bool read_marker(const std::string& text) {
        static constexpr std::pair<char, uint32_t> kMarkers[] = {
            {'k', marker::kBink1k},
            {'i', marker::kBink1i},
            {'f', marker::kBink1f},
            {'g', marker::kBink1g},
            {'h', marker::kBink1h}};
        const bool is_letter = text.size() == 1
            || (text.size() == 4 && (text.starts_with("BIK") || text.starts_with("bik")));

        for (const auto& [letter, value] : kMarkers) {
            if (!is_letter || text.back() != letter) {
                continue;
            }

            bink1_marker_ = value;

            return true;
        }

        return fail("Invalid Bink 1 marker: " + text);
    }

    bool read(const std::string& path, std::vector<uint8_t>& out) {
        out = read_whole_file(path);

        return !out.empty() || fail("Cannot read " + path, ErrorCode::IOError);
    }

    // The BinkMix command knows more levels: 100 and more are for the old codec.
    bool use_level() {
        if (!level_) {
            return true;
        }
        if (*level_ < -1 || *level_ > (parsed_.is_mix ? 199 : 99)) {
            return fail(
                parsed_.is_mix ? "Invalid sound compress level (-1..199)."
                               : "Invalid sound compress level (-1..99).");
        }

        options_.sound.level = static_cast<uint32_t>(*level_);
        if (!parsed_.is_mix && *level_ < 0) {
            options_.use_sound = false, options_.sound.level = 0;
        }

        return true;
    }

    bool read_files() {
        if (!raw_planes_.empty() && !read(raw_planes_, options_.raw_planes)) {
            return false;
        }
        if (!raw_alpha_.empty() && !read(raw_alpha_, options_.raw_alpha)) {
            return false;
        }

        if (parsed_.is_mix && extra_sound_ == "-") {
            return true;
        }
        if (!extra_sound_.empty()) {
            return read_sound();
        }

        for (const char* const option :
             {"--input-force-type",
              "--input-force-rate",
              "--input-skip",
              "--loop",
              "--start-frame"}) {
            if (seen_.contains(option)) {
                return fail(std::string(option) + " is for a sound file (--audio or --mix).");
            }
        }

        return true;
    }

    bool read_sound() {
        const uint32_t type = force_type_.value_or(0);
        const uint32_t rate = force_rate_.value_or(0);

        if (type >= 1 && type <= 5 && rate != 0) {
            std::vector<uint8_t> file;

            if (!read(extra_sound_, file)) {
                return false;
            }

            auto sound = read_raw_sound(file, type, rate, skip_.value_or(0));

            if (!sound) {
                return fail_sound(sound.error());
            }

            options_.extra_sound = std::move(*sound);

            return true;
        }

        auto sound = open_sound(extra_sound_, options_.sound.input_track);

        if (!sound) {
            return fail_sound(sound.error());
        }
        options_.extra_sound = std::move(*sound);

        return true;
    }

    // The options are fine when the sound is not.
    bool fail_sound(const Error& error) {
        const bool names_file = error.message.starts_with(extra_sound_);

        return fail(
            names_file ? error.message : extra_sound_ + ": " + error.message,
            error.code == ErrorCode::InvalidArgument ? ErrorCode::IOError : error.code);
    }

    std::span<const std::string> arguments_;
    size_t at_{0};
    std::set<std::string_view> seen_;
    ParsedEncodeOptions parsed_;
    ClipEncodeOptions& options_{parsed_.options};
    Error error_;
    CodecSwitches codec_;
    uint32_t bink1_marker_{0};
    std::string extra_sound_, raw_planes_, raw_alpha_;
    std::string not_for_mix_;  // the first option that --mix has no use for
    RadFrameRate mix_rate_;    // --force-frame-rate as BinkMix takes it
    std::optional<int32_t> level_;
    std::optional<uint32_t> force_type_, force_rate_, skip_;  // for raw sound
};

// Windows' atol(): spaces, a sign and digits, limited to 32 bits. Ignores what follows.
int32_t leading_number(std::string_view text) noexcept {
    size_t at = 0;

    while (at < text.size() && (text[at] == ' ' || (text[at] >= '\t' && text[at] <= '\r'))) {
        ++at;
    }

    const bool is_negative = at < text.size() && text[at] == '-';
    if (at < text.size() && (text[at] == '-' || text[at] == '+')) {
        ++at;
    }

    int64_t value = 0;
    for (; at < text.size() && text[at] >= '0' && text[at] <= '9'; ++at) {
        value = std::min<int64_t>(value * 10 + (text[at] - '0'), int64_t{INT32_MAX} + 1);
    }

    return static_cast<int32_t>(is_negative ? -value : std::min<int64_t>(value, INT32_MAX));
}

}  // namespace

Expected<ParsedEncodeOptions> parse_encode_options(std::span<const std::string> arguments) {
    return Parser(arguments).parse();
}

Expected<EncodedClip> encode_with_options(const std::string& input, ParsedEncodeOptions parsed) {
    if (!parsed.is_mix) {
        return encode_clip(input, std::move(parsed.options));
    }

    std::vector<uint8_t> file = read_whole_file(input);
    size_t begin = 0;

    // RAD finds a Bink file inside of another one with <file>|<offset>.
    if (const size_t bar = input.find('|'); file.empty() && bar != std::string::npos) {
        file = read_whole_file(input.substr(0, bar));
        begin = std::min<size_t>(
            static_cast<uint32_t>(leading_number(std::string_view(input).substr(bar + 1))),
            file.size());
    }

    if (file.empty()) {
        return std::unexpected(Error{ErrorCode::IOError, "Cannot read " + input});
    }

    return mix_sound(
        std::span(file).subspan(begin),
        parsed.options.extra_sound,
        {parsed.options.sound, parsed.options.force_rate});
}

const char* encode_options_help() noexcept {
    return kHelp;
}

}  // namespace bink2

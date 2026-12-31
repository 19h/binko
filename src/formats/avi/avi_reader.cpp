// RAD reads AVI files through Media Foundation, and the rules here are those of Wine 10, whose
// Media Foundation uses GStreamer. It gets the lengths from the chunks and ignores those in the
// headers.
#include "bink2/formats/avi_reader.hpp"

#include "formats/avi/demuxer.hpp"
#include "bink2/video/input_normalize.hpp"
#include "formats/common/media_time.hpp"

#include <algorithm>
#include <cstdlib>
#include <numeric>
#include <string_view>
#include <utility>

namespace bink2 {
namespace {

constexpr uint32_t kMaxSide = 32767;
constexpr uint32_t kMaxChannels = 8;
constexpr size_t kPaletteBytes = 1024;

uint32_t le32(const std::vector<uint8_t>& b, size_t at) noexcept {
    return static_cast<uint32_t>(b[at] | (b[at + 1] << 8) | (b[at + 2] << 16))
        | (static_cast<uint32_t>(b[at + 3]) << 24);
}

constexpr uint32_t padded(uint32_t bytes) noexcept {
    return (bytes + 3u) & ~3u;
}

// Whether a list of codes with 4 letters has this one.
bool has_code(std::string_view codes, std::string_view code) noexcept {
    for (size_t at = 0; at < codes.size(); at += 4) {
        if (codes.substr(at, 4) == code) {
            return true;
        }
    }

    return false;
}

// The video formats that GStreamer hands to a decoder.
constexpr std::string_view kCompressed =
    "MJPGmJPGAVRnIJPGijpgDMB1dmb1ACDVQIVGJPEGjpegPIXLVIXLvixlCJPGSLMJJPGLLOCOSP53SP54SP55SP56SP57SP"
    "58ZMBVHFYU"
    "FFVHMPEGMPGImpg1MPG1PIM1MPG2mpg2PIM2DVR "
    "LMP2H263h263i263U263viv1T263L263M263m263VDOWVIVOx263I263VX1KX264"
    "x264H264h264avc1AVC1X265x265H265h265hvc1HVC1hevcHEVChev1HEV1VSSHL264SEDGM4CCDIV3div3DVX3dvx3DI"
    "V4div4DIV5"
    "div5DIV6div6MPG3mpg3col0COL0col1COL1AP41divxDIVXBLZ0DX50MPG4MP41mp41mp42MP42mp43MP43MP4SM4S2FM"
    "P4UMP4FFDS"
    "3IV13IV2XVIDxvidEM4AEPVHFVFWINMCDIGIDM2KDCODMVXMPM4VSMP4DXGMVIDMM4T3GEOXMP4Vmp4vRMP43ivd3IVDCF"
    "HDDVSDdvsd"
    "dvc dv25CDVCcdvcDV50dv50MSS1MSS2WMV1WMV2WMV3WMVAWVC1cvidCVIDMSVCmsvcCRAMcramWHAMwhamRLE "
    "mrleAASCXxanRT21"
    "rt21IV31IV32iv31iv32IV41iv41IV50MSZHZLIBCLJRcljrCYUVcyuvDUCKPVEZTM20VP30vp30VP31vp31VP3 "
    "ULTIultiTSCCtscc"
    "TSC2tsc2CSCDVCR1VCR2ASV1ASV2MPNGmpngPNG png "
    "FLV1VMncdracrpzaazprRPZAFFV1KMVCvp50VP50vp60VP60vp61VP61Vp62"
    "VP62VP6Fvp6fFLV4vp70VP70VP80LM20THEOtheoFPS1DXSBDXSALAGSM101M102";

}  // namespace

AviFile::Format AviFile::format_of(uint32_t code, uint32_t bits) noexcept {
    char letters[4];
    for (int i = 0; i < 4; ++i) {
        letters[i] = static_cast<char>(code >> (8 * i));
    }

    const std::string_view name(letters, 4);

    if (code == 0 || has_code("DIB RGB RAW ", name)) {
        switch (bits) {
            case 0:
            case 8:
                return Format::kPalette;
            case 24:
                return Format::kBgr;
            case 32:
                return Format::kBgra;
            default:
                return Format::kUnknown;
        }
    }
    if (code == 1 || code == 2) {
        return Format::kRunLengths;
    }
    if (has_code("I420i420IYUV", name)) {
        return Format::kI420;
    }
    if (has_code("YV12yv12", name)) {
        return Format::kYv12;
    }
    if (has_code("YUY2yuy2YUNVYUYV", name)) {
        return Format::kYuy2;
    }
    if (has_code("UYVY2vuyHDYC", name)) {
        return Format::kUyvy;
    }
    if (has_code("GREYY800Y8  YVU9r210v210", name)) {
        return Format::kOther;  // Wine doesn't know them.
    }

    // The last three are MPEG 1 and 2, and a second code of JPEG.
    const bool is_compressed = has_code(kCompressed, name) || code == 0x10000001
        || code == 0x10000002 || code == 0xFFFF0004;

    return is_compressed ? Format::kOther : Format::kUnknown;
}

Expected<AviFile> AviFile::parse(std::vector<uint8_t> bytes, bool needs_pictures) {
    const auto fail = [](std::string message) {
        return std::unexpected(Error{ErrorCode::UnsupportedFeature, std::move(message)});
    };

    AviFile avi;
    avi.file_ = std::move(bytes);
    auto streams = read_avi_streams(avi.file_);
    if (!streams) {
        return std::unexpected(streams.error());
    }

    const AviStream* video = nullptr;
    const AviStream* audio = nullptr;
    uint64_t length = 0;

    for (const AviStream& s : *streams) {
        if (s.chunks.empty()) {
            continue;  // GStreamer removes the stream.
        }
        if (s.kind == AviStream::Kind::kVideo) {
            const auto width = static_cast<int32_t>(le32(s.format, 4));
            const auto height = static_cast<int32_t>(le32(s.format, 8));
            const uint32_t code = le32(s.format, 16);
            const Format format = format_of(code != 0 ? code : s.handler, le32(s.format, 12) >> 16);

            if (format == Format::kUnknown) {
                continue;
            }
            if (format == Format::kOther || (format == Format::kRunLengths && needs_pictures)) {
                return fail(
                    "Only uncompressed AVI files are supported: I420, YV12, YUY2, UYVY and RGB "
                    "with 8, 24 or 32 bits.");
            }

            const auto rows = static_cast<uint64_t>(std::abs(int64_t{height}));
            if (width <= 0 || width > int32_t{kMaxSide} || rows == 0 || rows > kMaxSide) {
                return fail("Invalid size of the pictures in the AVI file.");
            }

            // The numbers of the rate are signed, although the length is not.
            int64_t num = static_cast<int32_t>(s.rate);
            int64_t den = static_cast<int32_t>(s.scale);
            if (den < 0) {
                num = -num, den = -den;
            }
            if (num <= 0 || num > INT32_MAX || den > INT32_MAX) {
                return fail("Invalid frame rate of the AVI file.");
            }
            if (video == nullptr) {
                video = &s;
                avi.format_ = format;
                avi.width_ = static_cast<uint32_t>(width);
                avi.height_ = static_cast<uint32_t>(rows);
                avi.bottom_up_ = height > 0;
                avi.fps_num_ = static_cast<uint32_t>(num / std::gcd(num, den));
                avi.fps_den_ = static_cast<uint32_t>(den / std::gcd(num, den));
            }
        } else if (s.kind == AviStream::Kind::kSound) {
            const MediaFormat& f = s.sound;
            if (!f.is_playable()) {
                continue;
            }
            if (!f.has_samples()) {
                return fail("Only PCM, float, A-law and mu-law sound is supported in AVI files.");
            }

            // GStreamer converts these chunk by chunk, and RAD hangs without any A-law or mu-law.
            const size_t sample = f.is_law()     ? f.channels
                : f.speakers == Speakers::kUsual ? 1
                                                 : f.channels * (f.bits / 8u);
            if ((f.is_law() && s.read.empty()) || std::ranges::any_of(s.read, [&](const auto& c) {
                    return c.size % sample != 0;
                })) {
                return fail("Each chunk of the sound in the AVI file needs whole samples.");
            }
            if (audio == nullptr && f.needs_mixer() && f.channels <= kMaxChannels) {
                return fail("The speakers of the sound in the AVI file are not supported.");
            }
            if (audio == nullptr) {
                audio = &s;
            }
        } else {
            return fail("AVI files with subtitles or DV are not supported.");
        }

        length = std::max(length, s.length);
    }

    const uint64_t ticks = length / kTick;

    // With more channels, only the length counts.
    if (audio != nullptr && audio->sound.channels <= kMaxChannels) {
        std::vector<uint8_t> data;

        for (const auto& chunk : audio->read) {
            if (audio->sound.speakers == Speakers::kSilent) {
                break;
            }
            const auto start = avi.file_.begin() + static_cast<ptrdiff_t>(chunk.offset);
            data.insert(data.end(), start, start + static_cast<ptrdiff_t>(chunk.size));
        }

        avi.sound_ = media_sound(audio->sound, std::move(data), ticks);
    }

    if (video == nullptr) {
        if (!avi.sound_) {
            return fail("The AVI file has no pictures and no sound in a known format.");
        }
        return avi;
    }

    for (const auto& chunk : video->read) {
        avi.pictures_.push_back({static_cast<size_t>(chunk.offset), chunk.size});
    }
    if (avi.format_ == Format::kPalette && video->format.size() > 40
        && video->format.size() - 40 >= uint64_t{le32(video->format, 32)} * 4) {
        avi.palette_.assign(video->format.begin() + 40, video->format.end());
    }

    avi.frame_count_ = static_cast<uint32_t>(ticks * avi.fps_num_ / (kMediaTicks * avi.fps_den_));

    return avi;
}

// Rows are padded to 4 bytes, also those of every plane, and planar pictures have an even
// number of luma rows.
uint32_t AviFile::stride() const noexcept {
    switch (format_) {
        case Format::kBgr:
            return padded(3u * width_);
        case Format::kBgra:
            return 4u * width_;
        case Format::kYuy2:
        case Format::kUyvy:
            return 4u * ((width_ + 1u) / 2u);
        default:
            return padded(width_);
    }
}

uint32_t AviFile::chroma_stride() const noexcept {
    return padded((width_ + 1u) / 2u);
}

size_t AviFile::pixel_bytes() const noexcept {
    if (format_ != Format::kI420 && format_ != Format::kYv12) {
        return size_t{stride()} * height_;
    }

    const size_t chroma_rows = (height_ + 1u) / 2u;

    return 2u * chroma_rows * (stride() + chroma_stride());
}

bool AviFile::is_complete(const Chunk& chunk) const noexcept {
    size_t bytes = chunk.size;

    if (format_ != Format::kPalette) {
        return bytes >= pixel_bytes();
    }

    // GStreamer puts the palette behind the pixels while it turns the picture upside down.
    if (bottom_up_ && bytes >= pixel_bytes()) {
        bytes += palette_.size();
    }

    return bytes >= pixel_bytes() + kPaletteBytes;
}

std::optional<size_t> AviFile::shown_picture(size_t index, bool is_second_pass) const noexcept {
    const bool is_planar = format_ == Format::kI420 || format_ == Format::kYv12;

    if (!is_planar && height_ <= (format_ == Format::kPalette ? 2u : 1u)) {
        // GStreamer keeps the last row, or two for a palette, and only drops them when it
        // needs a row further up. So the first picture stays.
        size_t first = 0;

        while (first < pictures_.size() && !is_complete(pictures_[first])) {
            ++first;
        }

        return first < pictures_.size() && (index >= first || is_second_pass) ? std::optional(first)
                                                                              : std::nullopt;
    }

    const size_t buffers = format_ == Format::kPalette ? 1 : 2;

    while (!is_complete(pictures_[index])) {
        if (index >= buffers) {
            index -= buffers;
        } else if (is_second_pass && index == 0 && pictures_.size() >= buffers) {
            // The turns go on, but the second buffer is a new one after going back.
            index = pictures_.size() - buffers;
            is_second_pass = false;
        } else {
            return std::nullopt;
        }
    }

    return index;
}

std::vector<uint8_t> AviFile::read_picture(std::optional<size_t> index) const {
    const Chunk chunk = index ? pictures_.at(*index) : Chunk{};
    const auto start = file_.begin() + static_cast<ptrdiff_t>(chunk.offset);
    std::vector<uint8_t> pixels(start, start + static_cast<ptrdiff_t>(chunk.size));
    const size_t picture_bytes = pixel_bytes();
    const bool is_upside_down = bottom_up_ && pixels.size() >= picture_bytes;

    if (format_ == Format::kPalette && is_upside_down) {
        pixels.insert(pixels.end(), palette_.begin(), palette_.end());
    }
    pixels.resize(std::max(pixels.size(), picture_bytes + kPaletteBytes));

    std::vector<uint8_t> bgra(size_t{4} * width_ * height_);

    if (format_ == Format::kI420 || format_ == Format::kYv12) {
        const size_t chroma_rows = (height_ + 1u) / 2u;
        const uint8_t* const first = pixels.data() + 2u * chroma_rows * stride();
        const uint8_t* const second = first + chroma_rows * chroma_stride();
        const bool is_cr_first = format_ == Format::kYv12;
        convert_i420_to_bgra_rad(
            pixels.data(),
            is_cr_first ? second : first,
            is_cr_first ? first : second,
            width_,
            height_,
            stride(),
            chroma_stride(),
            bgra.data(),
            4u * width_);

        return bgra;
    }
    if (format_ == Format::kYuy2 || format_ == Format::kUyvy) {
        convert_packed422_to_bgra_rad(
            pixels.data(),
            stride(),
            format_ == Format::kUyvy,
            width_,
            height_,
            bgra.data(),
            4u * width_);

        return bgra;
    }

    const uint8_t* const palette = pixels.data() + picture_bytes;
    uint8_t* out = bgra.data();

    for (uint32_t y = 0; y < height_; ++y) {
        const uint8_t* const row =
            pixels.data() + size_t{stride()} * (is_upside_down ? height_ - 1u - y : y);

        for (uint32_t x = 0; x < width_; ++x, out += 4) {
            switch (format_) {
                case Format::kPalette:
                    std::copy_n(palette + 4u * row[x], 4, out);
                    break;
                case Format::kBgr:
                    std::copy_n(row + 3u * x, 3, out);
                    out[3] = 255;
                    break;
                default:
                    std::copy_n(row + 4u * x, 4, out);
                    break;
            }
        }
    }

    if (format_ == Format::kPalette) {
        pass_bgra_through_nv12_rad(bgra, width_, height_);
    }

    return bgra;
}

}  // namespace bink2

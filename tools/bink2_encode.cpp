// Command line front end of encode_clip(). Every option is one of RAD's switches.

#include "bink2/encoder/clip_encoder.hpp"
#include "bink2/encoder/encode_options.hpp"

#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <new>
#include <string>
#include <utility>
#include <vector>

namespace {

constexpr int kFailed = 1;
constexpr int kBadArguments = 2;

int print_help(int exit_code) {
    std::cerr
        << "Usage: bink2_encode <input> <output> [options]\n"
           "Inputs: Bink 1 and 2 files, Smacker files and programs (.exe, .scr) with one, .y4m\n"
           "        (8 bits, 4:2:0, 4:2:2 or 4:4:4 with alpha),\n"
           "        QuickTime files (.mov: uncompressed, Animation, PNG, Photo JPEG or ProRes, "
           "with\n"
           "        PCM or IMA ADPCM sound), uncompressed .avi (planar 4:2:0, YUY2, UYVY, RGB24, "
           "RGB32\n"
           "        or 8-bit palette), .wav (also RF64). Sound in these two is PCM, float, A-law "
           "or\n"
           "        mu-law; PNG/JPEG/BMP/TGA/TIFF/PNM/EXR pictures, a numbered series of them such "
           "as\n"
           "        'shot????.png*1-20', or a RAD .lst list file.\n"
        << bink2::encode_options_help();

    return exit_code;
}

int report(const bink2::Error& error) {
    std::cerr << error.message << "\n";

    return error.code == bink2::ErrorCode::InvalidArgument ? kBadArguments : kFailed;
}

// What RAD stores for a bare /Text: the command line. BINK2_RAD_COMMANDLINE can
// give that of RAD's own program.
std::string command_line_text(
    const std::string& input,
    const std::string& output,
    const std::vector<std::string>& arguments) {
    if (const char* const given = std::getenv("BINK2_RAD_COMMANDLINE")) {
        return given;
    }

    const auto windows_path = [](const std::string& path) {
        std::string out = path;
        const bool has_drive = path.size() > 1 && path[1] == ':';

        if (!has_drive && !path.starts_with('/') && !path.starts_with('\\')) {
            out = std::filesystem::current_path().string() + "/" + path;
        }
        if (!has_drive) {
            out = "Z:" + out;
        }
        std::replace(out.begin(), out.end(), '/', '\\');

        return out;
    };

    std::string text = windows_path(input) + " " + windows_path(output);
    for (size_t i = 0; i < arguments.size(); ++i) {
        if (arguments[i] == "--text" && i + 1 < arguments.size() && arguments[i + 1] == "-") {
            ++i;
        } else {
            text += " " + arguments[i];
        }
    }

    return text;
}

int run(int argc, char** argv) {
    if (argc < 3) {
        const std::string only = argc == 2 ? argv[1] : "";

        return print_help(only == "--help" || only == "-h" ? 0 : kBadArguments);
    }

    const std::string input = argv[1];
    const std::string output = argv[2];
    const std::vector<std::string> arguments(argv + 3, argv + argc);

    auto parsed = bink2::parse_encode_options(arguments);
    if (!parsed) {
        return report(parsed.error());
    }
    if (parsed->wants_help) {
        return print_help(0);
    }
    if (parsed->text_is_command_line) {
        parsed->options.text = command_line_text(input, output, arguments);
    }

    const auto clip = bink2::encode_with_options(input, std::move(*parsed));
    if (!clip) {
        return report(clip.error());
    }

    for (const std::string& warning : clip->warnings) {
        std::cerr << "Warning: " << warning << "\n";
    }

    std::ofstream out(output, std::ios::binary);
    out.write(
        reinterpret_cast<const char*>(clip->file.data()),
        static_cast<std::streamsize>(clip->file.size()));
    if (!out.flush()) {
        std::cerr << "Cannot write " << output << "\n";

        return kFailed;
    }

    std::string marker;
    for (int shift = 0; shift < 32; shift += 8) {
        marker += static_cast<char>(clip->marker >> shift & 0xffu);
    }

    std::cerr << "Wrote " << clip->frame_count << " frame(s), " << clip->file.size() << " bytes ("
              << marker << ", " << clip->width << "x" << clip->height << ").\n";

    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    try {
        return run(argc, argv);
    } catch (const std::bad_alloc&) {
        std::cerr << "Not enough memory.\n";

        return kFailed;
    }
}

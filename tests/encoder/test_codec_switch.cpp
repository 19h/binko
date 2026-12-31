#include "support/test_harness.hpp"
#include "bink2/audio/audio.hpp"
#include "bink2/encoder/codec_switch.hpp"
#include "bink2/core/types.hpp"

#include <initializer_list>
#include <utility>

using bink2::CodecChoice;
using bink2::CodecSwitches;

namespace {

CodecChoice choose(std::initializer_list<std::pair<const char*, const char*>> switches) {
    CodecSwitches codec;

    for (const auto& [name, text] : switches) {
        if (!codec.add(name, text)) {
            return {};
        }
    }

    return codec.choice();
}

}  // namespace

BINK2_TEST(codec_switch_versions) {
    using namespace bink2;

    CHECK_EQ(choose({}).marker, marker::kBink27n);

    const std::initializer_list<std::pair<const char*, uint32_t>> versions = {
        {"0", marker::kBink27n},
        {"1", marker::kBink1k},
        {"2", marker::kBink27n},
        {"3", marker::kBink27n},
        {"4", marker::kBink1i},
        {"100", marker::kBink1i},
        {"101", marker::kBink1k},
        {"199", marker::kBink1k},
        {"200", marker::kBink27n},
        {"201", marker::kBink25},
        {"269", marker::kBink25},
        {"270", marker::kBink27n},
        {"271", marker::kBink27},
        {"1023", marker::kBink27},
        {"200+70", marker::kBink27n}};

    for (const auto& [text, marker] : versions) {
        CHECK_EQ(choose({{"V", text}}).marker, marker);
    }

    CHECK(choose({{"V", "3"}}).hdr);
    CHECK(!choose({{"V", "269"}}).hdr);
    CHECK(choose({{"V", "270"}}).hdr);
}

BINK2_TEST(codec_switch_order_does_not_matter) {
    using namespace bink2;

    CHECK_EQ(choose({{"Bink2", ""}, {"Bink1Old", ""}}).marker, marker::kBink27n);
    CHECK_EQ(choose({{"Bink1Old", ""}, {"Bink1", ""}}).marker, marker::kBink1i);
    CHECK(choose({{"Bink2HDR", ""}, {"Bink2", ""}}).hdr);
    CHECK_EQ(choose({{"HeavyVAQ", ""}, {"LightVAQ", ""}}).vaq_mode, 3u);
    CHECK_EQ(choose({{"NoDeblockLeftRight", ""}, {"NoDeblockUpDown", ""}}).deblock_flags, 0x8000u);
    CHECK_EQ(choose({{"Slices", "2"}, {"Slices", "8"}}).slices, 2u);
}

BINK2_TEST(codec_switch_audio) {
    using namespace bink2;

    const uint32_t v2 = audio_flags::kDCT | audio_flags::kVersion2;

    CHECK_EQ(choose({}).audio_flags, v2);
    CHECK_EQ(choose({{"BinkAudio11Deprecated", ""}}).audio_flags, audio_flags::kDCT);
    CHECK_EQ(choose({{"BinkAudio1Deprecated", ""}}).audio_flags, 0u);
    CHECK_EQ(choose({{"Bink2HDR", ""}, {"BinkAudio1Deprecated", ""}}).marker, marker::kBink27);
    CHECK_EQ(choose({{"V", "201"}, {"BinkAudio2", ""}}).audio_flags, v2);
    CHECK_EQ(choose({{"Bink1", ""}, {"BinkAudio2", ""}}).audio_flags, audio_flags::kDCT);
}

BINK2_TEST(codec_switch_packed_version) {
    // 200 | slice code << 11 | deblocking << 14 | VAQ << 16
    const CodecChoice choice = choose({{"V", "182472"}});

    CHECK_EQ(choice.slices, 2u);
    CHECK_EQ(choice.deblock_flags, 0xc000u);
    CHECK_EQ(choice.vaq_mode, 2u);
    CHECK_EQ(choose({{"Bink1", ""}}).bink2_data_rate(), false);
    CHECK_EQ(choose({{"Bink1", ""}, {"NoVAQ", ""}}).bink2_data_rate(), true);

    CodecSwitches codec;
    CHECK(!codec.add("Slices", "2.5"));
    CHECK(!codec.add("Slices", ""));
    CHECK(!codec.add("Bink3", ""));
}

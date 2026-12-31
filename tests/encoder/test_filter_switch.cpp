#include "support/test_harness.hpp"
#include "bink2/encoder/filter_switch.hpp"

#include <string_view>

using bink2::FilterKind;
using bink2::FilterSwitches;

namespace {

// Number of filters the switch adds, or -1 when it is rejected.
int added(std::string_view name, std::string_view text) {
    FilterSwitches f;

    return f.add(name, text) ? static_cast<int>(f.filters().size()) : -1;
}

}  // namespace

BINK2_TEST(filter_switch_values) {
    FilterSwitches f;

    CHECK(f.add("Crop", "8,-4,16.9,0"));
    CHECK(f.add("Brightness", "0.5,1.5(2-5)"));
    CHECK(f.add("contrast", "2"));
    CHECK(f.add("Denoise", ""));
    CHECK(f.add("TemporalDenoise", "0"));
    CHECK(f.add("Smooth", "30;2,(1)"));

    CHECK_EQ(f.filters().size(), size_t{6});
    CHECK_EQ(f.filters()[0].x, 8);
    CHECK_EQ(f.filters()[0].y, -4);
    CHECK_EQ(f.filters()[0].width, 16);
    CHECK_EQ(f.filters()[0].height, 0);
    CHECK_EQ(f.filters()[1].value_end, 1.5f);
    CHECK(!f.filters()[1].frames.all_frames());
    CHECK_EQ(f.filters()[2].value, 0.499f);
    CHECK_EQ(f.filters()[2].value_end, 0.499f);  // only /Brightness fades
    CHECK_EQ(f.filters()[3].value, 0.05f);
    CHECK_EQ(f.filters()[3].mode, 2u);
    CHECK_EQ(f.filters()[4].value, 0.03f);
    CHECK_EQ(f.filters()[5].value, 15.0f);
}

BINK2_TEST(filter_switch_without_effect) {
    CHECK_EQ(added("Gamma", "1"), 0);
    CHECK_EQ(added("Gamma", "-2"), 0);
    CHECK_EQ(added("Smooth", "0"), 0);
    CHECK_EQ(added("Brightness", "1,1"), 0);
    CHECK_EQ(added("Saturation", "1"), 0);
    CHECK_EQ(added("Deinterlace", "3"), 0);
    CHECK_EQ(added("Deinterlace", "9"), 1);
}

BINK2_TEST(filter_switch_rejects) {
    CHECK_EQ(added("Smooth", ""), -1);
    CHECK_EQ(added("Smooth", "30x"), -1);
    CHECK_EQ(added("Smooth", "30(0)"), -1);
    CHECK_EQ(added("Brightness", "1,2,3"), -1);
    CHECK_EQ(added("Brightness", "-1"), -1);
    CHECK_EQ(added("Denoise", "0.5,9"), -1);
    CHECK_EQ(added("TemporalDenoise", "1.5"), -1);
    CHECK_EQ(added("Scale", "0,0"), -1);
    CHECK_EQ(added("Pad", "-8"), -1);
    CHECK_EQ(added("RotateLeft", "(1)"), -1);
    CHECK_EQ(added("X", "8(1)"), -1);
    CHECK_EQ(added("Q", "8"), -1);
}

BINK2_TEST(filter_switch_crop_fields_share_one_filter) {
    FilterSwitches f;

    CHECK(f.add("FlipH", "(2)"));
    CHECK(f.add("X", "5"));
    CHECK(f.add("Scale", "32"));
    CHECK(f.add("w", "16"));
    CHECK(f.add("H", "-3"));

    CHECK_EQ(f.filters().size(), size_t{3});
    CHECK(f.filters()[1].kind == FilterKind::kCrop);
    CHECK_EQ(f.filters()[1].x, 5);
    CHECK_EQ(f.filters()[1].width, 16);
    CHECK_EQ(f.filters()[1].height, 0);

    f.use_point_sampling();

    CHECK(f.filters()[2].kind == FilterKind::kPointScale);
}

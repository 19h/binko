#include "support/test_harness.hpp"
#include "bink2/video/frame_list.hpp"

#include <string>
#include <string_view>

namespace {

// The frames (from 1) of an 8-frame, 24 fps clip, or "rejected".
std::string frames(std::string_view text, int32_t total = 8) {
    const auto list = bink2::FrameList::parse(text);

    if (!list) {
        return "rejected";
    }

    const auto spans = list->resolve(total, 24, 1);
    std::string out;

    for (int32_t f = 0; f < total; ++f) {
        if (bink2::find_span(spans, f) != nullptr) {
            out += std::to_string(f + 1);
        }
    }

    return out;
}

}  // namespace

BINK2_TEST(frame_list_numbers_and_ranges) {
    CHECK_EQ(frames(""), std::string("12345678"));
    CHECK_EQ(frames("(1)"), std::string("1"));
    CHECK_EQ(frames("(2-4;6)"), std::string("2346"));
    CHECK_EQ(frames("(4-2)"), std::string("234"));  // reversed ranges are put in order
    CHECK_EQ(frames("(6-)"), std::string("678"));
    CHECK_EQ(frames("(7-20)"), std::string("78"));
    CHECK_EQ(frames("(9)"), std::string(""));
    CHECK_EQ(frames("(-2)"), std::string("7"));  // counted from the end
    CHECK_EQ(frames("(-3--1)"), std::string("678"));
    CHECK_EQ(frames("( 2 , 5\t;;7 )"), std::string("257"));
}

BINK2_TEST(frame_list_start_and_end_forms) {
    CHECK_EQ(frames("(s)"), std::string("1"));
    CHECK_EQ(frames("(s2)"), std::string("3"));
    CHECK_EQ(frames("(e)"), std::string("8"));
    CHECK_EQ(frames("(E2-e)"), std::string("678"));
    CHECK_EQ(frames("(e-1)"), std::string("12345678"));
}

BINK2_TEST(frame_list_times) {
    CHECK_EQ(frames("(t0.125)"), std::string("4"));       // the frame shown at that time
    CHECK_EQ(frames("(t0-t0.125)"), std::string("123"));  // up to, not including, that time
    CHECK_EQ(frames("(te0.125-te)"), std::string("678"));
    CHECK_EQ(frames("(te)"), std::string(""));
}

BINK2_TEST(frame_list_rejects_what_rad_rejects) {
    for (const char* text :
         {"()",
          "(",
          "(2",
          "(0)",
          "(0-3)",
          "(abc)",
          "(1.5)",
          "(2 - 4)",
          "(2-4)x",
          "(t)",
          "(t1.)",
          "2-4"}) {
        CHECK_EQ(frames(text), std::string("rejected"));
    }

    std::string many = "(";
    for (int i = 0; i < 700; ++i) {
        many += "1;";
    }

    CHECK_EQ(frames(many + ")"), std::string("1"));
    CHECK_EQ(frames(many + "1)"), std::string("rejected"));
}

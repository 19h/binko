#include "support/test_harness.hpp"
#include "bink2/encoder/rate_control.hpp"

#include <array>
#include <cstdint>
#include <numeric>
#include <utility>
#include <vector>

namespace {

bink2::RateBudgetConfig config64(bool bink2) {
    bink2::RateBudgetConfig c;
    c.bink2 = bink2;
    c.luma_width = c.luma_height = 64;
    c.chroma_width = c.chroma_height = 32;

    return c;
}

std::vector<bink2::RateFrame> flat_frames(size_t n, uint32_t target, uint32_t peak) {
    std::vector<bink2::RateFrame> f(n, bink2::RateFrame{target, peak, false, 1u});
    f[0].keyframe = true;

    return f;
}

}  // namespace

BINK2_TEST(rate_automatic_data_rate_rules) {
    using bink2::automatic_data_rate;

    CHECK_EQ(automatic_data_rate(true, 64, 64, 15, 1, 15, 0), 4096u);
    CHECK_EQ(automatic_data_rate(true, 64, 64, 15, 1, 14, 0), 3u * 4096u);  // under a second
    CHECK_EQ(automatic_data_rate(true, 64, 64, 31, 1, 100, 0), 4096u);
    CHECK_EQ(automatic_data_rate(true, 64, 64, 32, 1, 100, 0), 7u * 4096u / 4u);
    CHECK_EQ(automatic_data_rate(false, 64, 64, 15, 1, 15, 0), 6144u);

    // Above 1280x1024 the per-pixel rate drops.
    CHECK_EQ(automatic_data_rate(true, 1280, 1024, 15, 1, 15, 0), 1280u * 1024u);
    CHECK_EQ(automatic_data_rate(true, 1920, 1080, 15, 1, 15, 0), 3u * 1920u * 1080u / 4u);

    // The source file's own rate is an upper bound for Bink 2 only.
    CHECK_EQ(automatic_data_rate(true, 64, 64, 15, 1, 15, 1000), 1000u);
    CHECK_EQ(automatic_data_rate(false, 64, 64, 15, 1, 15, 1000), 6144u);
}

BINK2_TEST(rate_keyframe_schedule) {
    using Keys = std::vector<uint8_t>;

    CHECK(bink2::schedule_keyframes(5, {}, 0) == (Keys{1, 0, 0, 0, 0}));
    CHECK(bink2::schedule_keyframes(7, {}, 3) == (Keys{1, 0, 0, 1, 0, 0, 1}));

    // An explicit request restarts the /KeyFrameEvery countdown.
    const Keys explicit_keys{0, 0, 1};
    CHECK(bink2::schedule_keyframes(7, explicit_keys, 3) == (Keys{1, 0, 1, 0, 0, 1, 0}));
    const Keys promoted{1, 1, 0, 0, 0, 0, 0};
    CHECK(bink2::schedule_keyframes(7, {}, 3, promoted) == (Keys{1, 1, 0, 0, 1, 0, 0}));

    // Negative intervals ask for every frame, except for the one that wraps.
    CHECK(bink2::schedule_keyframes(3, {}, UINT32_MAX) == (Keys{1, 1, 1}));
    CHECK(bink2::schedule_keyframes(3, {}, 0x80000001u) == (Keys{1, 1, 1}));
    CHECK(bink2::schedule_keyframes(3, {}, 0x80000000u) == (Keys{1, 0, 0}));

    CHECK_EQ(bink2::key_rate_bonus(0, 15, 1), 0u);
    CHECK_EQ(bink2::key_rate_bonus(1, 15, 1), 1u);
    CHECK_EQ(bink2::key_rate_bonus(5000, 15, 1), 334u);
}

BINK2_TEST(rate_budget_window_carries_unspent_bytes) {
    bink2::RateBudget budget(config64(true), flat_frames(4, 1000, 3000));

    // Frames 0 and 1 pool 2000 bytes and split them by weight.
    CHECK_EQ(budget.target(0), 1000u);
    budget.complete(0, 400);
    CHECK_EQ(budget.target(1), 1300u);  // (2000 + 600) / 2
    budget.complete(1, 100);
    CHECK_EQ(budget.target(2), 1750u);  // carry 1500
    budget.complete(2, 1750);
    CHECK_EQ(budget.target(3), 1750u);  // the last window codes both frames
}

BINK2_TEST(rate_budget_limits) {
    // Peak, then the 1/20 floor once earlier frames overspent.
    bink2::RateBudget capped(config64(true), flat_frames(3, 1000, 1100));
    CHECK_EQ(capped.target(0), 1000u);
    capped.complete(0, 0);
    CHECK_EQ(capped.target(1), 1100u);

    bink2::RateBudget spent(config64(true), flat_frames(3, 1000, 3000));
    CHECK_EQ(spent.target(0), 1000u);
    spent.complete(0, 50000);
    CHECK_EQ(spent.target(1), 50u);

    // Bink 1 targets above 1 KiB alternate around the budget.
    bink2::RateBudget b1(config64(false), flat_frames(3, 2000, 6000));
    CHECK_EQ(b1.target(0), 1744u);
    b1.complete(0, 2000);
    CHECK_EQ(b1.target(1), 2256u);
}

BINK2_TEST(rate_budget_wraps_like_rad) {
    // Two budgets of 2 GB are a negative sum, which leaves only the floor.
    bink2::RateBudget budget(config64(true), flat_frames(3, 2'000'000'000u, 3'000'000'000u));

    CHECK_EQ(budget.target(0), 100'000'000u);
    budget.complete(0, 1000);
    CHECK_EQ(budget.target(1), 100'000'000u);
}

BINK2_TEST(rate_bink1_quality) {
    CHECK_EQ(bink2::bink1_quality_threshold(0.0), 0.0);
    CHECK_EQ(bink2::bink1_quality_threshold(0.000001), 0.0);
    CHECK(bink2::bink1_quality_threshold(0.0000011) > 0.0);

    CHECK_EQ(bink2::bink1_quality_threshold(0.5), 0.016);
    CHECK_EQ(bink2::bink1_quality_threshold(7.0), 0.004);
}

BINK2_TEST(rate_budget_charges_no_sound_after_the_last_chunk) {
    const auto target_after = [](const bink2::RateAudioStep& step) {
        bink2::RateAudioTrack track;
        track.byte_rate = 15 * 900;
        track.total_bytes = 3 * 900;
        track.steps = {step, {}, {}};

        bink2::RateBudget budget(config64(true), flat_frames(3, 1000, 3000), {track});

        // Two frames of sound at the initial ratio of 10 to 45.
        const uint32_t first = budget.target(0);
        budget.complete(0, 1000);

        return std::pair(first, budget.target(1));
    };

    bink2::RateAudioStep step{
        .read_bytes = 900,
        .coded_bytes = 200,
        .consumed_bytes = 900,
        .block_bytes = 208};

    CHECK(target_after(step) == (std::pair{800u, 800u}));

    // A source that ends within the chunk, with less played than the clip lasts.
    step.is_last = true;
    CHECK(target_after(step) == (std::pair{800u, 1000u}));
}

BINK2_TEST(rate_two_pass_plan_shares_the_budget) {
    const std::array<uint32_t, 4> sizes{800, 100, 50, 50};
    const std::array<uint32_t, 4> targets{250, 250, 250, 250};
    const std::array<uint32_t, 4> peaks{500, 500, 500, 500};

    const auto plan = bink2::plan_two_pass_targets(sizes, targets, peaks, 0);

    // The first frame hits its peak; the others share the remaining 500 2:1:1.
    CHECK(plan == (std::vector<uint32_t>{500, 250, 125, 125}));

    const auto less = bink2::plan_two_pass_targets(sizes, targets, peaks, 600);
    CHECK(less == (std::vector<uint32_t>{320, 40, 20, 20}));

    // Audio larger than the budget leaves a twentieth of it.
    const auto floor = bink2::plan_two_pass_targets(sizes, targets, peaks, 5000);
    CHECK_EQ(std::accumulate(floor.begin(), floor.end(), 0u), 49u);

    const std::array<uint32_t, 2> empty{0, 0};
    CHECK(bink2::plan_two_pass_targets(empty, targets, peaks, 0) == (std::vector<uint32_t>{1, 1}));
}

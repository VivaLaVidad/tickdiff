#include "tickdiff/tickdiff.hpp"

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <vector>

#define TD_CHECK(expr)                                                                             \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " -> " << #expr << "\n";      \
            std::exit(1);                                                                          \
        }                                                                                          \
    } while (false)

namespace {

void test_merkle_bisect_65k_frames_logarithmic_probes() {
    constexpr std::uint32_t kFrames = 65'536;
    constexpr std::uint32_t kFaultTick = 49'157;

    tickdiff::TraceLog base;
    tickdiff::TraceLog cand;
    base.reserve_frames(kFrames);
    cand.reserve_frames(kFrames);

    for (std::uint32_t t = 0; t < kFrames; ++t) {
        tickdiff::FrameSnapshot bf{t, {{10u, 1u, 0u, static_cast<float>(t) * 0.5f}}};
        tickdiff::FrameSnapshot cf{t, {{10u, 1u, 0u, static_cast<float>(t) * 0.5f}}};
        if (t >= kFaultTick) {
            cf.samples[0].value += 1.0f;
        }
        base.push_frame(std::move(bf));
        cand.push_frame(std::move(cf));
    }
    base.build_index();
    cand.build_index();

    const tickdiff::BisectReport r = tickdiff::bisect_first_divergence(base, cand, 0);
    TD_CHECK(r.diverged);
    TD_CHECK(r.first_divergent_tick == kFaultTick);
    TD_CHECK(r.suppressed_downstream_frames == (kFrames - 1 - kFaultTick));
    TD_CHECK(r.block_probes <= 20u);
    TD_CHECK(r.root_diffs.size() == 1u);
    TD_CHECK(r.root_diffs[0].kind == tickdiff::DriftKind::ValueDivergence);
    std::cout << "[PASS] test_merkle_bisect_65k_frames_logarithmic_probes (probes=" << r.block_probes << ")\n";
}

void test_signed_zero_and_nan_lockstep_traps() {
    TD_CHECK(tickdiff::classify_float_drift(0.0f, -0.0f, 0) == tickdiff::DriftKind::SignedZeroFlip);
    TD_CHECK(tickdiff::classify_float_drift(0.0f, -0.0f, 8) == tickdiff::DriftKind::SignedZeroFlip);

    const float qnan = std::numeric_limits<float>::quiet_NaN();
    TD_CHECK(tickdiff::classify_float_drift(1.0f, qnan, 16) == tickdiff::DriftKind::NaNIntroduced);

    tickdiff::TraceLog base;
    tickdiff::TraceLog cand;
    base.push_frame({0u, {{1u, 0u, 0u, 0.0f}}});
    cand.push_frame({0u, {{1u, 0u, 0u, -0.0f}}});
    base.build_index();
    cand.build_index();

    const auto r = tickdiff::bisect_first_divergence(base, cand, 0);
    TD_CHECK(r.diverged);
    TD_CHECK(r.root_diffs[0].kind == tickdiff::DriftKind::SignedZeroFlip);
    TD_CHECK(r.root_diffs[0].expected_bits == 0x00000000u);
    TD_CHECK(r.root_diffs[0].actual_bits == 0x80000000u);
    std::cout << "[PASS] test_signed_zero_and_nan_lockstep_traps\n";
}

void test_ulp_tolerance_cross_platform_float_filter() {
    const float one = 1.0f;
    const float one_plus_2ulp = std::nextafter(std::nextafter(one, 2.0f), 2.0f);
    TD_CHECK(tickdiff::float_ulp_distance(one, one_plus_2ulp) == 2u);
    TD_CHECK(tickdiff::classify_float_drift(one, one_plus_2ulp, 4u) == tickdiff::DriftKind::SubUlpDrift);
    TD_CHECK(tickdiff::classify_float_drift(one, one_plus_2ulp, 1u) == tickdiff::DriftKind::ValueDivergence);

    tickdiff::TraceLog base;
    tickdiff::TraceLog cand;
    for (std::uint32_t t = 0; t < 400; ++t) {
        float bv = one;
        float cv = one;
        if (t == 12) cv = one_plus_2ulp;  // harmless cross-compiler FMA rounding drift
        if (t == 285) cv = 1.05f;         // real gameplay divergence
        base.push_frame({t, {{4u, 2u, 0u, bv}}});
        cand.push_frame({t, {{4u, 2u, 0u, cv}}});
    }
    base.build_index();
    cand.build_index();

    const auto strict_r = tickdiff::bisect_first_divergence(base, cand, 0);
    TD_CHECK(strict_r.diverged && strict_r.first_divergent_tick == 12u);

    const auto tolerant_r = tickdiff::bisect_first_divergence(base, cand, 4u);
    TD_CHECK(tolerant_r.diverged && tolerant_r.first_divergent_tick == 285u);
    TD_CHECK(tolerant_r.root_diffs[0].kind == tickdiff::DriftKind::ValueDivergence);
    std::cout << "[PASS] test_ulp_tolerance_cross_platform_float_filter\n";
}

void test_entity_layout_mismatch() {
    tickdiff::TraceLog base;
    tickdiff::TraceLog cand;
    base.push_frame({0u, {{1u, 0u, 0u, 10.0f}, {2u, 0u, 0u, 20.0f}}});
    cand.push_frame({0u, {{1u, 0u, 0u, 10.0f}}});
    base.build_index();
    cand.build_index();

    const auto r = tickdiff::bisect_first_divergence(base, cand, 0);
    TD_CHECK(r.diverged);
    TD_CHECK(r.root_diffs.size() == 1u);
    TD_CHECK(r.root_diffs[0].kind == tickdiff::DriftKind::EntityLayoutMismatch);
    TD_CHECK(r.root_diffs[0].entity_id == 2u);
    std::cout << "[PASS] test_entity_layout_mismatch\n";
}

void test_binary_tdf_roundtrip_and_corruption_guard() {
    const std::filesystem::path tmp = std::filesystem::temp_directory_path() / "tickdiff_roundtrip_test.tdf";
    tickdiff::TraceLog orig;
    orig.push_frame({0u, {{1u, 1u, 0u, 3.5f}, {2u, 4u, 0u, -0.0f}}});
    orig.push_frame({1u, {{1u, 1u, 0u, 4.25f}}});
    orig.build_index();
    orig.write_binary(tmp.string());

    const tickdiff::TraceLog loaded = tickdiff::TraceLog::read_binary(tmp.string());
    TD_CHECK(loaded.size() == 2u);
    const auto r = tickdiff::bisect_first_divergence(orig, loaded, 0);
    TD_CHECK(!r.diverged);

    // Corrupt magic header and verify read_binary rejects cleanly.
    std::FILE* fp = nullptr;
#ifdef _MSC_VER
    fopen_s(&fp, tmp.string().c_str(), "r+b");
#else
    fp = std::fopen(tmp.string().c_str(), "r+b");
#endif
    TD_CHECK(fp != nullptr);
    const char bad_magic[4] = {'B', 'A', 'D', '!'};
    std::fwrite(bad_magic, 1, 4, fp);
    std::fclose(fp);

    bool threw = false;
    try {
        (void)tickdiff::TraceLog::read_binary(tmp.string());
    } catch (const std::runtime_error&) {
        threw = true;
    }
    std::filesystem::remove(tmp);
    TD_CHECK(threw);
    std::cout << "[PASS] test_binary_tdf_roundtrip_and_corruption_guard\n";
}

void test_ddmin_shrinks_120_bot_inputs_to_3_causal_actions() {
    enum class Cmd : std::uint8_t { Idle, Move, Dash, GuardCancel, HeavySlash };
    std::vector<Cmd> replay(120, Cmd::Move);
    for (std::size_t i = 0; i < replay.size(); i += 3) {
        replay[i] = Cmd::Idle;
    }
    replay[11] = Cmd::Dash;
    replay[58] = Cmd::GuardCancel;
    replay[104] = Cmd::HeavySlash;

    auto triggers_bug = [](std::span<const Cmd> seq) -> bool {
        int s = 0;
        for (Cmd c : seq) {
            if (s == 0 && c == Cmd::Dash) s = 1;
            else if (s == 1 && c == Cmd::GuardCancel) s = 2;
            else if (s == 2 && c == Cmd::HeavySlash) return true;
        }
        return false;
    };

    const std::vector<Cmd> shrunk = tickdiff::ddmin_shrink<Cmd>(replay, triggers_bug);
    TD_CHECK(shrunk.size() == 3u);
    TD_CHECK(shrunk[0] == Cmd::Dash);
    TD_CHECK(shrunk[1] == Cmd::GuardCancel);
    TD_CHECK(shrunk[2] == Cmd::HeavySlash);
    TD_CHECK(triggers_bug(shrunk));
    std::cout << "[PASS] test_ddmin_shrinks_120_bot_inputs_to_3_causal_actions\n";
}

}  // namespace

int main() {
    test_merkle_bisect_65k_frames_logarithmic_probes();
    test_signed_zero_and_nan_lockstep_traps();
    test_ulp_tolerance_cross_platform_float_filter();
    test_entity_layout_mismatch();
    test_binary_tdf_roundtrip_and_corruption_guard();
    test_ddmin_shrinks_120_bot_inputs_to_3_causal_actions();
    std::cout << "ALL 6 C++20 TEST SUITES PASSED\n";
    return 0;
}

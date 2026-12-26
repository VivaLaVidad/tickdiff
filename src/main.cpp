#include "tickdiff/tickdiff.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <string>
#include <vector>

namespace {

enum class BotCmd : std::uint8_t { Idle, Move, Dash, GuardCancel, HeavySlash, Jump };

bool replay_triggers_stamina_desync(std::span<const BotCmd> cmds) {
    // Reproduces bug only when ordered subsequence [Dash, GuardCancel, HeavySlash] appears.
    int stage = 0;
    for (BotCmd c : cmds) {
        if (stage == 0 && c == BotCmd::Dash) {
            stage = 1;
        } else if (stage == 1 && c == BotCmd::GuardCancel) {
            stage = 2;
        } else if (stage == 2 && c == BotCmd::HeavySlash) {
            return true;
        }
    }
    return false;
}

int run_bench() {
    constexpr std::uint32_t kFrames = 65'536;
    constexpr std::uint32_t kEntities = 16;
    constexpr std::uint32_t kInjectTick = 51'203;

    tickdiff::TraceLog baseline;
    tickdiff::TraceLog candidate;
    baseline.reserve_frames(kFrames);
    candidate.reserve_frames(kFrames);

    for (std::uint32_t t = 0; t < kFrames; ++t) {
        tickdiff::FrameSnapshot bf{};
        tickdiff::FrameSnapshot cf{};
        bf.tick = t;
        cf.tick = t;
        bf.samples.resize(kEntities);
        cf.samples.resize(kEntities);
        for (std::uint32_t e = 0; e < kEntities; ++e) {
            const float val = (e == 0) ? 0.0f : static_cast<float>(t * 0.01f + e);
            bf.samples[e] = {e, 1u, 0u, val};
            cf.samples[e] = {e, 1u, 0u, val};
        }
        if (t == kInjectTick) {
            // Classic lockstep signed-zero flip (+0.0f -> -0.0f) cascading downstream.
            cf.samples[0].value = -0.0f;
        } else if (t > kInjectTick) {
            cf.samples[3].value += 0.25f;
        }
        baseline.push_frame(std::move(bf));
        candidate.push_frame(std::move(cf));
    }

    const auto t_idx0 = std::chrono::steady_clock::now();
    baseline.build_index();
    candidate.build_index();
    const auto t_idx1 = std::chrono::steady_clock::now();
    const tickdiff::BisectReport report = tickdiff::bisect_first_divergence(baseline, candidate, 0);
    const auto t_bis1 = std::chrono::steady_clock::now();

    std::vector<BotCmd> noisy_replay(128, BotCmd::Move);
    for (std::size_t i = 0; i < noisy_replay.size(); ++i) {
        if (i % 5 == 0) noisy_replay[i] = BotCmd::Idle;
        if (i % 7 == 0) noisy_replay[i] = BotCmd::Jump;
    }
    noisy_replay[19] = BotCmd::Dash;
    noisy_replay[67] = BotCmd::GuardCancel;
    noisy_replay[113] = BotCmd::HeavySlash;

    std::size_t shrink_probes = 0;
    const auto t_dd0 = std::chrono::steady_clock::now();
    const std::vector<BotCmd> minimal = tickdiff::ddmin_shrink<BotCmd>(
        noisy_replay,
        [&](std::span<const BotCmd> sub) {
            ++shrink_probes;
            return replay_triggers_stamina_desync(sub);
        });
    const auto t_dd1 = std::chrono::steady_clock::now();

    const auto idx_ms =
        std::chrono::duration_cast<std::chrono::duration<double, std::milli>>(t_idx1 - t_idx0).count();
    const auto bisect_us =
        std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(t_bis1 - t_idx1).count();
    const auto ddmin_us =
        std::chrono::duration_cast<std::chrono::duration<double, std::micro>>(t_dd1 - t_dd0).count();

    const std::string json =
        tickdiff::format_report_json(report, baseline.estimate_raw_text_bytes());

    std::cout << json << "\n";
    std::cout << "{\"bench_frames\":" << kFrames
              << ",\"bench_samples_per_trace\":" << (static_cast<std::uint64_t>(kFrames) * kEntities)
              << ",\"merkle_index_both_ms\":" << idx_ms
              << ",\"bisect_latency_us\":" << bisect_us
              << ",\"ddmin_input_len\":" << noisy_replay.size()
              << ",\"ddmin_minimal_len\":" << minimal.size()
              << ",\"ddmin_probes\":" << shrink_probes
              << ",\"ddmin_latency_us\":" << ddmin_us
              << "}\n";
    return (report.diverged && report.first_divergent_tick == kInjectTick && minimal.size() == 3) ? 0 : 1;
}

int run_diff(int argc, char** argv) {
    if (argc < 4) {
        std::cerr << "Usage: tickdiff diff <baseline.tdf> <candidate.tdf> [--max-ulp N]\n";
        return 1;
    }
    const std::string base_path = argv[2];
    const std::string cand_path = argv[3];
    std::uint32_t max_ulp = 0;

    for (int i = 4; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--max-ulp" && i + 1 < argc) {
            max_ulp = static_cast<std::uint32_t>(std::stoul(argv[++i]));
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            return 1;
        }
    }

    const tickdiff::TraceLog baseline = tickdiff::TraceLog::read_binary(base_path);
    const tickdiff::TraceLog candidate = tickdiff::TraceLog::read_binary(cand_path);
    const tickdiff::BisectReport report = tickdiff::bisect_first_divergence(baseline, candidate, max_ulp);
    std::cout << tickdiff::format_report_json(report, baseline.estimate_raw_text_bytes()) << "\n";
    return report.diverged ? 2 : 0;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::cerr << "Usage:\n"
                  << "  tickdiff diff <baseline.tdf> <candidate.tdf> [--max-ulp N]\n"
                  << "  tickdiff bench\n";
        return 1;
    }
    try {
        const std::string cmd = argv[1];
        if (cmd == "bench") {
            return run_bench();
        }
        if (cmd == "diff") {
            return run_diff(argc, argv);
        }
        std::cerr << "Unknown subcommand: " << cmd << "\n";
        return 1;
    } catch (const std::exception& ex) {
        std::cerr << ex.what() << "\n";
        return 1;
    }
}

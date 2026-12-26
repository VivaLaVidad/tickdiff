#pragma once

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace tickdiff {

struct FieldSample {
    std::uint32_t entity_id{};
    std::uint16_t field_id{};
    std::uint16_t reserved{};
    float value{};
};
static_assert(sizeof(FieldSample) == 12, "FieldSample must remain tightly packed 12-byte POD");

struct FrameSnapshot {
    std::uint32_t tick{};
    std::vector<FieldSample> samples;
};

enum class DriftKind : std::uint8_t {
    None = 0,
    SignedZeroFlip = 1,
    NaNIntroduced = 2,
    SubUlpDrift = 3,
    ValueDivergence = 4,
    EntityLayoutMismatch = 5
};

std::string_view drift_kind_name(DriftKind kind) noexcept;

struct FieldDiff {
    std::uint32_t entity_id{};
    std::uint16_t field_id{};
    DriftKind kind{DriftKind::None};
    float expected{};
    float actual{};
    std::uint32_t expected_bits{};
    std::uint32_t actual_bits{};
    std::uint32_t ulp_distance{};
};

struct BisectReport {
    bool diverged{false};
    std::uint32_t first_divergent_tick{0};
    std::size_t total_frames_compared{0};
    std::size_t block_probes{0};
    std::size_t root_diff_count{0};
    std::size_t suppressed_downstream_frames{0};
    std::vector<FieldDiff> root_diffs;
};

class TraceLog {
public:
    static constexpr std::size_t kDefaultBlockSize = 64;

    explicit TraceLog(std::size_t block_size = kDefaultBlockSize);

    void reserve_frames(std::size_t count);
    void push_frame(FrameSnapshot frame);
    void build_index();

    [[nodiscard]] std::size_t size() const noexcept { return frames_.size(); }
    [[nodiscard]] bool empty() const noexcept { return frames_.empty(); }
    [[nodiscard]] std::size_t block_size() const noexcept { return block_size_; }
    [[nodiscard]] std::size_t block_count() const noexcept { return prefix_block_hashes_.size(); }
    [[nodiscard]] const FrameSnapshot& frame(std::size_t idx) const { return frames_.at(idx); }
    [[nodiscard]] const std::vector<FrameSnapshot>& frames() const noexcept { return frames_; }
    [[nodiscard]] std::uint64_t prefix_block_hash(std::size_t block_idx) const;
    [[nodiscard]] std::uint64_t prefix_frame_hash(std::size_t frame_idx) const;
    [[nodiscard]] std::size_t estimate_raw_text_bytes() const noexcept;

    void write_binary(const std::string& path) const;
    static TraceLog read_binary(const std::string& path, std::size_t block_size = kDefaultBlockSize);

private:
    std::size_t block_size_{kDefaultBlockSize};
    bool indexed_{false};
    std::vector<FrameSnapshot> frames_;
    std::vector<std::uint64_t> prefix_frame_hashes_;
    std::vector<std::uint64_t> prefix_block_hashes_;
};

std::uint32_t float_ulp_distance(float a, float b) noexcept;
DriftKind classify_float_drift(float expected, float actual, std::uint32_t max_ulp) noexcept;

BisectReport bisect_first_divergence(
    const TraceLog& baseline,
    const TraceLog& candidate,
    std::uint32_t max_ulp = 0);

std::string format_report_json(const BisectReport& report, std::size_t raw_byte_estimate);

// Zeller & Hildebrandt (2002) Delta Debugging (ddmin).
// Returns a 1-minimal subsequence of `failing_inputs` for which `reproduces_bug` returns true.
template <typename Cmd>
std::vector<Cmd> ddmin_shrink(
    std::span<const Cmd> failing_inputs,
    const std::function<bool(std::span<const Cmd>)>& reproduces_bug) {
    std::vector<Cmd> current(failing_inputs.begin(), failing_inputs.end());
    if (current.empty() || !reproduces_bug(current)) {
        return {};
    }

    std::size_t granularity = 2;
    while (current.size() >= 2) {
        const std::size_t n = current.size();
        const std::size_t chunk_size = (n + granularity - 1) / granularity;
        bool reduced = false;

        // First try complements (drop one chunk at a time) for rapid shrinking.
        for (std::size_t i = 0; i < granularity; ++i) {
            const std::size_t start = i * chunk_size;
            if (start >= n) {
                break;
            }
            const std::size_t end = std::min(n, start + chunk_size);
            if (start == 0 && end == n) {
                continue;
            }

            std::vector<Cmd> complement;
            complement.reserve(n - (end - start));
            complement.insert(complement.end(), current.begin(), current.begin() + static_cast<std::ptrdiff_t>(start));
            complement.insert(complement.end(), current.begin() + static_cast<std::ptrdiff_t>(end), current.end());

            if (!complement.empty() && reproduces_bug(complement)) {
                current = std::move(complement);
                granularity = std::max<std::size_t>(granularity - 1, 2);
                reduced = true;
                break;
            }
        }

        if (reduced) {
            continue;
        }

        // Next try isolated chunks.
        for (std::size_t i = 0; i < granularity; ++i) {
            const std::size_t start = i * chunk_size;
            if (start >= n) {
                break;
            }
            const std::size_t end = std::min(n, start + chunk_size);
            if (start == 0 && end == n) {
                continue;
            }

            std::vector<Cmd> chunk(
                current.begin() + static_cast<std::ptrdiff_t>(start),
                current.begin() + static_cast<std::ptrdiff_t>(end));
            if (!chunk.empty() && reproduces_bug(chunk)) {
                current = std::move(chunk);
                granularity = 2;
                reduced = true;
                break;
            }
        }

        if (!reduced) {
            if (granularity >= n) {
                break;
            }
            granularity = std::min(n, granularity * 2);
        }
    }

    return current;
}

}  // namespace tickdiff

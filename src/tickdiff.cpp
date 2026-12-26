#include "tickdiff/tickdiff.hpp"

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>

namespace tickdiff {
namespace {

constexpr std::array<char, 4> kMagic = {'T', 'D', 'F', '1'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kHashSeed = 0x9E3779B97F4A7C15ULL;
constexpr std::uint32_t kMaxFramesLimit = 5'000'000u;
constexpr std::uint32_t kMaxSamplesPerFrame = 250'000u;

constexpr std::uint64_t splitmix64(std::uint64_t x) noexcept {
    x += 0x9E3779B97F4A7C15ULL;
    x = (x ^ (x >> 30u)) * 0xBF58476D1CE4E5B9ULL;
    x = (x ^ (x >> 27u)) * 0x94D049BB133111EBULL;
    return x ^ (x >> 31u);
}

constexpr std::uint64_t hash_combine(std::uint64_t seed, std::uint64_t value) noexcept {
    return splitmix64(seed ^ splitmix64(value));
}

std::uint64_t hash_frame_snapshot(const FrameSnapshot& frame) noexcept {
    std::uint64_t h = hash_combine(kHashSeed, frame.tick);
    h = hash_combine(h, static_cast<std::uint64_t>(frame.samples.size()));
    for (const FieldSample& s : frame.samples) {
        const std::uint64_t key =
            (static_cast<std::uint64_t>(s.entity_id) << 32u) |
            (static_cast<std::uint64_t>(s.field_id) << 16u) |
            static_cast<std::uint64_t>(s.reserved);
        const std::uint32_t val_bits = std::bit_cast<std::uint32_t>(s.value);
        h = hash_combine(h, key);
        h = hash_combine(h, val_bits);
    }
    return h;
}

std::uint32_t float_to_ordered_uint(float f) noexcept {
    const std::uint32_t bits = std::bit_cast<std::uint32_t>(f);
    if ((bits & 0x80000000u) != 0u) {
        return 0x80000000u - (bits & 0x7FFFFFFFu);
    }
    return 0x80000000u + bits;
}

std::vector<FieldDiff> diff_frame_pair(
    const FrameSnapshot& base,
    const FrameSnapshot& cand,
    std::uint32_t max_ulp,
    bool include_sub_ulp) {
    std::vector<FieldDiff> diffs;
    const std::size_t common = std::min(base.samples.size(), cand.samples.size());
    for (std::size_t i = 0; i < common; ++i) {
        const FieldSample& a = base.samples[i];
        const FieldSample& b = cand.samples[i];
        if (a.entity_id != b.entity_id || a.field_id != b.field_id) {
            FieldDiff d{};
            d.entity_id = b.entity_id;
            d.field_id = b.field_id;
            d.kind = DriftKind::EntityLayoutMismatch;
            d.expected = a.value;
            d.actual = b.value;
            d.expected_bits = std::bit_cast<std::uint32_t>(a.value);
            d.actual_bits = std::bit_cast<std::uint32_t>(b.value);
            d.ulp_distance = float_ulp_distance(a.value, b.value);
            diffs.push_back(d);
            continue;
        }
        const DriftKind kind = classify_float_drift(a.value, b.value, max_ulp);
        if (kind == DriftKind::None) {
            continue;
        }
        if (kind == DriftKind::SubUlpDrift && !include_sub_ulp) {
            continue;
        }
        FieldDiff d{};
        d.entity_id = a.entity_id;
        d.field_id = a.field_id;
        d.kind = kind;
        d.expected = a.value;
        d.actual = b.value;
        d.expected_bits = std::bit_cast<std::uint32_t>(a.value);
        d.actual_bits = std::bit_cast<std::uint32_t>(b.value);
        d.ulp_distance = float_ulp_distance(a.value, b.value);
        diffs.push_back(d);
    }

    if (base.samples.size() != cand.samples.size()) {
        const auto& longer = (base.samples.size() > cand.samples.size()) ? base : cand;
        const bool missing_in_cand = base.samples.size() > cand.samples.size();
        for (std::size_t i = common; i < longer.samples.size(); ++i) {
            const FieldSample& s = longer.samples[i];
            FieldDiff d{};
            d.entity_id = s.entity_id;
            d.field_id = s.field_id;
            d.kind = DriftKind::EntityLayoutMismatch;
            d.expected = missing_in_cand ? s.value : 0.0f;
            d.actual = missing_in_cand ? 0.0f : s.value;
            d.expected_bits = std::bit_cast<std::uint32_t>(d.expected);
            d.actual_bits = std::bit_cast<std::uint32_t>(d.actual);
            diffs.push_back(d);
        }
    }
    return diffs;
}

std::string hex32(std::uint32_t v) {
    std::array<char, 16> buf{};
    std::snprintf(buf.data(), buf.size(), "0x%08X", v);
    return std::string(buf.data());
}

void append_json_float(std::ostringstream& oss, float v) {
    if (std::isnan(v)) {
        oss << "\"NaN\"";
    } else if (std::isinf(v)) {
        oss << (v < 0.0f ? "\"-Inf\"" : "\"Inf\"");
    } else {
        oss << std::setprecision(9) << v;
    }
}

template <typename T>
void write_pod(std::ostream& out, const T& value) {
    out.write(reinterpret_cast<const char*>(&value), static_cast<std::streamsize>(sizeof(T)));
}

template <typename T>
void read_pod(std::istream& in, T& value, const char* context) {
    in.read(reinterpret_cast<char*>(&value), static_cast<std::streamsize>(sizeof(T)));
    if (!in) {
        throw std::runtime_error(std::string("tickdiff: truncated input while reading ") + context);
    }
}

}  // namespace

std::string_view drift_kind_name(DriftKind kind) noexcept {
    switch (kind) {
        case DriftKind::None: return "None";
        case DriftKind::SignedZeroFlip: return "SignedZeroFlip";
        case DriftKind::NaNIntroduced: return "NaNIntroduced";
        case DriftKind::SubUlpDrift: return "SubUlpDrift";
        case DriftKind::ValueDivergence: return "ValueDivergence";
        case DriftKind::EntityLayoutMismatch: return "EntityLayoutMismatch";
    }
    return "Unknown";
}

std::uint32_t float_ulp_distance(float a, float b) noexcept {
    if (std::isnan(a) || std::isnan(b)) {
        return std::numeric_limits<std::uint32_t>::max();
    }
    if (a == 0.0f && b == 0.0f) {
        return 0u;
    }
    const std::uint32_t oa = float_to_ordered_uint(a);
    const std::uint32_t ob = float_to_ordered_uint(b);
    return (oa >= ob) ? (oa - ob) : (ob - oa);
}

DriftKind classify_float_drift(float expected, float actual, std::uint32_t max_ulp) noexcept {
    const std::uint32_t a_bits = std::bit_cast<std::uint32_t>(expected);
    const std::uint32_t b_bits = std::bit_cast<std::uint32_t>(actual);
    if (a_bits == b_bits) {
        return DriftKind::None;
    }
    if (std::isnan(expected) || std::isnan(actual)) {
        return DriftKind::NaNIntroduced;
    }
    if (expected == 0.0f && actual == 0.0f) {
        return DriftKind::SignedZeroFlip;
    }
    if (std::isinf(expected) || std::isinf(actual)) {
        return DriftKind::ValueDivergence;
    }
    if (float_ulp_distance(expected, actual) <= max_ulp) {
        return DriftKind::SubUlpDrift;
    }
    return DriftKind::ValueDivergence;
}

TraceLog::TraceLog(std::size_t block_size) : block_size_(std::max<std::size_t>(1, block_size)) {}

void TraceLog::reserve_frames(std::size_t count) {
    frames_.reserve(count);
}

void TraceLog::push_frame(FrameSnapshot frame) {
    frames_.push_back(std::move(frame));
    indexed_ = false;
}

void TraceLog::build_index() {
    const std::size_t n = frames_.size();
    prefix_frame_hashes_.resize(n);
    prefix_block_hashes_.clear();

    if (n == 0) {
        indexed_ = true;
        return;
    }

    std::uint64_t running_frame_hash = kHashSeed;
    std::uint64_t running_block_hash = kHashSeed;
    std::uint64_t current_block_acc = kHashSeed;

    const std::size_t blocks = (n + block_size_ - 1) / block_size_;
    prefix_block_hashes_.reserve(blocks);

    for (std::size_t i = 0; i < n; ++i) {
        const std::uint64_t fh = hash_frame_snapshot(frames_[i]);
        running_frame_hash = hash_combine(running_frame_hash, fh);
        prefix_frame_hashes_[i] = running_frame_hash;

        current_block_acc = hash_combine(current_block_acc, fh);
        const bool is_block_end = (((i + 1) % block_size_) == 0) || (i + 1 == n);
        if (is_block_end) {
            running_block_hash = hash_combine(running_block_hash, current_block_acc);
            prefix_block_hashes_.push_back(running_block_hash);
            current_block_acc = kHashSeed;
        }
    }
    indexed_ = true;
}

std::uint64_t TraceLog::prefix_block_hash(std::size_t block_idx) const {
    if (!indexed_) {
        throw std::logic_error("tickdiff: TraceLog::build_index() must be called before querying hashes");
    }
    return prefix_block_hashes_.at(block_idx);
}

std::uint64_t TraceLog::prefix_frame_hash(std::size_t frame_idx) const {
    if (!indexed_) {
        throw std::logic_error("tickdiff: TraceLog::build_index() must be called before querying hashes");
    }
    return prefix_frame_hashes_.at(frame_idx);
}

std::size_t TraceLog::estimate_raw_text_bytes() const noexcept {
    // Representative verbose JSON/text log size per component sample (~52 bytes).
    std::size_t samples = 0;
    for (const FrameSnapshot& f : frames_) {
        samples += f.samples.size();
    }
    return frames_.size() * 24u + samples * 52u;
}

void TraceLog::write_binary(const std::string& path) const {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    if (!out) {
        throw std::runtime_error("tickdiff: failed to open file for writing: " + path);
    }
    out.write(kMagic.data(), static_cast<std::streamsize>(kMagic.size()));
    write_pod(out, kFormatVersion);
    const std::uint32_t frame_count = static_cast<std::uint32_t>(frames_.size());
    write_pod(out, frame_count);

    for (const FrameSnapshot& f : frames_) {
        write_pod(out, f.tick);
        const std::uint32_t sample_count = static_cast<std::uint32_t>(f.samples.size());
        write_pod(out, sample_count);
        for (const FieldSample& s : f.samples) {
            write_pod(out, s.entity_id);
            write_pod(out, s.field_id);
            write_pod(out, s.reserved);
            write_pod(out, s.value);
        }
    }
    if (!out) {
        throw std::runtime_error("tickdiff: I/O error while writing trace file: " + path);
    }
}

TraceLog TraceLog::read_binary(const std::string& path, std::size_t block_size) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error("tickdiff: failed to open file for reading: " + path);
    }
    std::array<char, 4> magic{};
    in.read(magic.data(), static_cast<std::streamsize>(magic.size()));
    if (!in || magic != kMagic) {
        throw std::runtime_error("tickdiff: invalid .tdf magic header in " + path);
    }

    std::uint32_t version = 0;
    read_pod(in, version, "format version");
    if (version != kFormatVersion) {
        throw std::runtime_error("tickdiff: unsupported .tdf version");
    }

    std::uint32_t frame_count = 0;
    read_pod(in, frame_count, "frame count");
    if (frame_count > kMaxFramesLimit) {
        throw std::runtime_error("tickdiff: frame count exceeds safety limit");
    }

    TraceLog log(block_size);
    log.reserve_frames(frame_count);
    for (std::uint32_t i = 0; i < frame_count; ++i) {
        FrameSnapshot f{};
        read_pod(in, f.tick, "frame tick");
        std::uint32_t sample_count = 0;
        read_pod(in, sample_count, "sample count");
        if (sample_count > kMaxSamplesPerFrame) {
            throw std::runtime_error("tickdiff: sample count exceeds safety limit");
        }
        f.samples.resize(sample_count);
        for (std::uint32_t j = 0; j < sample_count; ++j) {
            FieldSample& s = f.samples[j];
            read_pod(in, s.entity_id, "entity_id");
            read_pod(in, s.field_id, "field_id");
            read_pod(in, s.reserved, "reserved");
            read_pod(in, s.value, "value");
        }
        log.push_frame(std::move(f));
    }
    log.build_index();
    return log;
}

BisectReport bisect_first_divergence(
    const TraceLog& baseline,
    const TraceLog& candidate,
    std::uint32_t max_ulp) {
    BisectReport report{};
    const std::size_t n = std::min(baseline.size(), candidate.size());
    report.total_frames_compared = n;

    if (n == 0) {
        if (baseline.size() != candidate.size()) {
            report.diverged = true;
            report.root_diff_count = 1;
        }
        return report;
    }

    // Build ephemeral copies only if caller omitted build_index(); callers in normal paths index once.
    const std::size_t bs = baseline.block_size();
    const bool same_layout = (bs == candidate.block_size()) && (baseline.size() == candidate.size());

    auto find_first_bit_diff = [&](std::size_t start_frame) -> std::size_t {
        if (!same_layout) {
            // Direct prefix-frame binary search across common prefix [start_frame, n).
            std::size_t lo = start_frame;
            std::size_t hi = n;
            while (lo < hi) {
                const std::size_t mid = lo + (hi - lo) / 2;
                ++report.block_probes;
                if (baseline.prefix_frame_hash(mid) == candidate.prefix_frame_hash(mid)) {
                    lo = mid + 1;
                } else {
                    hi = mid;
                }
            }
            return lo;
        }

        // True two-level Merkle prefix binary search: O(log(N / B)) + O(log B) = O(log N).
        const std::size_t start_block = start_frame / bs;
        const std::size_t total_blocks = baseline.block_count();
        std::size_t blo = start_block;
        std::size_t bhi = total_blocks;
        while (blo < bhi) {
            const std::size_t bmid = blo + (bhi - blo) / 2;
            ++report.block_probes;
            if (baseline.prefix_block_hash(bmid) == candidate.prefix_block_hash(bmid)) {
                blo = bmid + 1;
            } else {
                bhi = bmid;
            }
        }
        if (blo >= total_blocks) {
            return n;
        }

        std::size_t flo = std::max(start_frame, blo * bs);
        std::size_t fhi = std::min(n, (blo + 1) * bs);
        while (flo < fhi) {
            const std::size_t fmid = flo + (fhi - flo) / 2;
            ++report.block_probes;
            if (baseline.prefix_frame_hash(fmid) == candidate.prefix_frame_hash(fmid)) {
                flo = fmid + 1;
            } else {
                fhi = fmid;
            }
        }
        return flo;
    };

    std::size_t cursor = 0;
    while (cursor < n) {
        const std::size_t first_idx = find_first_bit_diff(cursor);
        if (first_idx >= n) {
            break;
        }

        const FrameSnapshot& bf = baseline.frame(first_idx);
        const FrameSnapshot& cf = candidate.frame(first_idx);
        if (bf.tick != cf.tick) {
            report.diverged = true;
            report.first_divergent_tick = std::min(bf.tick, cf.tick);
            report.suppressed_downstream_frames = (n - 1) - first_idx;
            FieldDiff tick_diff{};
            tick_diff.kind = DriftKind::EntityLayoutMismatch;
            tick_diff.expected = static_cast<float>(bf.tick);
            tick_diff.actual = static_cast<float>(cf.tick);
            tick_diff.expected_bits = bf.tick;
            tick_diff.actual_bits = cf.tick;
            report.root_diffs.push_back(tick_diff);
            report.root_diff_count = 1;
            return report;
        }

        auto diffs = diff_frame_pair(bf, cf, max_ulp, /*include_sub_ulp=*/false);
        if (!diffs.empty()) {
            report.diverged = true;
            report.first_divergent_tick = bf.tick;
            report.suppressed_downstream_frames = (n - 1) - first_idx;
            report.root_diff_count = diffs.size();
            report.root_diffs = std::move(diffs);
            return report;
        }

        // Only SubUlpDrift <= max_ulp was present on this frame; advance past it.
        cursor = first_idx + 1;
    }

    if (baseline.size() != candidate.size()) {
        report.diverged = true;
        report.first_divergent_tick = static_cast<std::uint32_t>(n);
        FieldDiff len_diff{};
        len_diff.kind = DriftKind::EntityLayoutMismatch;
        len_diff.expected_bits = static_cast<std::uint32_t>(baseline.size());
        len_diff.actual_bits = static_cast<std::uint32_t>(candidate.size());
        report.root_diffs.push_back(len_diff);
        report.root_diff_count = 1;
    }
    return report;
}

std::string format_report_json(const BisectReport& report, std::size_t raw_byte_estimate) {
    std::ostringstream oss;
    oss << "{";
    oss << "\"diverged\":" << (report.diverged ? "true" : "false") << ",";
    oss << "\"first_divergent_tick\":" << report.first_divergent_tick << ",";
    oss << "\"total_frames_compared\":" << report.total_frames_compared << ",";
    oss << "\"block_probes\":" << report.block_probes << ",";
    oss << "\"root_diff_count\":" << report.root_diff_count << ",";
    oss << "\"suppressed_downstream_frames\":" << report.suppressed_downstream_frames << ",";
    oss << "\"raw_log_bytes_est\":" << raw_byte_estimate << ",";
    oss << "\"root_diffs\":[";

    const std::size_t emit_limit = std::min<std::size_t>(report.root_diffs.size(), 8);
    for (std::size_t i = 0; i < emit_limit; ++i) {
        const FieldDiff& d = report.root_diffs[i];
        if (i > 0) {
            oss << ",";
        }
        oss << "{\"entity_id\":" << d.entity_id
            << ",\"field_id\":" << d.field_id
            << ",\"kind\":\"" << drift_kind_name(d.kind) << "\""
            << ",\"expected\":";
        append_json_float(oss, d.expected);
        oss << ",\"actual\":";
        append_json_float(oss, d.actual);
        oss << ",\"expected_bits\":\"" << hex32(d.expected_bits) << "\""
            << ",\"actual_bits\":\"" << hex32(d.actual_bits) << "\""
            << ",\"ulp_distance\":" << d.ulp_distance
            << "}";
    }
    oss << "]}";

    const std::string body = oss.str();
    const double compression =
        (raw_byte_estimate > 0 && raw_byte_estimate > body.size())
            ? (100.0 * (1.0 - static_cast<double>(body.size()) / static_cast<double>(raw_byte_estimate)))
            : 0.0;

    std::ostringstream final_oss;
    final_oss << body.substr(0, body.size() - 1)
              << ",\"report_bytes\":" << (body.size() + 44u)
              << ",\"token_compression_pct\":" << std::fixed << std::setprecision(3) << compression
              << "}";
    return final_oss.str();
}

}  // namespace tickdiff

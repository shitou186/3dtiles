#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <type_traits>

// This POD is copied across the C ABI into Rust. Keep every field uint64_t and
// preserve the declared order; the paired Rust repr(C) type has the same
// compile-time 24-word layout assertion.
struct CompressionStatsC {
    std::uint64_t baseline_b3dm_bytes = 0;
    std::uint64_t final_b3dm_bytes = 0;
    std::uint64_t peak_candidate_bytes = 0;
    std::uint64_t tiles_total = 0;
    std::uint64_t tiles_optimized = 0;
    std::uint64_t tiles_baseline_fallback = 0;
    std::uint64_t primitives_total = 0;
    std::uint64_t topologies_converted = 0;
    std::uint64_t simplify_attempted = 0;
    std::uint64_t simplify_adopted = 0;
    std::uint64_t draco_attempted = 0;
    std::uint64_t draco_adopted = 0;
    std::uint64_t draco_unsupported = 0;
    std::uint64_t draco_invalid = 0;
    std::uint64_t draco_encode_failed = 0;
    std::uint64_t draco_no_size_benefit = 0;
    std::uint64_t jpeg_count = 0;
    std::uint64_t jpeg_bytes = 0;
    std::uint64_t png_count = 0;
    std::uint64_t png_bytes = 0;
    std::uint64_t ktx2_count = 0;
    std::uint64_t ktx2_bytes = 0;
    std::uint64_t estimated_standard_texture_bytes = 0;
    std::uint64_t estimated_selected_texture_bytes = 0;

    static constexpr std::uint64_t SaturatingAdd(
        std::uint64_t left, std::uint64_t right) noexcept {
        const std::uint64_t maximum =
            std::numeric_limits<std::uint64_t>::max();
        return right > maximum - left ? maximum : left + right;
    }

    void MergeFrom(const CompressionStatsC& other) noexcept {
        const auto merge = [](std::uint64_t& target,
                              std::uint64_t value) noexcept {
            target = SaturatingAdd(target, value);
        };
        merge(baseline_b3dm_bytes, other.baseline_b3dm_bytes);
        merge(final_b3dm_bytes, other.final_b3dm_bytes);
        peak_candidate_bytes =
            std::max(peak_candidate_bytes, other.peak_candidate_bytes);
        merge(tiles_total, other.tiles_total);
        merge(tiles_optimized, other.tiles_optimized);
        merge(tiles_baseline_fallback, other.tiles_baseline_fallback);
        merge(primitives_total, other.primitives_total);
        merge(topologies_converted, other.topologies_converted);
        merge(simplify_attempted, other.simplify_attempted);
        merge(simplify_adopted, other.simplify_adopted);
        merge(draco_attempted, other.draco_attempted);
        merge(draco_adopted, other.draco_adopted);
        merge(draco_unsupported, other.draco_unsupported);
        merge(draco_invalid, other.draco_invalid);
        merge(draco_encode_failed, other.draco_encode_failed);
        merge(draco_no_size_benefit, other.draco_no_size_benefit);
        merge(jpeg_count, other.jpeg_count);
        merge(jpeg_bytes, other.jpeg_bytes);
        merge(png_count, other.png_count);
        merge(png_bytes, other.png_bytes);
        merge(ktx2_count, other.ktx2_count);
        merge(ktx2_bytes, other.ktx2_bytes);
        merge(estimated_standard_texture_bytes,
              other.estimated_standard_texture_bytes);
        merge(estimated_selected_texture_bytes,
              other.estimated_selected_texture_bytes);
    }
};

static_assert(std::is_standard_layout_v<CompressionStatsC>);
static_assert(sizeof(CompressionStatsC) == 24 * sizeof(std::uint64_t));

// This choice is intentionally independent of the B3DM parser types. Keeping
// the seam free of OSG/tinygltf dependencies lets tests exercise the exact
// production accounting policy without constructing a scene.
enum class CompressionCandidateChoiceC {
    Baseline,
    Optimized,
};

namespace compression_stats_detail {

inline void Add(std::uint64_t& target, std::uint64_t value) noexcept {
    target = CompressionStatsC::SaturatingAdd(target, value);
}

inline void MergeFinalRepresentation(
    CompressionStatsC& target,
    const CompressionStatsC& selected) noexcept {
    Add(target.primitives_total, selected.primitives_total);
    Add(target.topologies_converted, selected.topologies_converted);
    Add(target.simplify_adopted, selected.simplify_adopted);
    Add(target.draco_adopted, selected.draco_adopted);
    Add(target.jpeg_count, selected.jpeg_count);
    Add(target.jpeg_bytes, selected.jpeg_bytes);
    Add(target.png_count, selected.png_count);
    Add(target.png_bytes, selected.png_bytes);
    Add(target.ktx2_count, selected.ktx2_count);
    Add(target.ktx2_bytes, selected.ktx2_bytes);
    Add(target.estimated_standard_texture_bytes,
        selected.estimated_standard_texture_bytes);
    Add(target.estimated_selected_texture_bytes,
        selected.estimated_selected_texture_bytes);
}

} // namespace compression_stats_detail

inline CompressionStatsC BuildFinalTileCompressionStats(
    const CompressionStatsC& baseline,
    const CompressionStatsC& optimized,
    std::uint64_t baseline_complete_bytes,
    std::uint64_t optimized_complete_bytes,
    bool optimization_requested,
    CompressionCandidateChoiceC requested_choice) noexcept {
    CompressionStatsC result{};
    result.tiles_total = 1;
    result.baseline_b3dm_bytes = baseline_complete_bytes;
    result.peak_candidate_bytes = CompressionStatsC::SaturatingAdd(
        baseline_complete_bytes, optimized_complete_bytes);

    // A zero-byte optimized candidate means construction/validation never
    // produced a complete container. Even if a stale caller choice says
    // Optimized, the accounting seam must describe the baseline fallback.
    const bool optimized_selected =
        optimization_requested && optimized_complete_bytes != 0 &&
        requested_choice == CompressionCandidateChoiceC::Optimized;
    if (optimized_selected) {
        result.tiles_optimized = 1;
        result.final_b3dm_bytes = optimized_complete_bytes;
        compression_stats_detail::MergeFinalRepresentation(result, optimized);
    } else {
        if (optimization_requested) result.tiles_baseline_fallback = 1;
        result.final_b3dm_bytes = baseline_complete_bytes;
        compression_stats_detail::MergeFinalRepresentation(result, baseline);
    }

    if (optimization_requested) {
        // Candidate attempts and rejection reasons are process evidence, not
        // final-representation fields. Preserve them even when size protection
        // chooses baseline, while adoption/format/memory remain winner-only.
        compression_stats_detail::Add(
            result.simplify_attempted, optimized.simplify_attempted);
        compression_stats_detail::Add(
            result.draco_attempted, optimized.draco_attempted);
        compression_stats_detail::Add(
            result.draco_unsupported, optimized.draco_unsupported);
        compression_stats_detail::Add(
            result.draco_invalid, optimized.draco_invalid);
        compression_stats_detail::Add(
            result.draco_encode_failed, optimized.draco_encode_failed);
        compression_stats_detail::Add(
            result.draco_no_size_benefit, optimized.draco_no_size_benefit);
    }
    return result;
}

inline void MergeTileStatsAfterWrite(
    CompressionStatsC& call_stats,
    const CompressionStatsC& tile_stats,
    bool write_succeeded) noexcept {
    // Failed writes produce no output artifact and therefore contribute no
    // final bytes or formats to the caller-visible batch summary.
    if (write_succeeded) call_stats.MergeFrom(tile_stats);
}

// Stack order is significant: production declares the local record before this
// guard, so the referenced record remains alive during normal and exceptional
// destruction. A null FFI output pointer is an intentional no-op.
class CompressionStatsExportGuard {
public:
    CompressionStatsExportGuard(
        CompressionStatsC* output,
        const CompressionStatsC& local) noexcept
        : output_(output), local_(local) {}

    ~CompressionStatsExportGuard() {
        if (output_) *output_ = local_;
    }

private:
    CompressionStatsC* output_;
    const CompressionStatsC& local_;
};

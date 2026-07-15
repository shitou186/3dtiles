#include "osgb_conversion_utils.h"
#include "tiny_gltf.h"

#include <cassert>
#include <cmath>
#include <cstdint>
#include <limits>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

void append_le32(std::string& buffer, std::uint32_t value) {
    const std::size_t offset = buffer.size();
    buffer.resize(offset + 4, '\0');
    assert(osgb_utils::WriteUint32LE(buffer, offset, value));
}

std::string make_minimal_valid_glb() {
    // GLB chunks follow a 12-byte header. JSON must be first and its payload
    // is padded with JSON whitespace to a four-byte boundary.
    std::string glb;
    append_le32(glb, UINT32_C(0x46546C67));
    append_le32(glb, 2);
    append_le32(glb, 24);
    append_le32(glb, 4);
    append_le32(glb, UINT32_C(0x4E4F534A));
    glb.append("{}  ");
    assert(glb.size() == 24);
    return glb;
}

std::size_t embedded_glb_offset(std::string_view b3dm) {
    std::uint32_t feature_json = 0, feature_binary = 0;
    std::uint32_t batch_json = 0, batch_binary = 0;
    assert(osgb_utils::ReadUint32LE(b3dm, 12, feature_json));
    assert(osgb_utils::ReadUint32LE(b3dm, 16, feature_binary));
    assert(osgb_utils::ReadUint32LE(b3dm, 20, batch_json));
    assert(osgb_utils::ReadUint32LE(b3dm, 24, batch_binary));
    return 28 + feature_json + feature_binary + batch_json + batch_binary;
}

void root_coordinate_failure_is_fatal() {
    const auto status = osgb_utils::StatusFromCoordinateVisitor(true);
    assert(status == osgb_utils::OsgbBuildStatus::CoordinateFailure);
    assert(osgb_utils::ShouldAbortConversion(status));
}

void nested_coordinate_failure_overrides_parent_success() {
    const auto child = osgb_utils::StatusFromCoordinateVisitor(true);
    const auto aggregate = osgb_utils::MergeRecursiveBuildStatus(
        osgb_utils::OsgbBuildStatus::Success, child);
    assert(aggregate == osgb_utils::OsgbBuildStatus::CoordinateFailure);
    assert(osgb_utils::ShouldAbortConversion(aggregate));
}

void pruned_child_is_not_a_coordinate_failure() {
    const auto aggregate = osgb_utils::MergeRecursiveBuildStatus(
        osgb_utils::OsgbBuildStatus::Success,
        osgb_utils::OsgbBuildStatus::PrunedOrEmpty);
    assert(aggregate == osgb_utils::OsgbBuildStatus::Success);
    assert(!osgb_utils::ShouldAbortConversion(aggregate));
}

void glb_coordinate_failure_is_fatal() {
    const auto status = osgb_utils::StatusFromCoordinateVisitor(true);
    assert(osgb_utils::ShouldAbortConversion(status));
}

void validates_geometric_error_scale() {
    assert(osgb_utils::IsValidErrorScale(1.0));
    assert(osgb_utils::IsValidErrorScale(1.5));
    assert(!osgb_utils::IsValidErrorScale(0.999));
    assert(!osgb_utils::IsValidErrorScale(0.0));
    assert(!osgb_utils::IsValidErrorScale(-1.0));
    assert(!osgb_utils::IsValidErrorScale(std::numeric_limits<double>::infinity()));
    assert(!osgb_utils::IsValidErrorScale(std::numeric_limits<double>::quiet_NaN()));
}

void creates_deterministic_local_b3dm_names() {
    assert(osgb_utils::MakeStableB3dmName("/data/Tile_0.osgb", 1, 12) ==
           "Tile_0_0012.b3dm");
    assert(osgb_utils::MakeStableB3dmName("C:\\Data\\Tile_0.OSGB", 2, 12) ==
           "Tile_0_0012o.b3dm");
    assert(osgb_utils::MakeStableB3dmName("C:\\Data\\Tile_0.OsGb", 1, 3) ==
           "Tile_0_0003.b3dm");
}

void writes_little_endian_u32_without_alignment_assumptions() {
    std::string buffer(8, '\0');
    assert(osgb_utils::WriteUint32LE(buffer, 1, UINT32_C(0x78563412)));
    assert(static_cast<unsigned char>(buffer[1]) == 0x12);
    assert(static_cast<unsigned char>(buffer[2]) == 0x34);
    assert(static_cast<unsigned char>(buffer[3]) == 0x56);
    assert(static_cast<unsigned char>(buffer[4]) == 0x78);
    assert(!osgb_utils::WriteUint32LE(buffer, 6, UINT32_C(1)));
}

void validates_glb_magic_and_declared_length() {
    std::string glb(12, '\0');
    glb.replace(0, 4, "glTF");
    assert(osgb_utils::WriteUint32LE(glb, 4, 2));
    assert(osgb_utils::WriteUint32LE(glb, 8, 12));
    assert(osgb_utils::IsValidGlb(glb));

    glb[0] = 'x';
    assert(!osgb_utils::IsValidGlb(glb));
    glb[0] = 'g';
    assert(osgb_utils::WriteUint32LE(glb, 8, 16));
    assert(!osgb_utils::IsValidGlb(glb));
}

void validates_b3dm_structure_and_selects_complete_candidates() {
    const std::string glb = make_minimal_valid_glb();
    std::string b3dm;
    assert(osgb_utils::WrapGlbAsB3dm(glb, b3dm));
    assert(osgb_utils::IsValidB3dm(b3dm));
    assert(osgb_utils::ChooseB3dmCandidate(b3dm, b3dm) ==
           osgb_utils::B3dmCandidateChoice::Optimized);

    // Compare complete B3DM containers, including table and alignment bytes.
    std::string larger_glb = glb;
    append_le32(larger_glb, 4);
    append_le32(larger_glb, UINT32_C(0x54534554));
    larger_glb.append(4, '\0');
    assert(osgb_utils::WriteUint32LE(
        larger_glb, 8, static_cast<std::uint32_t>(larger_glb.size())));
    std::string valid_larger;
    assert(osgb_utils::WrapGlbAsB3dm(larger_glb, valid_larger));
    assert(osgb_utils::IsValidB3dm(valid_larger));
    assert(valid_larger.size() > b3dm.size());
    assert(osgb_utils::ChooseB3dmCandidate(b3dm, valid_larger) ==
           osgb_utils::B3dmCandidateChoice::Baseline);

    std::string invalid_baseline = b3dm;
    invalid_baseline[0] = 'x';
    assert(osgb_utils::ChooseB3dmCandidate(invalid_baseline, b3dm) ==
           osgb_utils::B3dmCandidateChoice::InvalidBaseline);
    std::string invalid_optimized = b3dm;
    invalid_optimized[0] = 'x';
    assert(osgb_utils::ChooseB3dmCandidate(b3dm, invalid_optimized) ==
           osgb_utils::B3dmCandidateChoice::Baseline);
}

void selects_complete_b3dm_bytes_and_preserves_baseline_bounds() {
    const std::string smaller_glb = make_minimal_valid_glb();
    std::string larger_glb = smaller_glb;
    // GLB chunks and their payloads are four-byte aligned, so four bytes is
    // the smallest constructible valid payload difference. Selection must
    // still compare the complete, aligned B3DM containers rather than a GLB
    // estimate or the size of an individual compressed asset.
    append_le32(larger_glb, 4);
    append_le32(larger_glb, UINT32_C(0x54534554));
    larger_glb.append(4, '\0');
    assert(osgb_utils::WriteUint32LE(
        larger_glb, 8, static_cast<std::uint32_t>(larger_glb.size())));

    std::string smaller_b3dm;
    std::string larger_b3dm;
    assert(osgb_utils::WrapGlbAsB3dm(smaller_glb, smaller_b3dm));
    assert(osgb_utils::WrapGlbAsB3dm(larger_glb, larger_b3dm));
    assert(smaller_b3dm.size() < larger_b3dm.size());

    const osgb_utils::B3dmBounds baseline_bounds{
        {-100.25, 2.5, 7.75}, {300.0, 400.5, 900.25}};
    osgb_utils::B3dmSelectionResult result;

    assert(osgb_utils::SelectCompleteB3dm(
        larger_b3dm, smaller_b3dm, baseline_bounds, result));
    assert(result.choice == osgb_utils::B3dmCandidateChoice::Optimized);
    assert(result.bytes == smaller_b3dm);
    assert(result.bounds.min == baseline_bounds.min);
    assert(result.bounds.max == baseline_bounds.max);

    assert(osgb_utils::SelectCompleteB3dm(
        smaller_b3dm, larger_b3dm, baseline_bounds, result));
    assert(result.choice == osgb_utils::B3dmCandidateChoice::Baseline);
    assert(result.bytes == smaller_b3dm);
    assert(result.bounds.min == baseline_bounds.min);
    assert(result.bounds.max == baseline_bounds.max);
}

std::string make_larger_valid_glb() {
    std::string glb = make_minimal_valid_glb();
    append_le32(glb, 4);
    append_le32(glb, UINT32_C(0x54534554));
    glb.append(4, '\0');
    assert(osgb_utils::WriteUint32LE(
        glb, 8, static_cast<std::uint32_t>(glb.size())));
    return glb;
}

void orchestrates_one_load_shared_capability_and_baseline_bounds() {
    const osgb_utils::B3dmBuildRequest request{true, true, true, false};
    const osgb_utils::B3dmBounds baseline_bounds{
        {-10.0, -20.0, -30.0}, {10.0, 20.0, 30.0}};
    const osgb_utils::B3dmBounds optimized_bounds{
        {-1.0, -2.0, -3.0}, {1.0, 2.0, 3.0}};
    int load_count = 0;
    std::vector<osgb_utils::B3dmBuildRequest> build_options;
    std::vector<bool> texture_capabilities;

    osgb_utils::B3dmSelectionResult result;
    const bool ok = osgb_utils::BuildAndSelectB3dm(
        request,
        [&]() {
            ++load_count;
            return true;
        },
        [&](const osgb_utils::B3dmBuildRequest& options,
            bool enable_ktx2_candidates,
            std::string& glb,
            osgb_utils::B3dmBounds& bounds) {
            build_options.push_back(options);
            texture_capabilities.push_back(enable_ktx2_candidates);
            if (build_options.size() == 1) {
                glb = make_larger_valid_glb();
                bounds = baseline_bounds;
            } else {
                glb = make_minimal_valid_glb();
                bounds = optimized_bounds;
            }
            return true;
        },
        result);

    std::string expected_optimized;
    assert(osgb_utils::WrapGlbAsB3dm(
        make_minimal_valid_glb(), expected_optimized));
    assert(ok);
    assert(load_count == 1);
    assert(build_options.size() == 2);
    assert(!build_options[0].enable_texture_compress);
    assert(!build_options[0].enable_simplify);
    assert(!build_options[0].enable_draco);
    assert(!build_options[0].enable_unlit);
    assert(build_options[1].enable_texture_compress);
    assert(build_options[1].enable_simplify);
    assert(build_options[1].enable_draco);
    assert(!build_options[1].enable_unlit);
    assert(texture_capabilities == std::vector<bool>({true, true}));
    assert(result.choice == osgb_utils::B3dmCandidateChoice::Optimized);
    assert(result.bytes == expected_optimized);
    assert(result.bounds.min == baseline_bounds.min);
    assert(result.bounds.max == baseline_bounds.max);
}

void skips_second_build_when_no_optimization_is_requested() {
    const osgb_utils::B3dmBuildRequest request{false, false, false, true};
    const osgb_utils::B3dmBounds bounds{{0.0, 1.0, 2.0},
                                        {3.0, 4.0, 5.0}};
    int load_count = 0;
    int build_count = 0;
    osgb_utils::B3dmSelectionResult result;
    assert(osgb_utils::BuildAndSelectB3dm(
        request,
        [&]() {
            ++load_count;
            return true;
        },
        [&](const osgb_utils::B3dmBuildRequest& options,
            bool enable_ktx2_candidates,
            std::string& glb,
            osgb_utils::B3dmBounds& output_bounds) {
            ++build_count;
            assert(!options.enable_texture_compress);
            assert(!options.enable_simplify);
            assert(!options.enable_draco);
            assert(options.enable_unlit);
            assert(!enable_ktx2_candidates);
            glb = make_minimal_valid_glb();
            output_bounds = bounds;
            return true;
        },
        result));
    assert(load_count == 1);
    assert(build_count == 1);
    assert(result.choice == osgb_utils::B3dmCandidateChoice::Baseline);
    assert(result.bounds.min == bounds.min);
    assert(result.bounds.max == bounds.max);
}

void recovers_optimized_candidate_failures_to_valid_baseline() {
    const osgb_utils::B3dmBuildRequest request{false, true, false, true};
    const osgb_utils::B3dmBounds bounds{{-1.0, -1.0, -1.0},
                                        {1.0, 1.0, 1.0}};
    std::string expected_baseline;
    assert(osgb_utils::WrapGlbAsB3dm(
        make_minimal_valid_glb(), expected_baseline));

    enum class Failure { ReturnFalse, Throw, InvalidGlb, Larger };
    for (const Failure failure : {Failure::ReturnFalse, Failure::Throw,
                                  Failure::InvalidGlb, Failure::Larger}) {
        int build_count = 0;
        osgb_utils::B3dmSelectionResult result;
        assert(osgb_utils::BuildAndSelectB3dm(
            request, []() { return true; },
            [&](const osgb_utils::B3dmBuildRequest&, bool,
                std::string& glb, osgb_utils::B3dmBounds& output_bounds) {
                ++build_count;
                output_bounds = bounds;
                if (build_count == 1) {
                    glb = make_minimal_valid_glb();
                    return true;
                }
                if (failure == Failure::ReturnFalse) {
                    return false;
                }
                if (failure == Failure::Throw) {
                    throw std::runtime_error("optimized candidate failed");
                }
                glb = failure == Failure::InvalidGlb
                          ? std::string("not a GLB")
                          : make_larger_valid_glb();
                return true;
            },
            result));
        assert(build_count == 2);
        assert(result.choice == osgb_utils::B3dmCandidateChoice::Baseline);
        assert(result.bytes == expected_baseline);
        assert(result.bounds.min == bounds.min);
        assert(result.bounds.max == bounds.max);
    }
}

void rejects_load_baseline_and_bounds_failures() {
    const osgb_utils::B3dmBuildRequest request{true, false, false, true};
    osgb_utils::B3dmSelectionResult result;
    int build_count = 0;
    assert(!osgb_utils::BuildAndSelectB3dm(
        request, []() { return false; },
        [&](const osgb_utils::B3dmBuildRequest&, bool, std::string&,
            osgb_utils::B3dmBounds&) {
            ++build_count;
            return true;
        },
        result));
    assert(build_count == 0);

    assert(!osgb_utils::BuildAndSelectB3dm(
        request, []() { return true; },
        [](const osgb_utils::B3dmBuildRequest&, bool, std::string&,
           osgb_utils::B3dmBounds&) { return false; },
        result));

    assert(!osgb_utils::BuildAndSelectB3dm(
        request, []() { return true; },
        [](const osgb_utils::B3dmBuildRequest&, bool, std::string& glb,
           osgb_utils::B3dmBounds& bounds) {
            glb = "invalid baseline";
            bounds = {{0.0, 0.0, 0.0}, {1.0, 1.0, 1.0}};
            return true;
        },
        result));

    assert(!osgb_utils::BuildAndSelectB3dm(
        request, []() { return true; },
        [](const osgb_utils::B3dmBuildRequest&, bool, std::string& glb,
           osgb_utils::B3dmBounds& bounds) {
            glb = make_minimal_valid_glb();
            bounds = {{2.0, 0.0, 0.0}, {1.0, 1.0, 1.0}};
            return true;
        },
        result));
}

void rejects_corrupt_b3dm_and_embedded_glb_ranges() {
    std::string valid;
    assert(osgb_utils::WrapGlbAsB3dm(make_minimal_valid_glb(), valid));
    const std::size_t glb_offset = embedded_glb_offset(valid);
    auto reject = [](std::string corrupt) {
        assert(!osgb_utils::IsValidB3dm(corrupt));
    };

    std::string corrupt = valid;
    corrupt[0] = 'x';
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(corrupt, 4, 2));
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(
        corrupt, 8, static_cast<std::uint32_t>(valid.size() - 1)));
    reject(corrupt);

    // Table lengths define the embedded GLB offset. Each must be checked
    // against remaining bytes before advancing so hostile lengths cannot wrap.
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(
        corrupt, 12, std::numeric_limits<std::uint32_t>::max()));
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(
        corrupt, 16, static_cast<std::uint32_t>(valid.size())));
    reject(corrupt);

    corrupt = valid;
    corrupt[glb_offset] = 'x';
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(corrupt, glb_offset + 8, 20));
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(
        corrupt, glb_offset + 16, UINT32_C(0x004E4942)));
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(corrupt, glb_offset + 12, 2));
    reject(corrupt);
    corrupt = valid;
    // JSON chunk alignment bytes are JSON spaces, never zero padding.
    corrupt[glb_offset + 23] = '\0';
    reject(corrupt);
    corrupt = valid;
    assert(osgb_utils::WriteUint32LE(
        corrupt, glb_offset + 12,
        std::numeric_limits<std::uint32_t>::max()));
    reject(corrupt);

    // Keep total lengths self-consistent while placing a BIN payload beyond
    // the GLB end. Only complete chunk-range validation can reject this.
    corrupt = valid;
    corrupt.append(8, '\0');
    assert(osgb_utils::WriteUint32LE(
        corrupt, 8, static_cast<std::uint32_t>(corrupt.size())));
    assert(osgb_utils::WriteUint32LE(
        corrupt, glb_offset + 8,
        static_cast<std::uint32_t>(corrupt.size() - glb_offset)));
    assert(osgb_utils::WriteUint32LE(corrupt, valid.size(), 4));
    assert(osgb_utils::WriteUint32LE(
        corrupt, valid.size() + 4, UINT32_C(0x004E4942)));
    reject(corrupt);

    // Unknown chunks are legal only when their complete byte ranges remain
    // inside the embedded GLB.
    corrupt = valid;
    corrupt.append(8, '\0');
    assert(osgb_utils::WriteUint32LE(
        corrupt, 8, static_cast<std::uint32_t>(corrupt.size())));
    assert(osgb_utils::WriteUint32LE(
        corrupt, glb_offset + 8,
        static_cast<std::uint32_t>(corrupt.size() - glb_offset)));
    assert(osgb_utils::WriteUint32LE(
        corrupt, valid.size(), std::numeric_limits<std::uint32_t>::max()));
    assert(osgb_utils::WriteUint32LE(
        corrupt, valid.size() + 4, UINT32_C(0x54534554)));
    reject(corrupt);
}

void rejects_malformed_json_and_duplicate_core_chunks() {
    std::string valid;
    assert(osgb_utils::WrapGlbAsB3dm(make_minimal_valid_glb(), valid));
    const std::size_t glb_offset = embedded_glb_offset(valid);
    // A closing brace is insufficient: the complete chunk must parse.
    std::string corrupt = valid;
    corrupt.replace(glb_offset + 20, 4, "{x} ");
    assert(!osgb_utils::IsValidB3dm(corrupt));

    auto append_chunk = [](std::string& glb, std::uint32_t type,
                           std::string_view payload) {
        assert(payload.size() % 4 == 0);
        append_le32(glb, static_cast<std::uint32_t>(payload.size()));
        append_le32(glb, type);
        glb.append(payload);
        assert(osgb_utils::WriteUint32LE(
            glb, 8, static_cast<std::uint32_t>(glb.size())));
    };

    std::string duplicate_json = make_minimal_valid_glb();
    append_chunk(duplicate_json, UINT32_C(0x4E4F534A), "{}  ");
    std::string duplicate_json_b3dm;
    assert(osgb_utils::BuildB3dmFromGlb(
        duplicate_json, duplicate_json_b3dm));
    assert(!osgb_utils::IsValidB3dm(duplicate_json_b3dm));

    std::string duplicate_bin = make_minimal_valid_glb();
    append_chunk(duplicate_bin, UINT32_C(0x004E4942),
                 std::string_view("\0\0\0\0", 4));
    append_chunk(duplicate_bin, UINT32_C(0x004E4942),
                 std::string_view("\0\0\0\0", 4));
    std::string duplicate_bin_b3dm;
    assert(osgb_utils::BuildB3dmFromGlb(
        duplicate_bin, duplicate_bin_b3dm));
    assert(!osgb_utils::IsValidB3dm(duplicate_bin_b3dm));
}

std::string make_unaligned_but_valid_glb() {
    // 12-byte GLB header + 8-byte chunk header + 8-byte JSON payload = 28.
    // It is valid GLB (4-byte aligned) but needs four bytes of *internal* chunk
    // padding before it can be embedded at the end of an 8-byte-aligned B3DM.
    std::string glb(28, ' ');
    glb.replace(0, 4, "glTF");
    assert(osgb_utils::WriteUint32LE(glb, 4, 2));
    assert(osgb_utils::WriteUint32LE(glb, 8, 28));
    assert(osgb_utils::WriteUint32LE(glb, 12, 8));
    assert(osgb_utils::WriteUint32LE(glb, 16, UINT32_C(0x4E4F534A)));
    glb[20] = '{';
    glb[21] = '}';
    assert(osgb_utils::IsValidGlb(glb));
    return glb;
}

void b3dm_wrapper_pads_inside_the_final_glb_chunk() {
    const std::string source_glb = make_unaligned_but_valid_glb();
    std::string b3dm;

    assert(osgb_utils::BuildB3dmFromGlb(source_glb, b3dm));

    std::uint32_t b3dm_length = 0;
    std::uint32_t feature_json_length = 0;
    assert(osgb_utils::ReadUint32LE(b3dm, 8, b3dm_length));
    assert(osgb_utils::ReadUint32LE(b3dm, 12, feature_json_length));
    assert(b3dm_length == b3dm.size());

    const std::size_t glb_offset = 28 + feature_json_length;
    assert(glb_offset % 8 == 0);
    const std::string_view wrapped_glb(b3dm.data() + glb_offset,
                                       b3dm.size() - glb_offset);
    assert(wrapped_glb.size() == 32);
    assert(osgb_utils::IsValidGlb(wrapped_glb));

    std::uint32_t declared_glb_length = 0;
    std::uint32_t final_chunk_length = 0;
    assert(osgb_utils::ReadUint32LE(wrapped_glb, 8, declared_glb_length));
    assert(osgb_utils::ReadUint32LE(wrapped_glb, 12, final_chunk_length));
    assert(declared_glb_length == wrapped_glb.size());
    assert(final_chunk_length == 12);
    assert(wrapped_glb.substr(28) == "    ");
}


std::string make_glb_with_final_bin_chunk_at_four_mod_eight() {
    // Header 12 + JSON chunk 12 + BIN chunk 12 = 36 bytes (4 mod 8).
    std::string glb(36, '\0');
    glb.replace(0, 4, "glTF");
    assert(osgb_utils::WriteUint32LE(glb, 4, 2));
    assert(osgb_utils::WriteUint32LE(glb, 8, 36));
    assert(osgb_utils::WriteUint32LE(glb, 12, 4));
    assert(osgb_utils::WriteUint32LE(glb, 16, UINT32_C(0x4E4F534A)));
    glb[20] = '{';
    glb[21] = '}';
    glb[22] = ' ';
    glb[23] = ' ';
    assert(osgb_utils::WriteUint32LE(glb, 24, 4));
    assert(osgb_utils::WriteUint32LE(glb, 28, UINT32_C(0x004E4942)));
    glb[32] = 1;
    glb[33] = 2;
    glb[34] = 3;
    glb[35] = 4;
    assert(osgb_utils::IsValidGlb(glb));
    return glb;
}

void b3dm_wrapper_does_not_overpad_the_final_bin_chunk() {
    const std::string source_glb = make_glb_with_final_bin_chunk_at_four_mod_eight();
    std::string b3dm;
    assert(osgb_utils::BuildB3dmFromGlb(source_glb, b3dm));

    std::uint32_t feature_json_length = 0;
    assert(osgb_utils::ReadUint32LE(b3dm, 12, feature_json_length));
    const std::size_t glb_offset = 28 + feature_json_length;
    const std::string_view wrapped_glb(b3dm.data() + glb_offset,
                                       b3dm.size() - glb_offset);
    assert(osgb_utils::IsValidGlb(wrapped_glb));

    // The original BIN payload remains exactly four bytes. Adding four more
    // bytes directly to it could exceed glTF's maximum three bytes of BIN
    // padding relative to buffers[0].byteLength.
    std::uint32_t bin_length = 0;
    assert(osgb_utils::ReadUint32LE(wrapped_glb, 24, bin_length));
    assert(bin_length == 4);

    // A 4-byte custom padding chunk (8-byte header + 4-byte payload) changes
    // 36 bytes into 48 without modifying the BIN chunk's declared length.
    assert(wrapped_glb.size() == 48);
    std::uint32_t padding_chunk_length = 0;
    std::uint32_t padding_chunk_type = 0;
    assert(osgb_utils::ReadUint32LE(wrapped_glb, 36, padding_chunk_length));
    assert(osgb_utils::ReadUint32LE(wrapped_glb, 40, padding_chunk_type));
    assert(padding_chunk_length == 4);
    assert(padding_chunk_type != UINT32_C(0x004E4942));
    assert(padding_chunk_type != UINT32_C(0x4E4F534A));
}

void percent_encodes_b3dm_uri_path_segments_without_changing_names() {
    assert(osgb_utils::PercentEncodeUriPathSegment("Tile #1%?.中.b3dm") ==
           "Tile%20%231%25%3F.%E4%B8%AD.b3dm");
    assert(osgb_utils::PercentEncodeUriPathSegment("nested/name.b3dm") ==
           "nested%2Fname.b3dm");
}


void rejects_textured_material_without_required_texcoords() {
    tinygltf::Model model;
    model.textures.resize(1);
    model.accessors.resize(1);
    tinygltf::Material material;
    material.pbrMetallicRoughness.baseColorTexture.index = 0;
    model.materials.push_back(material);
    tinygltf::Mesh mesh;
    tinygltf::Primitive primitive;
    primitive.material = 0;
    mesh.primitives.push_back(primitive);
    model.meshes.push_back(mesh);

    assert(!osgb_utils::HasValidTexturedPrimitiveBindings(model));

    model.meshes[0].primitives[0].attributes["TEXCOORD_0"] = 0;
    assert(osgb_utils::HasValidTexturedPrimitiveBindings(model));
}

} // namespace

int main() {
    root_coordinate_failure_is_fatal();
    nested_coordinate_failure_overrides_parent_success();
    pruned_child_is_not_a_coordinate_failure();
    glb_coordinate_failure_is_fatal();
    validates_geometric_error_scale();
    creates_deterministic_local_b3dm_names();
    writes_little_endian_u32_without_alignment_assumptions();
    validates_glb_magic_and_declared_length();
    validates_b3dm_structure_and_selects_complete_candidates();
    selects_complete_b3dm_bytes_and_preserves_baseline_bounds();
    orchestrates_one_load_shared_capability_and_baseline_bounds();
    skips_second_build_when_no_optimization_is_requested();
    recovers_optimized_candidate_failures_to_valid_baseline();
    rejects_load_baseline_and_bounds_failures();
    rejects_corrupt_b3dm_and_embedded_glb_ranges();
    rejects_malformed_json_and_duplicate_core_chunks();
    b3dm_wrapper_pads_inside_the_final_glb_chunk();
    b3dm_wrapper_does_not_overpad_the_final_bin_chunk();
    percent_encodes_b3dm_uri_path_segments_without_changing_names();
    rejects_textured_material_without_required_texcoords();
    return 0;
}

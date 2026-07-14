#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace tinygltf {
class Model;
}

namespace osgb_utils {

// Tree construction must distinguish an intentionally empty/pruned branch from
// a coordinate failure. Only the former may be skipped by a recursive parent.
enum class OsgbBuildStatus {
    Success,
    PrunedOrEmpty,
    CoordinateFailure,
    SourceFailure
};

constexpr OsgbBuildStatus StatusFromCoordinateVisitor(bool failed) noexcept {
    return failed ? OsgbBuildStatus::CoordinateFailure
                  : OsgbBuildStatus::Success;
}

constexpr OsgbBuildStatus MergeRecursiveBuildStatus(
    OsgbBuildStatus aggregate, OsgbBuildStatus child) noexcept {
    if (aggregate == OsgbBuildStatus::CoordinateFailure ||
        child == OsgbBuildStatus::CoordinateFailure) {
        return OsgbBuildStatus::CoordinateFailure;
    }
    if (aggregate == OsgbBuildStatus::SourceFailure ||
        child == OsgbBuildStatus::SourceFailure) {
        return OsgbBuildStatus::SourceFailure;
    }
    if (aggregate == OsgbBuildStatus::Success ||
        child == OsgbBuildStatus::Success) {
        return OsgbBuildStatus::Success;
    }
    return OsgbBuildStatus::PrunedOrEmpty;
}

constexpr bool ShouldAbortConversion(OsgbBuildStatus status) noexcept {
    return status == OsgbBuildStatus::CoordinateFailure ||
           status == OsgbBuildStatus::SourceFailure;
}

bool IsValidErrorScale(double value) noexcept;

std::string MakeStableB3dmName(std::string_view source_path,
                               int node_type,
                               std::uint64_t sequence);

bool WriteUint32LE(std::string& buffer,
                   std::size_t offset,
                   std::uint32_t value) noexcept;

bool ReadUint32LE(std::string_view buffer,
                  std::size_t offset,
                  std::uint32_t& value) noexcept;

bool IsValidGlb(std::string_view buffer) noexcept;

// Wrap a complete GLB in B3DM. Any 8-byte alignment padding is added inside
// the GLB's final chunk and reflected in both GLB length fields.
bool BuildB3dmFromGlb(std::string_view glb, std::string& b3dm);

enum class B3dmCandidateChoice {
    InvalidBaseline,
    Baseline,
    Optimized
};

// Build and validate a complete B3DM. Allocation failures become a clean
// candidate failure at this noexcept boundary.
bool WrapGlbAsB3dm(std::string_view glb, std::string& output) noexcept;

// Validate the complete B3DM and embedded-GLB byte layout without parsing JSON.
bool IsValidB3dm(std::string_view buffer) noexcept;

// Compare complete containers, including tables and padding. Baseline validity
// is mandatory; optimized wins only when valid and no larger.
B3dmCandidateChoice ChooseB3dmCandidate(
    std::string_view baseline,
    std::string_view optimized) noexcept;

// Encode one URI path segment byte-for-byte while leaving the disk name intact.
std::string PercentEncodeUriPathSegment(std::string_view segment);

// Reject any primitive whose textured material requires a TEXCOORD_n attribute
// that the primitive does not expose.
bool HasValidTexturedPrimitiveBindings(const tinygltf::Model& model);

} // namespace osgb_utils

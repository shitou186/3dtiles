#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>

namespace tinygltf {
class Model;
class Node;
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

// Source vertices remain Z-up. Direct 3D Tiles 1.1 glTF content needs this
// root transform so glTF is Y-up before the runtime converts it back to Z-up.
void ConfigureGltfRootNodeForZUpSource(
    tinygltf::Node& node,
    bool write_y_up_transform);

std::string MakeStableB3dmName(std::string_view source_path,
                               int node_type,
                               std::uint64_t sequence);

std::string MakeStableTileName(std::string_view source_path,
                               int node_type,
                               std::uint64_t sequence,
                               bool is_gltf);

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

// Bounds accompany the baseline candidate because optimized accessors may be
// quantized or simplified. Tileset placement must remain tied to the original
// loaded geometry regardless of which complete B3DM byte string wins.
struct B3dmBounds {
    std::array<double, 3> min{};
    std::array<double, 3> max{};
};

struct B3dmSelectionResult {
    B3dmCandidateChoice choice = B3dmCandidateChoice::InvalidBaseline;
    std::string bytes;
    B3dmBounds bounds;
};

// Select only after both GLBs have been wrapped as complete, aligned B3DM
// containers. An empty, invalid, or larger optimized candidate recovers to the
// valid baseline. Inputs are accepted by value so the selected bytes can move
// into the result without a second full-tile copy.
bool SelectCompleteB3dm(std::string baseline,
                        std::string optimized,
                        const B3dmBounds& baseline_bounds,
                        B3dmSelectionResult& output) noexcept;

// Request options are also passed to each injected GLB build. The orchestration
// seam forces all three optimization fields off for its mandatory baseline and
// preserves the requested unlit policy for both candidates.
struct B3dmBuildRequest {
    bool enable_texture_compress = false;
    bool enable_simplify = false;
    bool enable_draco = false;
    bool enable_unlit = true;
};

using B3dmLoadCallback = std::function<bool()>;
using B3dmGlbBuildCallback = std::function<bool(
    const B3dmBuildRequest& options,
    bool enable_ktx2_candidates,
    std::string& glb,
    B3dmBounds& bounds)>;

// Orchestrate one tile without depending on OSG. Production injects one loader
// plus a builder that captures the same LoadedOsgTile and texture cache; tests
// inject deterministic callbacks to verify calls, options, fallback and bounds.
// Baseline failure is fatal. Every optimized failure is recoverable, and size
// selection always compares complete validated B3DM containers.
bool BuildAndSelectB3dm(const B3dmBuildRequest& request,
                        const B3dmLoadCallback& load,
                        const B3dmGlbBuildCallback& build_glb,
                        B3dmSelectionResult& output) noexcept;

// Encode one URI path segment byte-for-byte while leaving the disk name intact.
std::string PercentEncodeUriPathSegment(std::string_view segment);

// Reject any primitive whose textured material requires a TEXCOORD_n attribute
// that the primitive does not expose.
bool HasValidTexturedPrimitiveBindings(const tinygltf::Model& model);

} // namespace osgb_utils

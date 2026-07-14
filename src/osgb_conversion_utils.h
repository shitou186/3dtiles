#pragma once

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

} // namespace osgb_utils

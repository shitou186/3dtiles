#include "osgb_conversion_utils.h"

#include <cassert>

namespace {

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

} // namespace

int main() {
    root_coordinate_failure_is_fatal();
    nested_coordinate_failure_overrides_parent_success();
    pruned_child_is_not_a_coordinate_failure();
    glb_coordinate_failure_is_fatal();
    return 0;
}

#pragma once

#include "mesh_processor.h"

#include <functional>

#include <osg/Geometry>
#include <osg/Vec3f>

namespace tinygltf {
class Buffer;
class Model;
}

namespace osgb_gltf_writer {

// The writer owns no model data. A caller can append several OSG geometries to
// the same glTF model while accumulating one tile-local bounding box.
struct BuildState {
    tinygltf::Buffer* buffer = nullptr;
    tinygltf::Model* model = nullptr;
    osg::Vec3f point_max = osg::Vec3f(-1e38f, -1e38f, -1e38f);
    osg::Vec3f point_min = osg::Vec3f(1e38f, 1e38f, 1e38f);
};

struct Options {
    bool enable_simplification = false;
    bool enable_draco = false;
};

// Tests can replace only candidate construction; serialization and fallback
// still run through the production writer. Production callers leave this null.
struct CandidateHooks {
    std::function<PrimitiveSimplificationResult(
        const osg::Geometry&, const NormalizedPrimitive&,
        const SimplificationParams&)> simplify;
    std::function<DracoPrimitiveResult(
        const osg::Geometry&, const std::vector<std::uint32_t>&,
        const DracoCompressionParams&)> compress;
};

// Appends one glTF primitive per source PrimitiveSet, in source order. Candidate
// failures are local: they select that primitive's original uncompressed path
// and never discard or rewrite sibling primitive state.
bool WriteGeometry(const osg::Geometry& geometry,
                   BuildState& state,
                   const Options& options,
                   bool& has_draco,
                   const CandidateHooks* hooks = nullptr);

} // namespace osgb_gltf_writer

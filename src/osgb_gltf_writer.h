#pragma once

#include "mesh_processor.h"

#include <cstddef>
#include <functional>
#include <vector>

#include <osg/Geometry>
#include <osg/Vec3f>

namespace osg {
class Texture;
}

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

// Empty OSG placeholders have no renderable content and are intentionally a
// no-op. Nonempty malformed PrimitiveSets are not classified as empty and must
// continue through the writer's strict validation path.
bool HasPrimitiveContent(const osg::PrimitiveSet& primitive) noexcept;

// Texture order is also material order in the OSGB tile builder. Null or
// missing textures have no material and return -1.
int ResolveTextureMaterialIndex(
    const std::vector<osg::Texture*>& textures,
    const osg::Texture* texture) noexcept;

// Assigns one material only to [primitive_begin, primitive_end) in one mesh.
// Invalid mesh/range/material inputs return false without modifying the model.
bool AssignMaterialToPrimitiveRange(
    tinygltf::Model& model,
    std::size_t mesh_index,
    std::size_t primitive_begin,
    std::size_t primitive_end,
    int material_index) noexcept;

// Appends one glTF primitive per nonempty source PrimitiveSet, in source order.
// Empty-only Geometry is a successful no-op so the tile-level empty check can
// decide whether the complete tile is valid. Candidate failures remain local;
// malformed source data fails this Geometry transaction. When requested,
// emitted_source_modes receives exactly one source GLenum for every appended
// primitive, in the same order.
bool WriteGeometry(const osg::Geometry& geometry,
                   BuildState& state,
                   const Options& options,
                   bool& has_draco,
                   const CandidateHooks* hooks = nullptr,
                   std::vector<GLenum>* emitted_source_modes = nullptr);

} // namespace osgb_gltf_writer

#include "osgb_gltf_writer.h"

#include <tiny_gltf.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <type_traits>
#include <utility>
#include <vector>

namespace osgb_gltf_writer {
namespace {

struct SharedAccessors {
    int position = -1;
    int normal = -1;
    int texcoord = -1;
};

void AlignBuffer(std::vector<unsigned char>& data) {
    while ((data.size() & 3U) != 0U) {
        data.push_back(0);
    }
}

template <typename T>
void AppendValue(std::vector<unsigned char>& data, const T& value) {
    static_assert(std::is_trivially_copyable_v<T>);
    const auto* bytes = reinterpret_cast<const unsigned char*>(&value);
    data.insert(data.end(), bytes, bytes + sizeof(T));
}

bool IsFinite(const osg::Vec3f& value) {
    return std::isfinite(value.x()) && std::isfinite(value.y()) &&
           std::isfinite(value.z());
}

void ExpandBounds(osg::Vec3f& maximum, osg::Vec3f& minimum,
                  const osg::Vec3f& value) {
    maximum.x() = std::max(maximum.x(), value.x());
    maximum.y() = std::max(maximum.y(), value.y());
    maximum.z() = std::max(maximum.z(), value.z());
    minimum.x() = std::min(minimum.x(), value.x());
    minimum.y() = std::min(minimum.y(), value.y());
    minimum.z() = std::min(minimum.z(), value.z());
}

int IndexComponentType(std::uint32_t maximum) {
    if (maximum <= std::numeric_limits<std::uint8_t>::max()) {
        return TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    }
    if (maximum <= std::numeric_limits<std::uint16_t>::max()) {
        return TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT;
    }
    return TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT;
}

int AddIndexAccessor(const std::vector<std::uint32_t>& indices,
                     BuildState& state, bool placeholder) {
    if (indices.empty()) {
        return -1;
    }
    const auto [minimum_it, maximum_it] =
        std::minmax_element(indices.begin(), indices.end());
    const int component_type = IndexComponentType(*maximum_it);

    tinygltf::Accessor accessor;
    accessor.type = TINYGLTF_TYPE_SCALAR;
    accessor.componentType = component_type;
    accessor.count = indices.size();
    accessor.minValues = {static_cast<double>(*minimum_it)};
    accessor.maxValues = {static_cast<double>(*maximum_it)};

    if (!placeholder) {
        AlignBuffer(state.buffer->data);
        const std::size_t byte_offset = state.buffer->data.size();
        if (component_type == TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE) {
            for (std::uint32_t index : indices) {
                AppendValue(state.buffer->data,
                            static_cast<std::uint8_t>(index));
            }
        } else if (component_type == TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT) {
            for (std::uint32_t index : indices) {
                AppendValue(state.buffer->data,
                            static_cast<std::uint16_t>(index));
            }
        } else {
            for (std::uint32_t index : indices) {
                AppendValue(state.buffer->data, index);
            }
        }
        const std::size_t byte_length = state.buffer->data.size() - byte_offset;
        tinygltf::BufferView view;
        view.buffer = 0;
        view.byteOffset = byte_offset;
        view.byteLength = byte_length;
        view.target = TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER;
        accessor.bufferView = static_cast<int>(state.model->bufferViews.size());
        state.model->bufferViews.push_back(view);
        AlignBuffer(state.buffer->data);
    } else {
        accessor.bufferView = -1;
    }

    const int index = static_cast<int>(state.model->accessors.size());
    state.model->accessors.push_back(accessor);
    return index;
}

template <typename Array, typename ValueWriter>
int AddArrayAccessor(const Array& values, std::size_t begin, std::size_t count,
                     int type, std::size_t component_count,
                     int target, BuildState& state, ValueWriter write_value,
                     std::vector<double> minimum = {},
                     std::vector<double> maximum = {}) {
    if (count == 0 || begin > values.size() || count > values.size() - begin) {
        return -1;
    }
    AlignBuffer(state.buffer->data);
    const std::size_t byte_offset = state.buffer->data.size();
    for (std::size_t index = begin; index < begin + count; ++index) {
        write_value(values[index], state.buffer->data);
    }
    const std::size_t byte_length = state.buffer->data.size() - byte_offset;
    if (byte_length != count * component_count * sizeof(float)) {
        return -1;
    }

    tinygltf::BufferView view;
    view.buffer = 0;
    view.byteOffset = byte_offset;
    view.byteLength = byte_length;
    view.target = target;
    const int view_index = static_cast<int>(state.model->bufferViews.size());
    state.model->bufferViews.push_back(view);
    AlignBuffer(state.buffer->data);

    tinygltf::Accessor accessor;
    accessor.bufferView = view_index;
    accessor.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accessor.count = count;
    accessor.type = type;
    accessor.minValues = std::move(minimum);
    accessor.maxValues = std::move(maximum);
    const int accessor_index = static_cast<int>(state.model->accessors.size());
    state.model->accessors.push_back(std::move(accessor));
    return accessor_index;
}

int AddPositionAccessor(const osg::Vec3Array& positions,
                        std::size_t begin, std::size_t count,
                        BuildState& state) {
    osg::Vec3f minimum(1e38f, 1e38f, 1e38f);
    osg::Vec3f maximum(-1e38f, -1e38f, -1e38f);
    for (std::size_t index = begin; index < begin + count; ++index) {
        if (!IsFinite(positions[index])) {
            return -1;
        }
        ExpandBounds(maximum, minimum, positions[index]);
    }
    const int accessor = AddArrayAccessor(
        positions, begin, count, TINYGLTF_TYPE_VEC3, 3,
        TINYGLTF_TARGET_ARRAY_BUFFER, state,
        [](const osg::Vec3f& value, std::vector<unsigned char>& data) {
            AppendValue(data, value.x());
            AppendValue(data, value.y());
            AppendValue(data, value.z());
        },
        {minimum.x(), minimum.y(), minimum.z()},
        {maximum.x(), maximum.y(), maximum.z()});
    if (accessor >= 0) {
        ExpandBounds(state.point_max, state.point_min, minimum);
        ExpandBounds(state.point_max, state.point_min, maximum);
    }
    return accessor;
}

int AddNormalAccessor(const osg::Vec3Array& normals,
                      std::size_t begin, std::size_t count,
                      BuildState& state) {
    return AddArrayAccessor(
        normals, begin, count, TINYGLTF_TYPE_VEC3, 3,
        TINYGLTF_TARGET_ARRAY_BUFFER, state,
        [](osg::Vec3f value, std::vector<unsigned char>& data) {
            if (!IsFinite(value) || value.length2() < 1e-8f) {
                value.set(0.0f, 0.0f, 1.0f);
            } else {
                value.normalize();
            }
            AppendValue(data, value.x());
            AppendValue(data, value.y());
            AppendValue(data, value.z());
        });
}

int AddTexcoordAccessor(const osg::Vec2Array& texcoords,
                        std::size_t begin, std::size_t count,
                        BuildState& state) {
    for (std::size_t index = begin; index < begin + count; ++index) {
        if (!std::isfinite(texcoords[index].x()) ||
            !std::isfinite(texcoords[index].y())) {
            return -1;
        }
    }
    return AddArrayAccessor(
        texcoords, begin, count, TINYGLTF_TYPE_VEC2, 2,
        TINYGLTF_TARGET_ARRAY_BUFFER, state,
        [](const osg::Vec2f& value, std::vector<unsigned char>& data) {
            AppendValue(data, value.x());
            AppendValue(data, value.y());
        });
}

int AddPlaceholderAccessor(std::size_t count, int type,
                           std::vector<double> minimum,
                           std::vector<double> maximum,
                           BuildState& state) {
    if (count == 0) {
        return -1;
    }
    tinygltf::Accessor accessor;
    accessor.bufferView = -1;
    accessor.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    accessor.count = count;
    accessor.type = type;
    accessor.minValues = std::move(minimum);
    accessor.maxValues = std::move(maximum);
    const int index = static_cast<int>(state.model->accessors.size());
    state.model->accessors.push_back(std::move(accessor));
    return index;
}

bool OriginalIndices(const osg::PrimitiveSet& primitive,
                     std::vector<std::uint32_t>& indices) {
    indices.clear();
    if (primitive.getType() == osg::PrimitiveSet::DrawArraysPrimitiveType) {
        return true;
    }
    indices.reserve(primitive.getNumIndices());
    for (unsigned int index = 0; index < primitive.getNumIndices(); ++index) {
        indices.push_back(primitive.index(index));
    }
    return !indices.empty();
}

int GltfMode(GLenum mode) {
    switch (mode) {
    case GL_POINTS: return TINYGLTF_MODE_POINTS;
    case GL_LINES: return TINYGLTF_MODE_LINE;
    case GL_LINE_LOOP: return TINYGLTF_MODE_LINE_LOOP;
    case GL_LINE_STRIP: return TINYGLTF_MODE_LINE_STRIP;
    case GL_TRIANGLES: return TINYGLTF_MODE_TRIANGLES;
    case GL_TRIANGLE_STRIP: return TINYGLTF_MODE_TRIANGLE_STRIP;
    case GL_TRIANGLE_FAN: return TINYGLTF_MODE_TRIANGLE_FAN;
    default: return -1;
    }
}

bool DrawArrayRange(const osg::PrimitiveSet& primitive,
                    std::size_t vertex_count,
                    std::size_t& begin, std::size_t& count) {
    if (primitive.getType() != osg::PrimitiveSet::DrawArraysPrimitiveType) {
        begin = 0;
        count = vertex_count;
        return true;
    }
    const auto* arrays = dynamic_cast<const osg::DrawArrays*>(&primitive);
    if (!arrays || arrays->getFirst() < 0 || arrays->getCount() <= 0) {
        return false;
    }
    begin = static_cast<std::size_t>(arrays->getFirst());
    count = static_cast<std::size_t>(arrays->getCount());
    return begin <= vertex_count && count <= vertex_count - begin;
}

bool AddBaselineAttributes(const osg::Geometry& geometry,
                           const osg::PrimitiveSet& primitive,
                           bool use_global_vertex_domain,
                           BuildState& state, SharedAccessors& shared,
                           tinygltf::Primitive& output) {
    const auto* positions =
        dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
    if (!positions || positions->empty()) {
        return false;
    }
    std::size_t begin = 0;
    std::size_t count = 0;
    if (use_global_vertex_domain) {
        count = positions->size();
    } else if (!DrawArrayRange(
                   primitive, positions->size(), begin, count)) {
        return false;
    }
    const bool can_share =
        primitive.getType() != osg::PrimitiveSet::DrawArraysPrimitiveType;
    int position = can_share ? shared.position : -1;
    if (position < 0) {
        position = AddPositionAccessor(*positions, begin, count, state);
        if (can_share) shared.position = position;
    }
    if (position < 0) return false;
    output.attributes["POSITION"] = position;

    const auto* normals =
        dynamic_cast<const osg::Vec3Array*>(geometry.getNormalArray());
    if (normals && normals->size() == positions->size()) {
        int normal = can_share ? shared.normal : -1;
        if (normal < 0) {
            normal = AddNormalAccessor(*normals, begin, count, state);
            if (can_share) shared.normal = normal;
        }
        if (normal < 0) return false;
        output.attributes["NORMAL"] = normal;
    }

    const auto* texcoords =
        dynamic_cast<const osg::Vec2Array*>(geometry.getTexCoordArray(0));
    if (texcoords && texcoords->size() == positions->size()) {
        int texcoord = can_share ? shared.texcoord : -1;
        if (texcoord < 0) {
            texcoord = AddTexcoordAccessor(*texcoords, begin, count, state);
            if (can_share) shared.texcoord = texcoord;
        }
        if (texcoord < 0) return false;
        output.attributes["TEXCOORD_0"] = texcoord;
    }
    return true;
}

bool AddDracoPrimitive(const DracoPrimitiveResult& draco,
                       BuildState& state, tinygltf::Primitive& output) {
    if (draco.decision != DracoDecision::Adopted || draco.data.empty() ||
        draco.point_count == 0 || draco.local_triangle_indices.empty() ||
        draco.local_triangle_indices.size() % 3 != 0 ||
        draco.position_attribute_id < 0 ||
        !IsFinite(draco.position_min) || !IsFinite(draco.position_max) ||
        draco.position_min.x() > draco.position_max.x() ||
        draco.position_min.y() > draco.position_max.y() ||
        draco.position_min.z() > draco.position_max.z() ||
        std::any_of(draco.local_triangle_indices.begin(),
                    draco.local_triangle_indices.end(),
                    [&draco](std::uint32_t index) {
                        return index >= draco.point_count;
                    })) {
        return false;
    }
    // All structural rejection happens above. From this point only allocation
    // can fail; TryAddDracoPrimitive owns the size snapshots needed to roll
    // that exception back before selecting the primitive-local baseline.
    AlignBuffer(state.buffer->data);
    const std::size_t byte_offset = state.buffer->data.size();
    state.buffer->data.insert(state.buffer->data.end(),
                              draco.data.begin(), draco.data.end());
    tinygltf::BufferView view;
    view.buffer = 0;
    view.byteOffset = byte_offset;
    view.byteLength = draco.data.size();
    const int view_index = static_cast<int>(state.model->bufferViews.size());
    state.model->bufferViews.push_back(view);
    AlignBuffer(state.buffer->data);

    output.indices = AddIndexAccessor(
        draco.local_triangle_indices, state, true);
    const int position = AddPlaceholderAccessor(
        draco.point_count, TINYGLTF_TYPE_VEC3,
        {draco.position_min.x(), draco.position_min.y(), draco.position_min.z()},
        {draco.position_max.x(), draco.position_max.y(), draco.position_max.z()},
        state);
    if (output.indices < 0 || position < 0) {
        return false;
    }
    output.attributes["POSITION"] = position;
    tinygltf::Value::Object attributes;
    attributes["POSITION"] = tinygltf::Value(draco.position_attribute_id);

    if (draco.normal_attribute_id >= 0) {
        const int normal = AddPlaceholderAccessor(
            draco.point_count, TINYGLTF_TYPE_VEC3, {}, {}, state);
        if (normal < 0) return false;
        output.attributes["NORMAL"] = normal;
        attributes["NORMAL"] = tinygltf::Value(draco.normal_attribute_id);
    }
    if (draco.texcoord_attribute_id >= 0) {
        const int texcoord = AddPlaceholderAccessor(
            draco.point_count, TINYGLTF_TYPE_VEC2, {}, {}, state);
        if (texcoord < 0) return false;
        output.attributes["TEXCOORD_0"] = texcoord;
        attributes["TEXCOORD_0"] =
            tinygltf::Value(draco.texcoord_attribute_id);
    }

    tinygltf::Value::Object extension;
    extension["bufferView"] = tinygltf::Value(view_index);
    extension["attributes"] = tinygltf::Value(attributes);
    output.extensions["KHR_draco_mesh_compression"] =
        tinygltf::Value(extension);
    output.mode = TINYGLTF_MODE_TRIANGLES;
    ExpandBounds(state.point_max, state.point_min, draco.position_min);
    ExpandBounds(state.point_max, state.point_min, draco.position_max);
    return true;
}

bool TryAddDracoPrimitive(const DracoPrimitiveResult& draco,
                          BuildState& state,
                          tinygltf::Primitive& output) {
    const std::size_t buffer_size = state.buffer->data.size();
    const std::size_t view_count = state.model->bufferViews.size();
    const std::size_t accessor_count = state.model->accessors.size();
    const osg::Vec3f old_maximum = state.point_max;
    const osg::Vec3f old_minimum = state.point_min;
    try {
        if (AddDracoPrimitive(draco, state, output)) {
            return true;
        }
    } catch (...) {
        // Candidate payloads are optional; allocation failure must not make an
        // otherwise serializable source PrimitiveSet disappear.
    }

    // A primitive candidate is a transaction over append-only glTF arrays.
    // Reverting their exact sizes also prevents placeholder accessors or an
    // orphan bufferView from leaking into a sibling primitive.
    state.buffer->data.resize(buffer_size);
    state.model->bufferViews.resize(view_count);
    state.model->accessors.resize(accessor_count);
    state.point_max = old_maximum;
    state.point_min = old_minimum;
    output = tinygltf::Primitive();
    output.material = -1;
    return false;
}

PrimitiveSimplificationResult MakeSimplificationCandidate(
    const osg::Geometry& geometry, const NormalizedPrimitive& primitive,
    const SimplificationParams& params, const CandidateHooks* hooks) {
    if (hooks && hooks->simplify) {
        return hooks->simplify(geometry, primitive, params);
    }
    return SimplifyPrimitiveCandidate(geometry, primitive, params);
}

DracoPrimitiveResult MakeDracoCandidate(
    const osg::Geometry& geometry,
    const std::vector<std::uint32_t>& indices,
    const DracoCompressionParams& params, const CandidateHooks* hooks) {
    if (hooks && hooks->compress) {
        return hooks->compress(geometry, indices, params);
    }
    return CompressPrimitiveCandidate(geometry, indices, params);
}

} // namespace

bool HasPrimitiveContent(const osg::PrimitiveSet& primitive) noexcept {
    if (primitive.getType() ==
        osg::PrimitiveSet::DrawArraysPrimitiveType) {
        const auto* arrays = dynamic_cast<const osg::DrawArrays*>(&primitive);
        // A type/cast disagreement is structural corruption, not an empty
        // placeholder. Leave it on the strict writer path so it cannot vanish.
        return !arrays || arrays->getCount() > 0;
    }
    return primitive.getNumIndices() > 0;
}

int ResolveTextureMaterialIndex(
    const std::vector<osg::Texture*>& textures,
    const osg::Texture* texture) noexcept {
    if (!texture) return -1;
    const auto found = std::find(textures.begin(), textures.end(), texture);
    if (found == textures.end()) return -1;
    const auto index = std::distance(textures.begin(), found);
    if (index > std::numeric_limits<int>::max()) return -1;
    return static_cast<int>(index);
}

bool AssignMaterialToPrimitiveRange(
    tinygltf::Model& model,
    std::size_t mesh_index,
    std::size_t primitive_begin,
    std::size_t primitive_end,
    int material_index) noexcept {
    if (material_index < 0 || mesh_index >= model.meshes.size()) return false;
    auto& primitives = model.meshes[mesh_index].primitives;
    if (primitive_begin > primitive_end ||
        primitive_end > primitives.size()) return false;
    for (std::size_t index = primitive_begin;
         index < primitive_end; ++index) {
        primitives[index].material = material_index;
    }
    return true;
}

bool WriteGeometry(const osg::Geometry& geometry,
                   BuildState& state,
                   const Options& options,
                   bool& has_draco,
                   const CandidateHooks* hooks,
                   std::vector<GLenum>* emitted_source_modes) {
    has_draco = false;
    if (emitted_source_modes) emitted_source_modes->clear();
    if (!state.buffer || !state.model || state.model->meshes.empty()) {
        return false;
    }
    const auto* positions =
        dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
    if (!positions || positions->empty()) {
        return false;
    }


    const std::size_t old_buffer_size = state.buffer->data.size();
    const std::size_t old_view_count = state.model->bufferViews.size();
    const std::size_t old_accessor_count = state.model->accessors.size();
    const std::size_t old_primitive_count =
        state.model->meshes.back().primitives.size();
    const osg::Vec3f old_maximum = state.point_max;
    const osg::Vec3f old_minimum = state.point_min;
    const auto fail_geometry = [&]() {
        // One Geometry append is transactional. A strict source failure must
        // not expose half-written bytes/accessors/primitives as a valid model,
        // while earlier successful Geometry objects remain intact.
        state.buffer->data.resize(old_buffer_size);
        state.model->bufferViews.resize(old_view_count);
        state.model->accessors.resize(old_accessor_count);
        state.model->meshes.back().primitives.resize(old_primitive_count);
        state.point_max = old_maximum;
        state.point_min = old_minimum;
        has_draco = false;
        if (emitted_source_modes) emitted_source_modes->clear();
        return false;
    };
    SharedAccessors shared;
    for (unsigned int primitive_index = 0;
         primitive_index < geometry.getNumPrimitiveSets(); ++primitive_index) {
        const osg::PrimitiveSet* source =
            geometry.getPrimitiveSet(primitive_index);
        if (!source) return fail_geometry();

        if (!HasPrimitiveContent(*source)) continue;

        NormalizedPrimitive normalized;
        const PrimitiveConversionStatus conversion =
            ExtractTriangleIndices(source, positions->size(), normalized);
        const bool surface_candidate =
            conversion == PrimitiveConversionStatus::Unchanged ||
            conversion == PrimitiveConversionStatus::Converted;
        if (conversion == PrimitiveConversionStatus::Invalid) {
            // Empty content was handled above. Invalid here therefore means a
            // nonempty malformed stream (for example, incomplete TRIANGLES or
            // an out-of-range index) and must fail rather than fall back.
            return fail_geometry();
        }

        // Every decision/result is recreated in this loop. In particular, an
        // Invalid/NoSizeBenefit result cannot leave a bufferView or attribute
        // id that a later sibling primitive might accidentally inherit.
        bool simplification_adopted = false;
        std::vector<std::uint32_t> selected_triangles = normalized.indices;
        if (surface_candidate && options.enable_simplification) {
            try {
                SimplificationParams params;
                params.enable_simplification = true;
                const PrimitiveSimplificationResult simplified =
                    MakeSimplificationCandidate(
                        geometry, normalized, params, hooks);
                // Treat candidate output as untrusted at the writer boundary.
                // A malformed "Adopted" result must not turn one source
                // PrimitiveSet into an incomplete triangle stream or indices
                // outside this Geometry's shared global vertex domain.
                const bool valid_triangle_indices =
                    !simplified.indices.empty() &&
                    simplified.indices.size() % 3 == 0 &&
                    std::all_of(
                        simplified.indices.begin(), simplified.indices.end(),
                        [positions](std::uint32_t index) {
                            return index < positions->size();
                        });
                if (simplified.decision == SimplificationDecision::Adopted &&
                    valid_triangle_indices) {
                    selected_triangles = simplified.indices;
                    simplification_adopted = true;
                }
            } catch (...) {
                // Candidate generation is optional. The source PrimitiveSet is
                // immutable, so an exception safely selects this primitive's
                // baseline representation.
            }
        }

        DracoPrimitiveResult draco;
        if (surface_candidate && options.enable_draco) {
            try {
                DracoCompressionParams params;
                params.enable_compression = true;
                draco = MakeDracoCandidate(
                    geometry, selected_triangles, params, hooks);
            } catch (...) {
                draco.decision = DracoDecision::EncodeFailed;
            }
        }

        tinygltf::Primitive output;
        output.material = -1;
        const bool serialized_draco =
            draco.decision == DracoDecision::Adopted &&
            TryAddDracoPrimitive(draco, state, output);
        if (serialized_draco) {
            has_draco = true;
        } else {
            // Simplification changes topology, so its global triangle indices
            // must be serialized with TRIANGLES. Quads also require mandatory
            // normalization because glTF has no quad modes. Otherwise the
            // exact source DrawArrays/DrawElements mode and order are retained.
            const bool mandatory_normalization =
                source->getMode() == GL_QUADS ||
                source->getMode() == GL_QUAD_STRIP;
            if (simplification_adopted || mandatory_normalization) {
                if (!surface_candidate || selected_triangles.empty()) {
                    return fail_geometry();
                }
                output.indices =
                    AddIndexAccessor(selected_triangles, state, false);
                output.mode = TINYGLTF_MODE_TRIANGLES;
            } else {
                output.mode = GltfMode(source->getMode());
                if (output.mode < 0) return fail_geometry();
                std::vector<std::uint32_t> original_indices;
                if (!OriginalIndices(*source, original_indices)) {
                    return fail_geometry();
                }
                if (source->getType() ==
                    osg::PrimitiveSet::DrawArraysPrimitiveType) {
                    output.indices = -1;
                } else {
                    output.indices =
                        AddIndexAccessor(original_indices, state, false);
                    if (output.indices < 0) return fail_geometry();
                }
            }
            if (!AddBaselineAttributes(
                    geometry, *source,
                    simplification_adopted || mandatory_normalization,
                    state, shared, output)) {
                return fail_geometry();
            }
        }
        state.model->meshes.back().primitives.push_back(std::move(output));
        if (emitted_source_modes) {
            emitted_source_modes->push_back(source->getMode());
        }
    }
    return true;
}

} // namespace osgb_gltf_writer

#include "gltf_validation.h"
#include "osgb_gltf_writer.h"

#include <tiny_gltf.h>

#include <osg/Geometry>
#include <osg/PrimitiveSet>
#include <osg/Texture2D>

#include <cassert>
#include <cstdint>
#include <string>
#include <vector>

namespace {

osg::ref_ptr<osg::Geometry> make_mixed_geometry(bool add_third_primitive = false) {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec2Array> texcoords = new osg::Vec2Array();
    for (int i = 0; i < 12; ++i) {
        positions->push_back(osg::Vec3(
            static_cast<float>(i % 4), static_cast<float>(i / 4), 0.0f));
        normals->push_back(osg::Vec3(0.0f, 0.0f, 1.0f));
        texcoords->push_back(osg::Vec2(
            static_cast<float>(i % 4) / 3.0f,
            static_cast<float>(i / 4) / 2.0f));
    }
    geometry->setVertexArray(positions);
    geometry->setNormalArray(normals);
    geometry->setTexCoordArray(0, texcoords);

    osg::ref_ptr<osg::DrawElementsUInt> strip =
        new osg::DrawElementsUInt(GL_TRIANGLE_STRIP);
    for (std::uint32_t index : {0u, 1u, 4u, 5u}) {
        strip->push_back(index);
    }
    geometry->addPrimitiveSet(strip);

    osg::ref_ptr<osg::DrawElementsUInt> fan =
        new osg::DrawElementsUInt(GL_TRIANGLE_FAN);
    for (std::uint32_t index : {6u, 7u, 11u, 10u}) {
        fan->push_back(index);
    }
    geometry->addPrimitiveSet(fan);

    if (add_third_primitive) {
        osg::ref_ptr<osg::DrawElementsUInt> triangles =
            new osg::DrawElementsUInt(GL_TRIANGLES);
        for (std::uint32_t index : {1u, 2u, 5u, 2u, 6u, 5u}) {
            triangles->push_back(index);
        }
        geometry->addPrimitiveSet(triangles);
    }
    return geometry;
}

DracoPrimitiveResult adopted_draco(
    const std::vector<std::uint32_t>& indices, int attribute_base,
    unsigned char marker) {
    DracoPrimitiveResult result;
    result.decision = DracoDecision::Adopted;
    result.data = {marker, static_cast<unsigned char>(marker + 1),
                   static_cast<unsigned char>(marker + 2),
                   static_cast<unsigned char>(marker + 3)};
    result.local_triangle_indices.reserve(indices.size());
    for (std::size_t index = 0; index < indices.size(); ++index) {
        result.local_triangle_indices.push_back(static_cast<std::uint32_t>(index % 3));
    }
    result.source_vertex_indices = {0, 1, 2, 3};
    result.point_count = 4;
    result.position_attribute_id = attribute_base;
    result.normal_attribute_id = attribute_base + 1;
    result.texcoord_attribute_id = attribute_base + 2;
    result.position_min = osg::Vec3f(0.0f, 0.0f, 0.0f);
    result.position_max = osg::Vec3f(3.0f, 2.0f, 0.0f);
    return result;
}

const tinygltf::Value& draco_extension(const tinygltf::Primitive& primitive) {
    const auto found =
        primitive.extensions.find("KHR_draco_mesh_compression");
    assert(found != primitive.extensions.end());
    return found->second;
}

int extension_int(const tinygltf::Value& object, const char* key) {
    assert(object.IsObject());
    assert(object.Has(key));
    return object.Get(key).GetNumberAsInt();
}

void mixed_strip_and_fan_keep_independent_draco_state_and_order() {
    osg::ref_ptr<osg::Geometry> geometry = make_mixed_geometry();
    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{true, true};

    int compression_call = 0;
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.simplify = [](const osg::Geometry&, const NormalizedPrimitive& primitive,
                        const SimplificationParams&) {
        PrimitiveSimplificationResult result;
        result.decision = SimplificationDecision::Adopted;
        result.indices = primitive.indices;
        return result;
    };
    hooks.compress = [&compression_call](
                         const osg::Geometry&,
                         const std::vector<std::uint32_t>& indices,
                         const DracoCompressionParams&) {
        const int call = compression_call++;
        return adopted_draco(indices, call == 0 ? 10 : 20,
                             call == 0 ? 0x31 : 0x61);
    };

    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks));
    assert(has_draco);
    assert(compression_call == 2);
    assert(model.meshes[0].primitives.size() == 2);

    const tinygltf::Primitive& strip = model.meshes[0].primitives[0];
    const tinygltf::Primitive& fan = model.meshes[0].primitives[1];
    assert(strip.mode == TINYGLTF_MODE_TRIANGLES);
    assert(fan.mode == TINYGLTF_MODE_TRIANGLES);
    const tinygltf::Value& strip_draco = draco_extension(strip);
    const tinygltf::Value& fan_draco = draco_extension(fan);
    const int strip_view = extension_int(strip_draco, "bufferView");
    const int fan_view = extension_int(fan_draco, "bufferView");
    assert(strip_view != fan_view);
    assert(extension_int(strip_draco.Get("attributes"), "POSITION") == 10);
    assert(extension_int(strip_draco.Get("attributes"), "NORMAL") == 11);
    assert(extension_int(strip_draco.Get("attributes"), "TEXCOORD_0") == 12);
    assert(extension_int(fan_draco.Get("attributes"), "POSITION") == 20);
    assert(extension_int(fan_draco.Get("attributes"), "NORMAL") == 21);
    assert(extension_int(fan_draco.Get("attributes"), "TEXCOORD_0") == 22);

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void invalid_and_no_size_benefit_candidates_fall_back_locally() {
    osg::ref_ptr<osg::Geometry> geometry = make_mixed_geometry(true);
    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{false, true};

    int compression_call = 0;
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.compress = [&compression_call](
                         const osg::Geometry&,
                         const std::vector<std::uint32_t>& indices,
                         const DracoCompressionParams&) {
        DracoPrimitiveResult result;
        if (compression_call == 0) {
            result = adopted_draco(indices, 30, 0x71);
        } else if (compression_call == 1) {
            result.decision = DracoDecision::Invalid;
        } else {
            result.decision = DracoDecision::NoSizeBenefit;
        }
        ++compression_call;
        return result;
    };

    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks));
    assert(has_draco);
    assert(compression_call == 3);
    assert(model.meshes[0].primitives.size() == 3);
    assert(model.meshes[0].primitives[0].extensions.count(
               "KHR_draco_mesh_compression") == 1);

    // Candidate failure must preserve the exact source topology and index
    // stream for only that primitive; it must not reuse primitive 0's
    // bufferless Draco accessors or extension state.
    const tinygltf::Primitive& invalid_fan = model.meshes[0].primitives[1];
    assert(invalid_fan.extensions.count("KHR_draco_mesh_compression") == 0);
    assert(invalid_fan.mode == TINYGLTF_MODE_TRIANGLE_FAN);
    assert(invalid_fan.indices >= 0);
    assert(model.accessors[invalid_fan.indices].count == 4);
    assert(model.accessors[invalid_fan.attributes.at("POSITION")].bufferView >= 0);

    const tinygltf::Primitive& no_benefit = model.meshes[0].primitives[2];
    assert(no_benefit.extensions.count("KHR_draco_mesh_compression") == 0);
    assert(no_benefit.mode == TINYGLTF_MODE_TRIANGLES);
    assert(no_benefit.indices >= 0);
    assert(model.accessors[no_benefit.indices].count == 6);
    assert(model.accessors[no_benefit.attributes.at("POSITION")].bufferView >= 0);

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void adopted_draw_arrays_indices_keep_the_global_vertex_domain() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array();
    for (int i = 0; i < 12; ++i) {
        positions->push_back(osg::Vec3(
            static_cast<float>(i), static_cast<float>(i % 3), 0.0f));
    }
    geometry->setVertexArray(positions);
    geometry->addPrimitiveSet(
        new osg::DrawArrays(GL_TRIANGLE_STRIP, 5, 4));

    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{true, false};
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.simplify = [](const osg::Geometry&,
                        const NormalizedPrimitive& primitive,
                        const SimplificationParams&) {
        PrimitiveSimplificationResult result;
        result.decision = SimplificationDecision::Adopted;
        result.indices = primitive.indices;
        return result;
    };

    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks));
    assert(!has_draco);
    const tinygltf::Primitive& primitive = model.meshes[0].primitives[0];
    assert(primitive.mode == TINYGLTF_MODE_TRIANGLES);
    assert(primitive.indices >= 0);
    assert(model.accessors[primitive.indices].maxValues[0] == 8.0);
    assert(model.accessors[primitive.attributes.at("POSITION")].count == 12);

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void malformed_adopted_draco_rolls_back_and_falls_back_locally() {
    osg::ref_ptr<osg::Geometry> geometry = make_mixed_geometry();
    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{false, true};
    int compression_call = 0;
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.compress = [&compression_call](
                         const osg::Geometry&,
                         const std::vector<std::uint32_t>& indices,
                         const DracoCompressionParams&) {
        DracoPrimitiveResult result = adopted_draco(
            indices, compression_call == 0 ? 40 : 50,
            compression_call == 0 ? 0x81 : 0x91);
        if (compression_call++ == 1) {
            // This cannot address point_count=4. The production writer must
            // reject it before extension state escapes this primitive.
            result.local_triangle_indices[0] = 9;
        }
        return result;
    };

    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks));
    assert(has_draco);
    assert(model.meshes[0].primitives.size() == 2);
    assert(model.meshes[0].primitives[0].extensions.count(
               "KHR_draco_mesh_compression") == 1);
    const tinygltf::Primitive& fallback = model.meshes[0].primitives[1];
    assert(fallback.extensions.count("KHR_draco_mesh_compression") == 0);
    assert(fallback.mode == TINYGLTF_MODE_TRIANGLE_FAN);
    assert(model.accessors[fallback.attributes.at("POSITION")].bufferView >= 0);

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void malformed_simplification_candidates_fall_back_per_primitive() {
    osg::ref_ptr<osg::Geometry> geometry = make_mixed_geometry(true);
    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{true, false};

    int simplification_call = 0;
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.simplify = [&simplification_call](
                         const osg::Geometry&,
                         const NormalizedPrimitive& primitive,
                         const SimplificationParams&) {
        PrimitiveSimplificationResult result;
        result.decision = SimplificationDecision::Adopted;
        if (simplification_call == 0) {
            result.indices = primitive.indices;
        } else if (simplification_call == 1) {
            // Nonempty is not sufficient: two indices cannot form TRIANGLES.
            result.indices = {6, 7};
        } else {
            // This index is outside the Geometry's 12-position global domain.
            result.indices = {1, 2, 99};
        }
        ++simplification_call;
        return result;
    };

    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks));
    assert(!has_draco);
    assert(simplification_call == 3);
    assert(model.meshes[0].primitives.size() == 3);

    // The valid sibling is adopted independently and normalized to TRIANGLES.
    const tinygltf::Primitive& adopted = model.meshes[0].primitives[0];
    assert(adopted.mode == TINYGLTF_MODE_TRIANGLES);
    assert(model.accessors[adopted.indices].count == 6);

    // Malformed candidates must not change their source topology or index
    // stream, and must not suppress the valid sibling above.
    const tinygltf::Primitive& invalid_count = model.meshes[0].primitives[1];
    assert(invalid_count.mode == TINYGLTF_MODE_TRIANGLE_FAN);
    assert(invalid_count.indices >= 0);
    assert(model.accessors[invalid_count.indices].count == 4);
    assert(model.accessors[invalid_count.indices].maxValues[0] == 11.0);

    const tinygltf::Primitive& invalid_range = model.meshes[0].primitives[2];
    assert(invalid_range.mode == TINYGLTF_MODE_TRIANGLES);
    assert(invalid_range.indices >= 0);
    assert(model.accessors[invalid_range.indices].count == 6);
    assert(model.accessors[invalid_range.indices].maxValues[0] == 6.0);

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void empty_primitive_is_skipped_without_suppressing_valid_siblings() {
    osg::ref_ptr<osg::Geometry> geometry = make_mixed_geometry();
    geometry->insertPrimitiveSet(
        1, new osg::DrawElementsUShort(GL_TRIANGLES));

    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    osgb_gltf_writer::Options options{true, true};
    int simplification_calls = 0;
    int compression_calls = 0;
    osgb_gltf_writer::CandidateHooks hooks;
    hooks.simplify = [&simplification_calls](
                         const osg::Geometry&,
                         const NormalizedPrimitive&,
                         const SimplificationParams&) {
        ++simplification_calls;
        PrimitiveSimplificationResult result;
        result.decision = SimplificationDecision::Unchanged;
        return result;
    };
    hooks.compress = [&compression_calls](
                         const osg::Geometry&,
                         const std::vector<std::uint32_t>&,
                         const DracoCompressionParams&) {
        ++compression_calls;
        DracoPrimitiveResult result;
        result.decision = DracoDecision::NoSizeBenefit;
        return result;
    };

    bool has_draco = false;
    std::vector<GLenum> emitted_source_modes;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, options, has_draco, &hooks,
        &emitted_source_modes));
    assert(!has_draco);
    assert(simplification_calls == 2);
    assert(compression_calls == 2);
    assert(model.meshes[0].primitives.size() == 2);
    assert(model.meshes[0].primitives[0].mode ==
           TINYGLTF_MODE_TRIANGLE_STRIP);
    assert(model.meshes[0].primitives[1].mode ==
           TINYGLTF_MODE_TRIANGLE_FAN);
    assert((emitted_source_modes ==
            std::vector<GLenum>{GL_TRIANGLE_STRIP,
                                GL_TRIANGLE_FAN}));

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void geometry_with_only_empty_primitives_is_a_successful_no_op() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array();
    positions->push_back(osg::Vec3(0.0f, 0.0f, 0.0f));
    geometry->setVertexArray(positions);
    geometry->addPrimitiveSet(
        new osg::DrawElementsUShort(GL_TRIANGLES));
    geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 0, 0));

    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, {}, has_draco));
    assert(!has_draco);
    assert(model.meshes[0].primitives.empty());
    assert(buffer.data.empty());
}

void invalid_nonempty_triangle_indices_fail_the_geometry_write() {
    const std::vector<std::vector<std::uint32_t>> invalid_streams = {
        {0u, 1u, 99u},
        {0u, 1u},
    };
    for (const auto& indices : invalid_streams) {
        osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
        osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array();
        positions->push_back(osg::Vec3(0.0f, 0.0f, 0.0f));
        positions->push_back(osg::Vec3(1.0f, 0.0f, 0.0f));
        positions->push_back(osg::Vec3(0.0f, 1.0f, 0.0f));
        geometry->setVertexArray(positions);
        osg::ref_ptr<osg::DrawElementsUInt> triangles =
            new osg::DrawElementsUInt(GL_TRIANGLES);
        for (std::uint32_t index : indices) {
            triangles->push_back(index);
        }
        geometry->addPrimitiveSet(triangles);

        tinygltf::Model model;
        model.meshes.resize(1);
        tinygltf::Buffer buffer;
        osgb_gltf_writer::BuildState state{&buffer, &model};
        bool has_draco = false;
        assert(!osgb_gltf_writer::WriteGeometry(
            *geometry, state, {}, has_draco));
        assert(!has_draco);
        // A failed Geometry must not expose a primitive that a caller could
        // mistake for a successfully serialized model.
        assert(model.meshes[0].primitives.empty());
        assert(model.accessors.empty());
        assert(model.bufferViews.empty());
        assert(buffer.data.empty());
    }
}


void texture_material_index_resolution_handles_absent_and_found_textures() {
    osg::ref_ptr<osg::Texture2D> first = new osg::Texture2D();
    osg::ref_ptr<osg::Texture2D> second = new osg::Texture2D();
    osg::ref_ptr<osg::Texture2D> missing = new osg::Texture2D();
    const std::vector<osg::Texture*> textures = {first.get(), second.get()};

    assert(osgb_gltf_writer::ResolveTextureMaterialIndex({}, nullptr) == -1);
    assert(osgb_gltf_writer::ResolveTextureMaterialIndex(
               textures, nullptr) == -1);
    assert(osgb_gltf_writer::ResolveTextureMaterialIndex(
               textures, missing.get()) == -1);
    assert(osgb_gltf_writer::ResolveTextureMaterialIndex(
               textures, first.get()) == 0);
    assert(osgb_gltf_writer::ResolveTextureMaterialIndex(
               textures, second.get()) == 1);
}

void material_assignment_changes_only_the_requested_emitted_ranges() {
    tinygltf::Model model;
    model.meshes.resize(1);
    model.meshes[0].primitives.resize(6);
    for (tinygltf::Primitive& primitive : model.meshes[0].primitives) {
        primitive.material = -1;
    }

    // Two successful ranges model two Geometry writes. The first source can
    // be valid+empty+valid: only its two emitted primitives occupy [1, 3).
    assert(osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 0, 1, 3, 1));
    assert(osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 0, 3, 5, 0));
    assert(model.meshes[0].primitives[0].material == -1);
    assert(model.meshes[0].primitives[1].material == 1);
    assert(model.meshes[0].primitives[2].material == 1);
    assert(model.meshes[0].primitives[3].material == 0);
    assert(model.meshes[0].primitives[4].material == 0);
    assert(model.meshes[0].primitives[5].material == -1);

    const std::vector<int> before = {-1, 1, 1, 0, 0, -1};
    assert(!osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 1, 0, 1, 0));
    assert(!osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 0, 4, 3, 0));
    assert(!osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 0, 0, 7, 0));
    assert(!osgb_gltf_writer::AssignMaterialToPrimitiveRange(
        model, 0, 0, 1, -1));
    for (std::size_t index = 0; index < before.size(); ++index) {
        assert(model.meshes[0].primitives[index].material == before[index]);
    }
}

void unsupported_line_topology_keeps_its_baseline_representation() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> positions = new osg::Vec3Array();
    positions->push_back(osg::Vec3(0.0f, 0.0f, 0.0f));
    positions->push_back(osg::Vec3(1.0f, 0.0f, 0.0f));
    geometry->setVertexArray(positions);
    osg::ref_ptr<osg::DrawElementsUInt> lines =
        new osg::DrawElementsUInt(GL_LINES);
    lines->push_back(0u);
    lines->push_back(1u);
    geometry->addPrimitiveSet(lines);

    tinygltf::Model model;
    model.meshes.resize(1);
    tinygltf::Buffer buffer;
    osgb_gltf_writer::BuildState state{&buffer, &model};
    std::vector<GLenum> emitted_source_modes;
    bool has_draco = false;
    assert(osgb_gltf_writer::WriteGeometry(
        *geometry, state, {true, true}, has_draco, nullptr,
        &emitted_source_modes));
    assert(!has_draco);
    assert(model.meshes[0].primitives.size() == 1);
    assert(model.meshes[0].primitives[0].mode == TINYGLTF_MODE_LINE);
    assert(model.meshes[0].primitives[0].indices >= 0);
    assert(model.accessors[model.meshes[0].primitives[0].indices].count == 2);
    assert((emitted_source_modes == std::vector<GLenum>{GL_LINES}));

    model.buffers.push_back(std::move(buffer));
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}
} // namespace

int main() {
    mixed_strip_and_fan_keep_independent_draco_state_and_order();
    invalid_and_no_size_benefit_candidates_fall_back_locally();
    adopted_draw_arrays_indices_keep_the_global_vertex_domain();
    malformed_adopted_draco_rolls_back_and_falls_back_locally();
    malformed_simplification_candidates_fall_back_per_primitive();
    empty_primitive_is_skipped_without_suppressing_valid_siblings();
    geometry_with_only_empty_primitives_is_a_successful_no_op();
    invalid_nonempty_triangle_indices_fail_the_geometry_write();
    unsupported_line_topology_keeps_its_baseline_representation();
    texture_material_index_resolution_handles_absent_and_found_textures();
    material_assignment_changes_only_the_requested_emitted_ranges();
    return 0;
}

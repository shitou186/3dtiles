#include "gltf_validation.h"
#include "tiny_gltf.h"

#include <cassert>
#include <cmath>
#include <limits>
#include <string>

namespace {

tinygltf::Model make_valid_model() {
    tinygltf::Model model;
    model.buffers.resize(1);
    model.buffers[0].data.resize(12);
    tinygltf::BufferView view;
    view.buffer = 0;
    view.byteLength = 12;
    model.bufferViews.push_back(view);
    tinygltf::Accessor position;
    position.bufferView = 0;
    position.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    position.count = 1;
    position.type = TINYGLTF_TYPE_VEC3;
    position.minValues = {0.0, 0.0, 0.0};
    position.maxValues = {0.0, 0.0, 0.0};
    model.accessors.push_back(position);
    tinygltf::Primitive primitive;
    primitive.attributes["POSITION"] = 0;
    primitive.mode = TINYGLTF_MODE_TRIANGLES;
    tinygltf::Mesh mesh;
    mesh.primitives.push_back(primitive);
    model.meshes.push_back(mesh);
    return model;
}

tinygltf::Model make_valid_sparse_model() {
    auto model = make_valid_model();
    model.buffers[0].data.resize(16);
    model.bufferViews[0].byteLength = 1;
    tinygltf::BufferView values;
    values.buffer = 0;
    values.byteOffset = 4;
    values.byteLength = 12;
    model.bufferViews.push_back(values);
    auto& accessor = model.accessors[0];
    accessor.bufferView = -1;
    accessor.sparse.isSparse = true;
    accessor.sparse.count = 1;
    accessor.sparse.indices.bufferView = 0;
    accessor.sparse.indices.componentType =
        TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    accessor.sparse.values.bufferView = 1;
    return model;
}

void add_valid_indices(tinygltf::Model& model) {
    tinygltf::Accessor indices;
    indices.bufferView = 0;
    indices.componentType = TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    indices.count = 3;
    indices.type = TINYGLTF_TYPE_SCALAR;
    model.accessors.push_back(indices);
    model.meshes[0].primitives[0].indices = 1;
}

void expect_invalid(const tinygltf::Model& model, const std::string& path) {
    std::string error;
    assert(!gltf_validation::ValidateModel(model, error));
    assert(error == path);
}

void accepts_a_minimal_valid_model() {
    std::string error = "stale";
    assert(gltf_validation::ValidateModel(make_valid_model(), error));
    assert(error.empty());
}

void rejects_invalid_buffer_and_accessor_references() {
    auto model = make_valid_model();
    model.bufferViews[0].buffer = 1;
    expect_invalid(model, "bufferViews[0].buffer");
    model = make_valid_model();
    model.bufferViews[0].byteOffset = 8;
    model.bufferViews[0].byteLength = 8;
    expect_invalid(model, "bufferViews[0].byteLength");
    model = make_valid_model();
    model.accessors[0].bufferView = 1;
    expect_invalid(model, "accessors[0].bufferView");
    model = make_valid_model();
    model.accessors[0].byteOffset = 16;
    expect_invalid(model, "accessors[0].byteOffset");
    model = make_valid_model();
    model.accessors[0].count = 2;
    expect_invalid(model, "accessors[0].count");
    model = make_valid_model();
    model.meshes[0].primitives[0].attributes["POSITION"] = 1;
    expect_invalid(model, "meshes[0].primitives[0].attributes.POSITION");
    model = make_valid_model();
    model.meshes[0].primitives[0].indices = 1;
    expect_invalid(model, "meshes[0].primitives[0].indices");
}

void validates_core_accessor_layout_rules() {
    auto model = make_valid_model();
    model.accessors[0].componentType = TINYGLTF_COMPONENT_TYPE_INT;
    expect_invalid(model, "accessors[0].componentType");
    model = make_valid_model();
    model.accessors[0].componentType = TINYGLTF_COMPONENT_TYPE_DOUBLE;
    expect_invalid(model, "accessors[0].componentType");
    model = make_valid_model();
    model.accessors[0].count = 0;
    expect_invalid(model, "accessors[0].count");

    // MAT3 with one-byte components uses three padded four-byte columns.
    model = make_valid_model();
    model.accessors[0].componentType =
        TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
    model.accessors[0].type = TINYGLTF_TYPE_MAT3;
    model.meshes[0].primitives[0].attributes.clear();
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
    model.bufferViews[0].byteLength = 9;
    model.buffers[0].data.resize(9);
    expect_invalid(model, "accessors[0].byteOffset");

    model = make_valid_model();
    model.bufferViews[0].byteStride = 3;
    expect_invalid(model, "bufferViews[0].byteStride");
    model = make_valid_model();
    model.bufferViews[0].byteStride = 256;
    expect_invalid(model, "bufferViews[0].byteStride");
    model = make_valid_model();
    model.bufferViews[0].byteStride = 14;
    expect_invalid(model, "bufferViews[0].byteStride");

    model = make_valid_model();
    model.buffers[0].data.resize(16);
    model.bufferViews[0].byteOffset = 1;
    model.bufferViews[0].byteLength = 12;
    expect_invalid(model, "accessors[0].byteOffset");
}

void validates_sparse_accessor_references_and_ranges() {
    std::string error;
    auto model = make_valid_sparse_model();
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());

    model = make_valid_sparse_model();
    model.accessors[0].sparse.count = 0;
    expect_invalid(model, "accessors[0].sparse.count");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.count = 2;
    expect_invalid(model, "accessors[0].sparse.count");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.indices.bufferView = 2;
    expect_invalid(model, "accessors[0].sparse.indices.bufferView");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.indices.componentType =
        TINYGLTF_COMPONENT_TYPE_SHORT;
    expect_invalid(model, "accessors[0].sparse.indices.componentType");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.indices.byteOffset = 1;
    expect_invalid(model, "accessors[0].sparse.indices.byteOffset");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.values.bufferView = 2;
    expect_invalid(model, "accessors[0].sparse.values.bufferView");
    model = make_valid_sparse_model();
    model.accessors[0].sparse.values.byteOffset = 4;
    expect_invalid(model, "accessors[0].sparse.values.byteOffset");
    model = make_valid_sparse_model();
    model.accessors[0].byteOffset = 1;
    expect_invalid(model, "accessors[0].byteOffset");

    model = make_valid_model();
    model.accessors[0].bufferView = -1;
    expect_invalid(model, "accessors[0].bufferView");

    // Draco owns the bytes, so its fallback accessors may omit bufferViews.
    model = make_valid_model();
    model.accessors[0].bufferView = -1;
    tinygltf::Value::Object attributes;
    attributes["POSITION"] = tinygltf::Value(0);
    tinygltf::Value::Object draco;
    draco["bufferView"] = tinygltf::Value(0);
    draco["attributes"] = tinygltf::Value(attributes);
    model.meshes[0].primitives[0].extensions
        ["KHR_draco_mesh_compression"] = tinygltf::Value(draco);
    error = "stale";
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void validates_primitive_semantics_and_position_bounds() {
    auto model = make_valid_model();
    model.meshes[0].primitives[0].mode = 7;
    expect_invalid(model, "meshes[0].primitives[0].mode");
    model = make_valid_model();
    add_valid_indices(model);
    model.accessors[1].type = TINYGLTF_TYPE_VEC2;
    expect_invalid(model, "accessors[1].type");
    model = make_valid_model();
    add_valid_indices(model);
    model.accessors[1].componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    expect_invalid(model, "accessors[1].componentType");
    model = make_valid_model();
    model.accessors[0].type = TINYGLTF_TYPE_VEC2;
    expect_invalid(model, "accessors[0].type");
    model = make_valid_model();
    model.accessors[0].minValues.clear();
    expect_invalid(model, "accessors[0].minValues");
    model = make_valid_model();
    model.accessors[0].maxValues.resize(2);
    expect_invalid(model, "accessors[0].maxValues");
    model = make_valid_model();
    model.accessors[0].minValues[1] = 1.0;
    model.accessors[0].maxValues[1] = 0.0;
    expect_invalid(model, "accessors[0].minValues[1]");
}

void accepts_omitted_mode_and_rejects_cross_primitive_draco_leakage() {
    auto model = make_valid_model();
    model.meshes[0].primitives[0].mode = -1;
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());

    model = make_valid_model();
    model.accessors[0].bufferView = -1;
    tinygltf::Value::Object attributes;
    attributes["POSITION"] = tinygltf::Value(0);
    tinygltf::Value::Object draco;
    draco["bufferView"] = tinygltf::Value(0);
    draco["attributes"] = tinygltf::Value(attributes);
    model.meshes[0].primitives[0].extensions
        ["KHR_draco_mesh_compression"] = tinygltf::Value(draco);

    // This primitive shares the accessor but has no Draco extension. Global
    // accessor permission must not hide its missing fallback representation.
    tinygltf::Primitive plain;
    plain.mode = TINYGLTF_MODE_TRIANGLES;
    plain.attributes["POSITION"] = 0;
    model.meshes[0].primitives.push_back(plain);
    expect_invalid(
        model, "meshes[0].primitives[1].attributes.POSITION");
}

void rejects_invalid_image_and_texture_references() {
    auto model = make_valid_model();
    tinygltf::Image image;
    image.bufferView = 1;
    model.images.push_back(image);
    expect_invalid(model, "images[0].bufferView");
    model = make_valid_model();
    tinygltf::Texture texture;
    texture.source = 1;
    model.textures.push_back(texture);
    expect_invalid(model, "textures[0].source");
}

void rejects_invalid_material_sampler_and_texture_info_references() {
    auto model = make_valid_model();
    model.meshes[0].primitives[0].material = 0;
    expect_invalid(model, "meshes[0].primitives[0].material");
    model = make_valid_model();
    tinygltf::Texture texture;
    texture.sampler = 0;
    model.textures.push_back(texture);
    expect_invalid(model, "textures[0].sampler");

    auto invalid_material_texture = [](const std::string& member) {
        auto candidate = make_valid_model();
        candidate.materials.resize(1);
        if (member == "baseColorTexture") {
            candidate.materials[0].pbrMetallicRoughness
                .baseColorTexture.index = 0;
        } else if (member == "metallicRoughnessTexture") {
            candidate.materials[0].pbrMetallicRoughness
                .metallicRoughnessTexture.index = 0;
        } else if (member == "normalTexture") {
            candidate.materials[0].normalTexture.index = 0;
        } else if (member == "occlusionTexture") {
            candidate.materials[0].occlusionTexture.index = 0;
        } else {
            candidate.materials[0].emissiveTexture.index = 0;
        }
        return candidate;
    };
    expect_invalid(invalid_material_texture("baseColorTexture"),
        "materials[0].pbrMetallicRoughness.baseColorTexture.index");
    expect_invalid(invalid_material_texture("metallicRoughnessTexture"),
        "materials[0].pbrMetallicRoughness.metallicRoughnessTexture.index");
    expect_invalid(invalid_material_texture("normalTexture"),
                   "materials[0].normalTexture.index");
    expect_invalid(invalid_material_texture("occlusionTexture"),
                   "materials[0].occlusionTexture.index");
    expect_invalid(invalid_material_texture("emissiveTexture"),
                   "materials[0].emissiveTexture.index");

    model = make_valid_model();
    model.materials.resize(1);
    model.textures.resize(1);
    model.materials[0].pbrMetallicRoughness.baseColorTexture.index = 0;
    model.materials[0].pbrMetallicRoughness.baseColorTexture.texCoord = -1;
    expect_invalid(model,
        "materials[0].pbrMetallicRoughness.baseColorTexture.texCoord");
}

void rejects_invalid_compression_extension_references() {
    auto model = make_valid_model();
    tinygltf::Value::Object draco;
    draco["bufferView"] = tinygltf::Value(1);
    tinygltf::Value::Object attributes;
    attributes["POSITION"] = tinygltf::Value(0);
    draco["attributes"] = tinygltf::Value(attributes);
    model.meshes[0].primitives[0].extensions["KHR_draco_mesh_compression"] =
        tinygltf::Value(draco);
    expect_invalid(model,
        "meshes[0].primitives[0].extensions.KHR_draco_mesh_compression.bufferView");

    model = make_valid_model();
    draco["bufferView"] = tinygltf::Value(0);
    attributes["POSITION"] = tinygltf::Value(-1);
    draco["attributes"] = tinygltf::Value(attributes);
    model.meshes[0].primitives[0].extensions["KHR_draco_mesh_compression"] =
        tinygltf::Value(draco);
    expect_invalid(model,
        "meshes[0].primitives[0].extensions.KHR_draco_mesh_compression.attributes.POSITION");

    model = make_valid_model();
    tinygltf::Texture texture;
    tinygltf::Value::Object basisu;
    basisu["source"] = tinygltf::Value(1);
    texture.extensions["KHR_texture_basisu"] = tinygltf::Value(basisu);
    model.textures.push_back(texture);
    expect_invalid(model, "textures[0].extensions.KHR_texture_basisu.source");
}

void accepts_valid_compression_extension_references() {
    auto model = make_valid_model();
    tinygltf::Value::Object draco_attributes;
    draco_attributes["POSITION"] = tinygltf::Value(0);
    tinygltf::Value::Object draco;
    draco["bufferView"] = tinygltf::Value(0);
    draco["attributes"] = tinygltf::Value(draco_attributes);
    model.meshes[0].primitives[0].extensions["KHR_draco_mesh_compression"] =
        tinygltf::Value(draco);
    model.images.resize(1);
    tinygltf::Value::Object basisu;
    basisu["source"] = tinygltf::Value(0);
    tinygltf::Texture texture;
    texture.extensions["KHR_texture_basisu"] = tinygltf::Value(basisu);
    model.textures.push_back(texture);
    std::string error;
    assert(gltf_validation::ValidateModel(model, error));
    assert(error.empty());
}

void rejects_non_finite_position_bounds() {
    auto model = make_valid_model();
    model.accessors[0].minValues[0] = std::nan("");
    expect_invalid(model, "accessors[0].minValues[0]");
    model = make_valid_model();
    model.accessors[0].maxValues[2] = std::numeric_limits<double>::infinity();
    expect_invalid(model, "accessors[0].maxValues[2]");
}

} // namespace

int main() {
    accepts_a_minimal_valid_model();
    rejects_invalid_buffer_and_accessor_references();
    validates_core_accessor_layout_rules();
    validates_sparse_accessor_references_and_ranges();
    validates_primitive_semantics_and_position_bounds();
    accepts_omitted_mode_and_rejects_cross_primitive_draco_leakage();
    rejects_invalid_image_and_texture_references();
    rejects_invalid_material_sampler_and_texture_info_references();
    rejects_invalid_compression_extension_references();
    accepts_valid_compression_extension_references();
    rejects_non_finite_position_bounds();
    return 0;
}

#include "gltf_validation.h"
#include "tiny_gltf.h"

#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

namespace gltf_validation {
namespace {

bool Fail(std::string& error, std::string path) {
    error = std::move(path);
    return false;
}

bool IsIndex(int index, std::size_t size) {
    return index >= 0 && static_cast<std::size_t>(index) < size;
}

std::size_t ComponentSize(int component_type) {
    switch (component_type) {
    case TINYGLTF_COMPONENT_TYPE_BYTE:
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
        return 1;
    case TINYGLTF_COMPONENT_TYPE_SHORT:
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
        return 2;
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT:
    case TINYGLTF_COMPONENT_TYPE_FLOAT:
        return 4;
    default:
        return 0;
    }
}

std::size_t ComponentCount(int type) {
    switch (type) {
    case TINYGLTF_TYPE_SCALAR:
        return 1;
    case TINYGLTF_TYPE_VEC2:
        return 2;
    case TINYGLTF_TYPE_VEC3:
        return 3;
    case TINYGLTF_TYPE_VEC4:
    case TINYGLTF_TYPE_MAT2:
        return 4;
    case TINYGLTF_TYPE_MAT3:
        return 9;
    case TINYGLTF_TYPE_MAT4:
        return 16;
    default:
        return 0;
    }
}

bool IsMatrixType(int type) {
    return type == TINYGLTF_TYPE_MAT2 ||
           type == TINYGLTF_TYPE_MAT3 ||
           type == TINYGLTF_TYPE_MAT4;
}

std::size_t MatrixDimension(int type) {
    if (type == TINYGLTF_TYPE_MAT2) return 2;
    if (type == TINYGLTF_TYPE_MAT3) return 3;
    if (type == TINYGLTF_TYPE_MAT4) return 4;
    return 0;
}

std::size_t ElementSize(int type, std::size_t component_size) {
    if (!IsMatrixType(type)) {
        return ComponentCount(type) * component_size;
    }
    const std::size_t dimension = MatrixDimension(type);
    const std::size_t column_size = dimension * component_size;
    // Matrix columns with one- or two-byte components are padded separately
    // to four bytes before the next column begins.
    return ((column_size + 3) / 4 * 4) * dimension;
}

bool CombinedOffsetAligned(std::size_t view_offset,
                           std::size_t relative_offset,
                           std::size_t alignment) {
    return ((view_offset % alignment) +
            (relative_offset % alignment)) % alignment == 0;
}

bool FitsElements(std::size_t byte_length, std::size_t byte_offset,
                  std::size_t count, std::size_t element_size,
                  std::size_t stride) {
    if (byte_offset > byte_length || count == 0 || stride == 0) {
        return false;
    }
    const std::size_t remaining = byte_length - byte_offset;
    if (element_size > remaining) {
        return false;
    }
    // Division avoids multiplying untrusted count and stride.
    return count - 1 <= (remaining - element_size) / stride;
}

bool ValidateAccessorRange(const tinygltf::Model& model,
                           std::size_t accessor_index,
                           bool draco_without_fallback,
                           std::string& error) {
    const tinygltf::Accessor& accessor = model.accessors[accessor_index];
    const std::string path = "accessors[" + std::to_string(accessor_index) + "]";
    const std::size_t component_size = ComponentSize(accessor.componentType);
    if (component_size == 0) {
        return Fail(error, path + ".componentType");
    }
    const std::size_t component_count = ComponentCount(accessor.type);
    if (component_count == 0) {
        return Fail(error, path + ".type");
    }
    if (accessor.count == 0) {
        return Fail(error, path + ".count");
    }
    const std::size_t element_size =
        ElementSize(accessor.type, component_size);

    if (accessor.bufferView >= 0) {
        if (!IsIndex(accessor.bufferView, model.bufferViews.size())) {
            return Fail(error, path + ".bufferView");
        }
        const tinygltf::BufferView& view =
            model.bufferViews[accessor.bufferView];
        const std::string view_path =
            "bufferViews[" + std::to_string(accessor.bufferView) + "]";
        const std::size_t stride =
            view.byteStride == 0 ? element_size : view.byteStride;
        if (view.byteStride != 0 &&
            (view.byteStride < 4 || view.byteStride > 252 ||
             view.byteStride < element_size ||
             view.byteStride % component_size != 0)) {
            return Fail(error, view_path + ".byteStride");
        }
        if (!CombinedOffsetAligned(view.byteOffset, accessor.byteOffset,
                                   component_size)) {
            return Fail(error, path + ".byteOffset");
        }
        if (!FitsElements(view.byteLength, accessor.byteOffset,
                          accessor.count, element_size, stride)) {
            if (accessor.byteOffset > view.byteLength ||
                element_size > view.byteLength - accessor.byteOffset) {
                return Fail(error, path + ".byteOffset");
            }
            return Fail(error, path + ".count");
        }
    } else {
        if (accessor.byteOffset != 0) {
            return Fail(error, path + ".byteOffset");
        }
        if (accessor.bufferView < -1 ||
            (!accessor.sparse.isSparse && !draco_without_fallback)) {
            return Fail(error, path + ".bufferView");
        }
    }

    if (!accessor.sparse.isSparse) {
        return true;
    }
    if (accessor.sparse.count <= 0 ||
        static_cast<std::size_t>(accessor.sparse.count) > accessor.count) {
        return Fail(error, path + ".sparse.count");
    }
    const std::size_t sparse_count =
        static_cast<std::size_t>(accessor.sparse.count);
    const auto& indices = accessor.sparse.indices;
    if (indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE &&
        indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT &&
        indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
        return Fail(error, path + ".sparse.indices.componentType");
    }
    if (!IsIndex(indices.bufferView, model.bufferViews.size())) {
        return Fail(error, path + ".sparse.indices.bufferView");
    }
    const std::size_t index_size = ComponentSize(indices.componentType);
    const tinygltf::BufferView& index_view =
        model.bufferViews[indices.bufferView];
    if (index_view.byteStride != 0 ||
        !CombinedOffsetAligned(index_view.byteOffset, indices.byteOffset,
                               index_size) ||
        !FitsElements(index_view.byteLength, indices.byteOffset, sparse_count,
                      index_size, index_size)) {
        return Fail(error, path + ".sparse.indices.byteOffset");
    }

    const auto& values = accessor.sparse.values;
    if (!IsIndex(values.bufferView, model.bufferViews.size())) {
        return Fail(error, path + ".sparse.values.bufferView");
    }
    const tinygltf::BufferView& value_view =
        model.bufferViews[values.bufferView];
    if (value_view.byteStride != 0 ||
        !CombinedOffsetAligned(value_view.byteOffset, values.byteOffset,
                               component_size) ||
        !FitsElements(value_view.byteLength, values.byteOffset, sparse_count,
                      element_size, element_size)) {
        return Fail(error, path + ".sparse.values.byteOffset");
    }
    return true;
}

bool ValidateDraco(const tinygltf::Model& model,
                   const tinygltf::Primitive& primitive,
                   std::size_t mesh_index,
                   std::size_t primitive_index,
                   std::string& error) {
    const auto found =
        primitive.extensions.find("KHR_draco_mesh_compression");
    if (found == primitive.extensions.end()) {
        return true;
    }
    const std::string base =
        "meshes[" + std::to_string(mesh_index) + "].primitives[" +
        std::to_string(primitive_index) +
        "].extensions.KHR_draco_mesh_compression";
    const tinygltf::Value& extension = found->second;
    if (!extension.IsObject()) {
        return Fail(error, base);
    }

    const tinygltf::Value& buffer_view = extension.Get("bufferView");
    if (!buffer_view.IsInt() ||
        !IsIndex(buffer_view.GetNumberAsInt(), model.bufferViews.size())) {
        return Fail(error, base + ".bufferView");
    }

    // Draco attribute values are decoder attribute identifiers, not glTF
    // accessor indices. Validate their type/sign and ensure every mapping names
    // an attribute exposed by the primitive fallback.
    const tinygltf::Value& attributes = extension.Get("attributes");
    if (!attributes.IsObject() || attributes.Size() == 0) {
        return Fail(error, base + ".attributes");
    }
    for (const std::string& name : attributes.Keys()) {
        const tinygltf::Value& identifier = attributes.Get(name);
        if (!identifier.IsInt() || identifier.GetNumberAsInt() < 0 ||
            primitive.attributes.find(name) == primitive.attributes.end()) {
            return Fail(error, base + ".attributes." + name);
        }
    }
    return true;
}

bool ValidateBasisu(const tinygltf::Model& model,
                    const tinygltf::Texture& texture,
                    std::size_t texture_index,
                    std::string& error) {
    const auto found = texture.extensions.find("KHR_texture_basisu");
    if (found == texture.extensions.end()) {
        return true;
    }
    const std::string base =
        "textures[" + std::to_string(texture_index) +
        "].extensions.KHR_texture_basisu";
    const tinygltf::Value& extension = found->second;
    if (!extension.IsObject()) {
        return Fail(error, base);
    }
    // BasisU source refers to model.images, independently of Texture::source;
    // validating this extension reference prevents a valid MIME label from
    // hiding a dangling compressed-image index.
    const tinygltf::Value& source = extension.Get("source");
    if (!source.IsInt() ||
        !IsIndex(source.GetNumberAsInt(), model.images.size())) {
        return Fail(error, base + ".source");
    }
    return true;
}

template <typename TextureInfo>
bool ValidateTextureInfoReference(const tinygltf::Model& model,
                                  const TextureInfo& info,
                                  const std::string& path,
                                  std::string& error) {
    if (info.index < -1 ||
        (info.index >= 0 &&
         !IsIndex(info.index, model.textures.size()))) {
        return Fail(error, path + ".index");
    }
    if (info.index >= 0 && info.texCoord < 0) {
        return Fail(error, path + ".texCoord");
    }
    return true;
}

} // namespace

bool ValidateModel(const tinygltf::Model& model, std::string& error) {
    error.clear();

    for (std::size_t index = 0; index < model.bufferViews.size(); ++index) {
        const tinygltf::BufferView& view = model.bufferViews[index];
        const std::string path = "bufferViews[" + std::to_string(index) + "]";
        if (!IsIndex(view.buffer, model.buffers.size())) {
            return Fail(error, path + ".buffer");
        }
        const std::size_t buffer_size = model.buffers[view.buffer].data.size();
        if (view.byteOffset > buffer_size) {
            return Fail(error, path + ".byteOffset");
        }
        // Check byteLength against bytes remaining after byteOffset. This is
        // equivalent to checking offset+length without an overflowing sum.
        if (view.byteLength > buffer_size - view.byteOffset) {
            return Fail(error, path + ".byteLength");
        }
    }

    // Accessors used only by Draco have metadata but intentionally no fallback
    // bufferView. Mark them before generic accessor validation; malformed
    // extension objects are still rejected later by ValidateDraco.
    std::vector<bool> draco_without_fallback(model.accessors.size(), false);
    for (const auto& mesh : model.meshes) {
        for (const auto& primitive : mesh.primitives) {
            const auto found =
                primitive.extensions.find("KHR_draco_mesh_compression");
            if (found == primitive.extensions.end() ||
                !found->second.IsObject()) {
                continue;
            }
            const tinygltf::Value& mappings =
                found->second.Get("attributes");
            if (mappings.IsObject()) {
                for (const std::string& name : mappings.Keys()) {
                    const auto attribute = primitive.attributes.find(name);
                    if (attribute != primitive.attributes.end() &&
                        IsIndex(attribute->second, model.accessors.size())) {
                        draco_without_fallback[attribute->second] = true;
                    }
                }
            }
            if (IsIndex(primitive.indices, model.accessors.size())) {
                draco_without_fallback[primitive.indices] = true;
            }
        }
    }

    for (std::size_t index = 0; index < model.accessors.size(); ++index) {
        if (!ValidateAccessorRange(
                model, index, draco_without_fallback[index], error)) {
            return false;
        }
    }

    for (std::size_t mesh_index = 0;
         mesh_index < model.meshes.size(); ++mesh_index) {
        const tinygltf::Mesh& mesh = model.meshes[mesh_index];
        for (std::size_t primitive_index = 0;
             primitive_index < mesh.primitives.size(); ++primitive_index) {
            const tinygltf::Primitive& primitive =
                mesh.primitives[primitive_index];
            const std::string base =
                "meshes[" + std::to_string(mesh_index) + "].primitives[" +
                std::to_string(primitive_index) + "]";
            const auto draco = primitive.extensions.find(
                "KHR_draco_mesh_compression");
            const bool has_draco_object =
                draco != primitive.extensions.end() &&
                draco->second.IsObject();
            const tinygltf::Value& draco_attributes =
                has_draco_object ? draco->second.Get("attributes")
                                 : tinygltf::Value();
            if (primitive.mode != -1 &&
                (primitive.mode < TINYGLTF_MODE_POINTS ||
                 primitive.mode > TINYGLTF_MODE_TRIANGLE_FAN)) {
                return Fail(error, base + ".mode");
            }
            if (primitive.material < -1 ||
                (primitive.material >= 0 &&
                 !IsIndex(primitive.material, model.materials.size()))) {
                return Fail(error, base + ".material");
            }
            for (const auto& attribute : primitive.attributes) {
                if (!IsIndex(attribute.second, model.accessors.size())) {
                    return Fail(error, base + ".attributes." + attribute.first);
                }
                const tinygltf::Accessor& referenced =
                    model.accessors[attribute.second];
                if (referenced.bufferView < 0 &&
                    !referenced.sparse.isSparse &&
                    (!draco_attributes.IsObject() ||
                     !draco_attributes.Has(attribute.first))) {
                    return Fail(error,
                                base + ".attributes." + attribute.first);
                }
                if (attribute.first == "POSITION") {
                    const tinygltf::Accessor& position =
                        model.accessors[attribute.second];
                    const std::string accessor_path =
                        "accessors[" + std::to_string(attribute.second) + "]";
                    if (position.type != TINYGLTF_TYPE_VEC3) {
                        return Fail(error, accessor_path + ".type");
                    }
                    if (position.minValues.size() != 3) {
                        return Fail(error, accessor_path + ".minValues");
                    }
                    if (position.maxValues.size() != 3) {
                        return Fail(error, accessor_path + ".maxValues");
                    }
                    for (std::size_t value = 0; value < 3; ++value) {
                        if (!std::isfinite(position.minValues[value])) {
                            return Fail(error, accessor_path + ".minValues[" +
                                               std::to_string(value) + "]");
                        }
                        if (!std::isfinite(position.maxValues[value])) {
                            return Fail(error, accessor_path + ".maxValues[" +
                                               std::to_string(value) + "]");
                        }
                        if (position.minValues[value] >
                            position.maxValues[value]) {
                            return Fail(error, accessor_path + ".minValues[" +
                                               std::to_string(value) + "]");
                        }
                    }
                }
            }
            if (primitive.indices < -1 ||
                (primitive.indices >= 0 &&
                 !IsIndex(primitive.indices, model.accessors.size()))) {
                return Fail(error, base + ".indices");
            }
            if (primitive.indices >= 0) {
                const tinygltf::Accessor& indices =
                    model.accessors[primitive.indices];
                if (indices.bufferView < 0 &&
                    !indices.sparse.isSparse &&
                    !has_draco_object) {
                    // Draco compresses indices implicitly. Permission to omit
                    // the fallback is local to this primitive, never global.
                    return Fail(error, base + ".indices");
                }
                const std::string index_path =
                    "accessors[" + std::to_string(primitive.indices) + "]";
                if (indices.type != TINYGLTF_TYPE_SCALAR) {
                    return Fail(error, index_path + ".type");
                }
                if (indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE &&
                    indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT &&
                    indices.componentType != TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT) {
                    return Fail(error, index_path + ".componentType");
                }
            }
            if (!ValidateDraco(model, primitive, mesh_index,
                               primitive_index, error)) {
                return false;
            }
        }
    }

    for (std::size_t index = 0; index < model.images.size(); ++index) {
        if (model.images[index].bufferView < -1 ||
            (model.images[index].bufferView >= 0 &&
             !IsIndex(model.images[index].bufferView,
                      model.bufferViews.size()))) {
            return Fail(error,
                        "images[" + std::to_string(index) + "].bufferView");
        }
    }

    for (std::size_t index = 0; index < model.textures.size(); ++index) {
        const tinygltf::Texture& texture = model.textures[index];
        if (texture.sampler < -1 ||
            (texture.sampler >= 0 &&
             !IsIndex(texture.sampler, model.samplers.size()))) {
            return Fail(error,
                        "textures[" + std::to_string(index) + "].sampler");
        }
        if (texture.source < -1 ||
            (texture.source >= 0 &&
             !IsIndex(texture.source, model.images.size()))) {
            return Fail(error,
                        "textures[" + std::to_string(index) + "].source");
        }
        if (!ValidateBasisu(model, texture, index, error)) {
            return false;
        }
    }

    for (std::size_t index = 0; index < model.materials.size(); ++index) {
        const tinygltf::Material& material = model.materials[index];
        const std::string base =
            "materials[" + std::to_string(index) + "]";
        if (!ValidateTextureInfoReference(
                model,
                material.pbrMetallicRoughness.baseColorTexture,
                base + ".pbrMetallicRoughness.baseColorTexture", error) ||
            !ValidateTextureInfoReference(
                model,
                material.pbrMetallicRoughness.metallicRoughnessTexture,
                base + ".pbrMetallicRoughness.metallicRoughnessTexture",
                error) ||
            !ValidateTextureInfoReference(
                model, material.normalTexture,
                base + ".normalTexture", error) ||
            !ValidateTextureInfoReference(
                model, material.occlusionTexture,
                base + ".occlusionTexture", error) ||
            !ValidateTextureInfoReference(
                model, material.emissiveTexture,
                base + ".emissiveTexture", error)) {
            return false;
        }
    }
    return true;
}

} // namespace gltf_validation

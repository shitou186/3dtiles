#include "osgb_conversion_utils.h"
#include "tiny_gltf.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstring>
#include <iomanip>
#include <limits>
#include <sstream>

namespace osgb_utils {

bool IsValidErrorScale(double value) noexcept {
    // A parent geometric error is derived from its largest child error. Values
    // below one invert that monotonic relationship; non-finite values would
    // later serialize invalid JSON numbers.
    return std::isfinite(value) && value >= 1.0;
}

std::string MakeStableB3dmName(std::string_view source_path,
                               int node_type,
                               std::uint64_t sequence) {
    const std::size_t separator = source_path.find_last_of("/\\");
    std::string stem(source_path.substr(
        separator == std::string_view::npos ? 0 : separator + 1));

    const std::size_t extension = stem.find_last_of('.');
    if (extension != std::string::npos) {
        std::string suffix = stem.substr(extension);
        std::transform(suffix.begin(), suffix.end(), suffix.begin(), [](unsigned char ch) {
            return static_cast<char>(std::tolower(ch));
        });
        if (suffix == ".osgb") {
            stem.resize(extension);
        }
    }

    std::ostringstream name;
    name << stem << '_' << std::setfill('0') << std::setw(4) << sequence;
    if (node_type == 2) {
        name << 'o';
    }
    name << ".b3dm";
    return name.str();
}

bool WriteUint32LE(std::string& buffer,
                   std::size_t offset,
                   std::uint32_t value) noexcept {
    if (offset > buffer.size() || buffer.size() - offset < sizeof(value)) {
        return false;
    }

    // Write individual bytes so this remains correct for an unaligned char
    // buffer and does not violate C++ object-lifetime or strict-aliasing rules.
    for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
        buffer[offset + byte] = static_cast<char>((value >> (byte * 8)) & 0xffu);
    }
    return true;
}

bool ReadUint32LE(std::string_view buffer,
                  std::size_t offset,
                  std::uint32_t& value) noexcept {
    if (offset > buffer.size() || buffer.size() - offset < sizeof(value)) {
        return false;
    }
    value = 0;
    for (std::size_t byte = 0; byte < sizeof(value); ++byte) {
        value |= static_cast<std::uint32_t>(
                     static_cast<unsigned char>(buffer[offset + byte]))
                 << (byte * 8);
    }
    return true;
}

bool IsValidGlb(std::string_view buffer) noexcept {
    if (buffer.size() < 12 || buffer.substr(0, 4) != "glTF") {
        return false;
    }
    std::uint32_t version = 0;
    std::uint32_t declared_length = 0;
    if (!ReadUint32LE(buffer, 4, version) ||
        !ReadUint32LE(buffer, 8, declared_length) ||
        version != 2 || declared_length != buffer.size()) {
        return false;
    }

    std::size_t offset = 12;
    while (offset < buffer.size()) {
        std::uint32_t chunk_length = 0;
        std::uint32_t chunk_type = 0;
        if (!ReadUint32LE(buffer, offset, chunk_length) ||
            !ReadUint32LE(buffer, offset + 4, chunk_type) ||
            chunk_length % 4 != 0) {
            return false;
        }
        (void)chunk_type;
        offset += 8;
        if (chunk_length > buffer.size() - offset) {
            return false;
        }
        offset += chunk_length;
    }
    return offset == buffer.size();
}

namespace {

bool PadGlbTo8Bytes(std::string& glb) {
    if (!IsValidGlb(glb) || glb.size() < 20) {
        return false;
    }

    std::size_t offset = 12;
    std::size_t final_chunk_header = 0;
    std::uint32_t final_chunk_type = 0;
    while (offset < glb.size()) {
        std::uint32_t chunk_length = 0;
        if (!ReadUint32LE(glb, offset, chunk_length) ||
            !ReadUint32LE(glb, offset + 4, final_chunk_type)) {
            return false;
        }
        final_chunk_header = offset;
        offset += 8 + chunk_length;
    }

    const std::size_t padding = (8 - glb.size() % 8) % 8;
    if (padding == 0) {
        return true;
    }

    constexpr std::uint32_t kJsonChunk = UINT32_C(0x4E4F534A);
    if (final_chunk_type == kJsonChunk) {
        std::uint32_t final_chunk_length = 0;
        if (!ReadUint32LE(glb, final_chunk_header, final_chunk_length) ||
            final_chunk_length > std::numeric_limits<std::uint32_t>::max() - padding ||
            glb.size() > std::numeric_limits<std::uint32_t>::max() - padding) {
            return false;
        }
        // JSON whitespace is semantically inert and remains valid chunk padding.
        glb.append(padding, ' ');
        return WriteUint32LE(
                   glb, final_chunk_header,
                   final_chunk_length + static_cast<std::uint32_t>(padding)) &&
               WriteUint32LE(glb, 8, static_cast<std::uint32_t>(glb.size())) &&
               IsValidGlb(glb);
    }

    // A valid GLB is 4-byte aligned, so the only nonzero 8-byte alignment gap
    // is four bytes. Never add those bytes to a BIN chunk: its declared length
    // may exceed buffers[0].byteLength by at most three padding bytes. Instead
    // append an ignorable custom PADD chunk (8-byte header + 4-byte payload).
    constexpr std::size_t kPaddingChunkSize = 12;
    constexpr std::uint32_t kPaddingChunkType = UINT32_C(0x44444150); // "PADD"
    if (padding != 4 ||
        glb.size() > std::numeric_limits<std::uint32_t>::max() - kPaddingChunkSize) {
        return false;
    }
    const std::size_t padding_chunk_offset = glb.size();
    glb.resize(glb.size() + kPaddingChunkSize, '\0');
    return WriteUint32LE(glb, padding_chunk_offset, 4) &&
           WriteUint32LE(glb, padding_chunk_offset + 4, kPaddingChunkType) &&
           WriteUint32LE(glb, 8, static_cast<std::uint32_t>(glb.size())) &&
           IsValidGlb(glb);
}

} // namespace

bool BuildB3dmFromGlb(std::string_view source_glb, std::string& b3dm) {
    b3dm.clear();
    std::string glb(source_glb);
    if (!PadGlbTo8Bytes(glb)) {
        return false;
    }

    std::string feature_json = "{\"BATCH_LENGTH\":0}";
    while ((28 + feature_json.size()) % 8 != 0) {
        feature_json.push_back(' ');
    }
    if (feature_json.size() > std::numeric_limits<std::uint32_t>::max() ||
        glb.size() > std::numeric_limits<std::uint32_t>::max() ||
        28 + feature_json.size() >
            std::numeric_limits<std::uint32_t>::max() - glb.size()) {
        return false;
    }

    b3dm.assign(28, '\0');
    std::memcpy(b3dm.data(), "b3dm", 4);
    b3dm.append(feature_json);
    b3dm.append(glb);
    return WriteUint32LE(b3dm, 4, 1) &&
           WriteUint32LE(b3dm, 8, static_cast<std::uint32_t>(b3dm.size())) &&
           WriteUint32LE(b3dm, 12, static_cast<std::uint32_t>(feature_json.size())) &&
           WriteUint32LE(b3dm, 16, 0) && WriteUint32LE(b3dm, 20, 0) &&
           WriteUint32LE(b3dm, 24, 0);
}

std::string PercentEncodeUriPathSegment(std::string_view segment) {
    static constexpr char kHex[] = "0123456789ABCDEF";
    std::string encoded;
    for (const unsigned char byte : segment) {
        const bool ascii_alnum = (byte >= 'A' && byte <= 'Z') ||
                                 (byte >= 'a' && byte <= 'z') ||
                                 (byte >= '0' && byte <= '9');
        if (ascii_alnum || byte == '-' || byte == '.' ||
            byte == '_' || byte == '~') {
            encoded.push_back(static_cast<char>(byte));
        } else {
            encoded.push_back('%');
            encoded.push_back(kHex[byte >> 4]);
            encoded.push_back(kHex[byte & 0x0f]);
        }
    }
    return encoded;
}


bool HasValidTexturedPrimitiveBindings(const tinygltf::Model& model) {
    for (const auto& mesh : model.meshes) {
        for (const auto& primitive : mesh.primitives) {
            if (primitive.material < 0) {
                continue;
            }
            if (static_cast<std::size_t>(primitive.material) >= model.materials.size()) {
                return false;
            }
            const auto& texture_info = model.materials[primitive.material]
                                           .pbrMetallicRoughness.baseColorTexture;
            if (texture_info.index < 0) {
                continue;
            }
            if (static_cast<std::size_t>(texture_info.index) >= model.textures.size() ||
                texture_info.texCoord < 0) {
                return false;
            }
            const std::string attribute_name =
                "TEXCOORD_" + std::to_string(texture_info.texCoord);
            const auto attribute = primitive.attributes.find(attribute_name);
            if (attribute == primitive.attributes.end() || attribute->second < 0 ||
                static_cast<std::size_t>(attribute->second) >= model.accessors.size()) {
                return false;
            }
        }
    }
    return true;
}

} // namespace osgb_utils

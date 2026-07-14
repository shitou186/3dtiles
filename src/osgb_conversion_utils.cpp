#include "osgb_conversion_utils.h"
#include "tiny_gltf.h"
#include <nlohmann/json.hpp>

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

bool IsStrictGlbContainer(std::string_view glb) noexcept {
    constexpr std::uint32_t kJsonChunk = UINT32_C(0x4E4F534A);
    if (glb.size() < 20 || glb.substr(0, 4) != "glTF") {
        return false;
    }
    std::uint32_t version = 0;
    std::uint32_t declared_length = 0;
    if (!ReadUint32LE(glb, 4, version) ||
        !ReadUint32LE(glb, 8, declared_length) ||
        version != 2 || declared_length != glb.size()) {
        return false;
    }

    std::size_t offset = 12;
    bool first_chunk = true;
    bool seen_bin_chunk = false;
    while (offset < glb.size()) {
        // A chunk range is [header, header + 8 + payload). Check the remaining
        // header and payload separately so no attacker-controlled addition can
        // wrap size_t before the comparison.
        if (glb.size() - offset < 8) {
            return false;
        }
        std::uint32_t chunk_length = 0;
        std::uint32_t chunk_type = 0;
        if (!ReadUint32LE(glb, offset, chunk_length) ||
            !ReadUint32LE(glb, offset + 4, chunk_type) ||
            chunk_length % 4 != 0 ||
            (first_chunk && chunk_type != kJsonChunk) ||
            (!first_chunk && chunk_type == kJsonChunk) ||
            (chunk_type == UINT32_C(0x004E4942) && seen_bin_chunk)) {
            return false;
        }
        offset += 8;
        if (chunk_length > glb.size() - offset) {
            return false;
        }
        if (first_chunk) {
            if (chunk_length == 0) {
                return false;
            }
            // Raw NUL is neither JSON text nor the U+0020 padding required by
            // GLB. Some parsers treat it as an end marker, so reject it before
            // parsing the explicit chunk range.
            if (glb.substr(offset, chunk_length).find('\0') !=
                std::string_view::npos) {
                return false;
            }
            // Parse the complete padded chunk. A closing brace alone would
            // accept malformed text such as "{x}". GLB padding is valid JSON
            // whitespace, and glTF requires the root to be an object.
            try {
                const auto parsed = nlohmann::json::parse(
                    glb.begin() + static_cast<std::ptrdiff_t>(offset),
                    glb.begin() + static_cast<std::ptrdiff_t>(
                        offset + chunk_length),
                    nullptr, false);
                if (parsed.is_discarded() || !parsed.is_object()) {
                    return false;
                }
            } catch (...) {
                return false;
            }
        }
        seen_bin_chunk = seen_bin_chunk ||
                         chunk_type == UINT32_C(0x004E4942);
        offset += chunk_length;
        first_chunk = false;
    }
    return !first_chunk && offset == glb.size();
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

bool WrapGlbAsB3dm(std::string_view glb, std::string& output) noexcept {
    try {
        if (!BuildB3dmFromGlb(glb, output) || !IsValidB3dm(output)) {
            output.clear();
            return false;
        }
        return true;
    } catch (...) {
        // Candidate construction is an optimization boundary. A failed
        // allocation or string operation must preserve the baseline path.
        output.clear();
        return false;
    }
}

bool IsValidB3dm(std::string_view buffer) noexcept {
    constexpr std::size_t kHeaderLength = 28;
    if (buffer.size() < kHeaderLength ||
        buffer.substr(0, 4) != "b3dm") {
        return false;
    }

    std::uint32_t version = 0;
    std::uint32_t declared_length = 0;
    if (!ReadUint32LE(buffer, 4, version) ||
        !ReadUint32LE(buffer, 8, declared_length) ||
        version != 1 || declared_length != buffer.size()) {
        return false;
    }

    std::uint32_t table_lengths[4] = {};
    for (std::size_t index = 0; index < 4; ++index) {
        if (!ReadUint32LE(buffer, 12 + index * 4, table_lengths[index])) {
            return false;
        }
    }

    std::size_t glb_offset = kHeaderLength;
    for (const std::uint32_t table_length : table_lengths) {
        // Table ranges are advanced with checked subtraction rather than
        // computing glb_offset + table_length directly.
        if (table_length > buffer.size() - glb_offset) {
            return false;
        }
        glb_offset += table_length;
    }
    if (glb_offset % 8 != 0 || glb_offset == buffer.size()) {
        return false;
    }

    return IsStrictGlbContainer(buffer.substr(glb_offset));
}

B3dmCandidateChoice ChooseB3dmCandidate(
    std::string_view baseline,
    std::string_view optimized) noexcept {
    // Baseline is validated first because no optimized result can safely hide
    // a corrupt fallback. Selection then compares full serialized containers.
    if (!IsValidB3dm(baseline)) {
        return B3dmCandidateChoice::InvalidBaseline;
    }
    if (!IsValidB3dm(optimized) || optimized.size() > baseline.size()) {
        return B3dmCandidateChoice::Baseline;
    }
    return B3dmCandidateChoice::Optimized;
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

#include "mesh_processor.h"
#include <basisu/encoder/basisu_enc.h>
#include <cstddef>
#include <osg/Texture>
#include <osg/Image>
#include <osg/Array>
#include <algorithm>
#include <cmath>
#include <vector>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <stdexcept>

// Add Basis Universal includes for KTX2 compression
#include <basisu/encoder/basisu_comp.h>
#include <basisu/transcoder/basisu_transcoder.h>

// Include meshoptimizer for mesh simplification
#include <meshoptimizer.h>

// Include Draco compression headers
#include "draco/compression/encode.h"
#include "draco/core/encoder_buffer.h"
#include "draco/mesh/mesh.h"

#include "stb_image_write.h"

namespace {

// Basis Universal's process-wide encoder state is not documented as safe for
// two independent basis_compress() calls at the same time.  This mutex only
// serializes those outer calls.  It does not conflict with cFlagThreaded,
// which controls worker threads used *inside one* compression operation.
std::mutex g_basisu_mutex;

struct BasisDataDeleter {
    void operator()(void* data) const noexcept {
        if (data) {
            basisu::basis_free_data(data);
        }
    }
};

// stb_image_write reports encoded bytes through a callback.  Rejecting an
// invalid callback invocation prevents a negative length from being converted
// into a very large size_t by vector::insert().
void write_buf(void* context, void* data, int len) {
    if (!context || !data || len <= 0) {
        return;
    }
    auto* buffer = static_cast<std::vector<char>*>(context);
    const auto* begin = static_cast<const char*>(data);
    buffer->insert(buffer->end(), begin, begin + len);
}

bool is_finite_vertex(const VertexData& vertex, const SimplificationParams& params) {
    if (!std::isfinite(vertex.x) || !std::isfinite(vertex.y) || !std::isfinite(vertex.z)) {
        return false;
    }
    if (params.preserve_normals &&
        (!std::isfinite(vertex.nx) || !std::isfinite(vertex.ny) || !std::isfinite(vertex.nz))) {
        return false;
    }
    return !params.preserve_texture_coords ||
           (std::isfinite(vertex.u) && std::isfinite(vertex.v));
}


enum class SourceIndexCollectionStatus {
    Collected,
    Unsupported,
    Invalid,
};

SourceIndexCollectionStatus collect_source_indices(
    const osg::PrimitiveSet* primitive_set,
    std::size_t vertex_count,
    std::vector<std::uint32_t>& source_indices) {
    source_indices.clear();

    switch (primitive_set->getType()) {
        case osg::PrimitiveSet::DrawElementsUBytePrimitiveType: {
            const auto* elements =
                static_cast<const osg::DrawElementsUByte*>(primitive_set);
            source_indices.assign(elements->begin(), elements->end());
            break;
        }
        case osg::PrimitiveSet::DrawElementsUShortPrimitiveType: {
            const auto* elements =
                static_cast<const osg::DrawElementsUShort*>(primitive_set);
            source_indices.assign(elements->begin(), elements->end());
            break;
        }
        case osg::PrimitiveSet::DrawElementsUIntPrimitiveType: {
            const auto* elements =
                static_cast<const osg::DrawElementsUInt*>(primitive_set);
            source_indices.assign(elements->begin(), elements->end());
            break;
        }
        case osg::PrimitiveSet::DrawArraysPrimitiveType: {
            const auto* arrays = static_cast<const osg::DrawArrays*>(primitive_set);
            const GLint signed_first = arrays->getFirst();
            const GLsizei signed_count = arrays->getCount();
            if (signed_first < 0 || signed_count < 0) {
                return SourceIndexCollectionStatus::Invalid;
            }

            const std::size_t first = static_cast<std::size_t>(signed_first);
            const std::size_t count = static_cast<std::size_t>(signed_count);
            const std::size_t max_index =
                std::numeric_limits<std::uint32_t>::max();

            // DrawArrays stores a base vertex plus a count, while normalized
            // output stores global uint32 indices. Check both additions before
            // generating first + offset so neither size_t nor uint32 can wrap.
            if (first > max_index) {
                return SourceIndexCollectionStatus::Invalid;
            }
            const std::size_t remaining_index_capacity = max_index - first;
            if ((count > 0 && count - 1 > remaining_index_capacity) ||
                first > vertex_count ||
                count > vertex_count - first) {
                return SourceIndexCollectionStatus::Invalid;
            }

            source_indices.reserve(count);
            for (std::size_t offset = 0; offset < count; ++offset) {
                source_indices.push_back(
                    static_cast<std::uint32_t>(first + offset));
            }
            break;
        }
        default:
            return SourceIndexCollectionStatus::Unsupported;
    }

    if (source_indices.empty()) {
        return SourceIndexCollectionStatus::Invalid;
    }

    // Validate the complete source stream before topology expansion. This keeps
    // invalid input from leaving a plausible but partial triangle list behind.
    for (std::uint32_t index : source_indices) {
        if (static_cast<std::size_t>(index) >= vertex_count) {
            source_indices.clear();
            return SourceIndexCollectionStatus::Invalid;
        }
    }
    return SourceIndexCollectionStatus::Collected;
}

void emit_triangle(std::uint32_t a,
                   std::uint32_t b,
                   std::uint32_t c,
                   NormalizedPrimitive& output) {
    // Repeated indices define a zero-area topological triangle. Filtering here
    // gives every supported source mode identical degeneracy behavior.
    if (a == b || b == c || a == c) {
        ++output.removed_degenerate_triangles;
        output.topology_changed = true;
        return;
    }
    output.indices.push_back(a);
    output.indices.push_back(b);
    output.indices.push_back(c);
}

void reset_normalized_primitive(NormalizedPrimitive& output) {
    output.indices.clear();
    output.topology_changed = false;
    output.removed_degenerate_triangles = 0;
}

} // namespace

PrimitiveConversionStatus ExtractTriangleIndices(
    const osg::PrimitiveSet* primitive_set,
    std::size_t vertex_count,
    NormalizedPrimitive& output) {
    reset_normalized_primitive(output);
    if (!primitive_set || vertex_count == 0) {
        return PrimitiveConversionStatus::Invalid;
    }

    const GLenum mode = primitive_set->getMode();
    if (mode != GL_TRIANGLES && mode != GL_TRIANGLE_STRIP &&
        mode != GL_TRIANGLE_FAN && mode != GL_QUADS &&
        mode != GL_QUAD_STRIP) {
        return PrimitiveConversionStatus::Unsupported;
    }

    try {
        std::vector<std::uint32_t> source_indices;
        const SourceIndexCollectionStatus collection_status =
            collect_source_indices(primitive_set, vertex_count, source_indices);
        if (collection_status == SourceIndexCollectionStatus::Unsupported) {
            return PrimitiveConversionStatus::Unsupported;
        }
        if (collection_status == SourceIndexCollectionStatus::Invalid) {
            return PrimitiveConversionStatus::Invalid;
        }

        const std::size_t source_count = source_indices.size();
        std::size_t triangle_count = 0;
        switch (mode) {
            case GL_TRIANGLES:
                if (source_count < 3 || source_count % 3 != 0) {
                    return PrimitiveConversionStatus::Invalid;
                }
                triangle_count = source_count / 3;
                break;
            case GL_TRIANGLE_STRIP:
            case GL_TRIANGLE_FAN:
                if (source_count < 3) {
                    return PrimitiveConversionStatus::Invalid;
                }
                triangle_count = source_count - 2;
                break;
            case GL_QUADS:
                if (source_count < 4 || source_count % 4 != 0) {
                    return PrimitiveConversionStatus::Invalid;
                }
                if (source_count / 4 >
                    std::numeric_limits<std::size_t>::max() / 2) {
                    return PrimitiveConversionStatus::Invalid;
                }
                triangle_count = (source_count / 4) * 2;
                break;
            case GL_QUAD_STRIP:
                // Each additional pair extends the strip by exactly one quad.
                // Odd counts cannot form a complete final pair and are invalid.
                if (source_count < 4 || source_count % 2 != 0) {
                    return PrimitiveConversionStatus::Invalid;
                }
                if (source_count / 2 - 1 >
                    std::numeric_limits<std::size_t>::max() / 2) {
                    return PrimitiveConversionStatus::Invalid;
                }
                triangle_count = (source_count / 2 - 1) * 2;
                break;
            default:
                return PrimitiveConversionStatus::Unsupported;
        }

        // Reserve only after checking the triangle_count * 3 multiplication.
        // This converts impossible output sizes into Invalid instead of allowing
        // vector arithmetic or allocation-size calculations to wrap.
        if (triangle_count > output.indices.max_size() / 3) {
            return PrimitiveConversionStatus::Invalid;
        }
        output.indices.reserve(triangle_count * 3);
        output.topology_changed = mode != GL_TRIANGLES;

        switch (mode) {
            case GL_TRIANGLES:
                for (std::size_t i = 0; i < source_count; i += 3) {
                    emit_triangle(source_indices[i], source_indices[i + 1],
                                  source_indices[i + 2], output);
                }
                break;
            case GL_TRIANGLE_STRIP:
                for (std::size_t i = 0; i + 2 < source_count; ++i) {
                    // OpenGL flips the effective front-face winding for every
                    // odd strip triangle. Swap the first two vertices on odd
                    // windows so all emitted GL_TRIANGLES keep the same face.
                    if (i % 2 == 0) {
                        emit_triangle(source_indices[i], source_indices[i + 1],
                                      source_indices[i + 2], output);
                    } else {
                        emit_triangle(source_indices[i + 1], source_indices[i],
                                      source_indices[i + 2], output);
                    }
                }
                break;
            case GL_TRIANGLE_FAN:
                for (std::size_t i = 1; i + 1 < source_count; ++i) {
                    emit_triangle(source_indices[0], source_indices[i],
                                  source_indices[i + 1], output);
                }
                break;
            case GL_QUADS:
                for (std::size_t i = 0; i < source_count; i += 4) {
                    emit_triangle(source_indices[i], source_indices[i + 1],
                                  source_indices[i + 2], output);
                    emit_triangle(source_indices[i], source_indices[i + 2],
                                  source_indices[i + 3], output);
                }
                break;
            case GL_QUAD_STRIP:
                for (std::size_t i = 0; i + 3 < source_count; i += 2) {
                    emit_triangle(source_indices[i], source_indices[i + 1],
                                  source_indices[i + 2], output);
                    emit_triangle(source_indices[i + 1], source_indices[i + 3],
                                  source_indices[i + 2], output);
                }
                break;
            default:
                reset_normalized_primitive(output);
                return PrimitiveConversionStatus::Unsupported;
        }

        if (output.indices.empty()) {
            reset_normalized_primitive(output);
            return PrimitiveConversionStatus::Invalid;
        }
        return output.topology_changed
                   ? PrimitiveConversionStatus::Converted
                   : PrimitiveConversionStatus::Unchanged;
    } catch (const std::bad_alloc&) {
        reset_normalized_primitive(output);
        return PrimitiveConversionStatus::Invalid;
    } catch (const std::length_error&) {
        reset_normalized_primitive(output);
        return PrimitiveConversionStatus::Invalid;
    }
}


namespace mesh_processor_detail {

bool ShouldGenerateTextureMipmaps(int width, int height) {
    if (width <= 0 || height <= 0) {
        return false;
    }
    // Mip chains add about one third to decoded GPU memory and add container
    // overhead. Restrict them to textures whose largest dimension reaches 256
    // pixels so tiny OSGB textures do not grow for negligible visual benefit.
    return std::max(width, height) >= 256;
}

} // namespace mesh_processor_detail

bool IsValidKtx2Data(const std::vector<unsigned char>& data) {
    static constexpr unsigned char kIdentifier[] = {
        0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb,
        0x0d, 0x0a, 0x1a, 0x0a};
    return data.size() >= sizeof(kIdentifier) &&
           std::equal(std::begin(kIdentifier), std::end(kIdentifier), data.begin());
}

namespace {

bool estimate_texture_gpu_bytes(int width, int height, bool has_mipmaps,
                                std::uint64_t& result) {
    result = 0;
    if (width <= 0 || height <= 0) {
        return false;
    }
    const std::uint64_t maximum = std::numeric_limits<std::uint64_t>::max();
    const std::uint64_t w = static_cast<std::uint64_t>(width);
    const std::uint64_t h = static_cast<std::uint64_t>(height);
    if (w > maximum / h) {
        return false;
    }
    const std::uint64_t pixels = w * h;
    if (pixels > maximum / 4) {
        return false;
    }
    const std::uint64_t base = pixels * 4;
    const std::uint64_t mip_overhead = has_mipmaps ? base / 3 : 0;
    if (base > maximum - mip_overhead) {
        return false;
    }
    result = base + mip_overhead;
    return true;
}

bool ktx2_has_multiple_levels(const std::vector<unsigned char>& data) {
    if (!IsValidKtx2Data(data) || data.size() < 44) {
        return false;
    }
    const std::uint32_t level_count =
        static_cast<std::uint32_t>(data[40]) |
        (static_cast<std::uint32_t>(data[41]) << 8) |
        (static_cast<std::uint32_t>(data[42]) << 16) |
        (static_cast<std::uint32_t>(data[43]) << 24);
    return level_count > 1;
}

} // namespace

bool compress_to_ktx2(const std::vector<unsigned char>& rgba_data,
                      int width, int height, bool generate_mipmaps,
                      std::vector<unsigned char>& ktx2_data) {
    ktx2_data.clear();
    try {
        if (width <= 0 || height <= 0) {
            return false;
        }
        const std::size_t w = static_cast<std::size_t>(width);
        const std::size_t h = static_cast<std::size_t>(height);
        if (w > std::numeric_limits<std::size_t>::max() / h) {
            return false;
        }
        const std::size_t pixel_count = w * h;
        if (pixel_count > std::numeric_limits<std::size_t>::max() / 4 ||
            rgba_data.size() != pixel_count * 4) {
            return false;
        }

        // This process-wide lock starts immediately before Basis initialization
        // and ends after basis_compress returns. JPEG/PNG encoding, candidate
        // comparison, and statistics stay outside it. cFlagThreaded remains set
        // because it controls worker threads inside this one serialized call.
        std::lock_guard<std::mutex> lock(g_basisu_mutex);
        static std::once_flag basisu_initialized;
        std::call_once(basisu_initialized, []() { basisu::basisu_encoder_init(); });

        basisu::vector<basisu::image> source_images;
        source_images.push_back(basisu::image(rgba_data.data(), width, height, 4));
        constexpr unsigned int quality_level = 128;
        unsigned int basis_flags = quality_level | basisu::cFlagKTX2 |
                                   basisu::cFlagThreaded;
        if (generate_mipmaps) {
            basis_flags |= basisu::cFlagGenMipsWrap;
        }
#ifdef DEBUG
        basis_flags |= basisu::cFlagDebug | basisu::cFlagPrintStatus;
#endif
        std::size_t file_size = 0;
        std::unique_ptr<void, BasisDataDeleter> encoded(basisu::basis_compress(
            basist::basis_tex_format::cETC1S, source_images, basis_flags, 1.0f,
            &file_size, nullptr));
        if (!encoded || file_size == 0) {
            return false;
        }
        const auto* begin = static_cast<const unsigned char*>(encoded.get());
        ktx2_data.assign(begin, begin + file_size);
        if (!IsValidKtx2Data(ktx2_data)) {
            ktx2_data.clear();
            return false;
        }
        return true;
    } catch (...) {
        ktx2_data.clear();
        return false;
    }
}

EncodedTexture SelectTextureCandidate(const EncodedTexture& standard,
                                      const EncodedTexture& ktx2) {
    // Compare actual container bytes, including headers and mip levels. GPU
    // estimates are diagnostic only. Equal-sized valid KTX2 wins; a failed,
    // empty, malformed, or larger candidate preserves both standard bytes and
    // their MIME type.
    if (ktx2.mime_type == "image/ktx2" && IsValidKtx2Data(ktx2.data) &&
        !ktx2.data.empty() && ktx2.data.size() <= standard.data.size()) {
        return ktx2;
    }
    return standard;
}

bool BuildTextureCandidates(osg::Texture* texture, bool enable_ktx2,
                            TextureCandidateSet& output) {
    output = TextureCandidateSet{};
    try {
        if (!texture || texture->getNumImages() == 0) {
            return false;
        }
        const osg::Image* image = texture->getImage(0);
        if (!image || !image->data() || image->s() <= 0 || image->t() <= 0 ||
            image->getDataType() != GL_UNSIGNED_BYTE) {
            return false;
        }

        const int width = image->s();
        const int height = image->t();
        const GLenum format = image->getPixelFormat();
        const std::size_t source_channels =
            (format == GL_RGB || format == GL_BGR) ? 3 :
            (format == GL_RGBA || format == GL_BGRA) ? 4 : 0;
        if (source_channels == 0 ||
            width > std::numeric_limits<int>::max() / 4) {
            return false;
        }
        const std::size_t w = static_cast<std::size_t>(width);
        const std::size_t h = static_cast<std::size_t>(height);
        if (w > std::numeric_limits<std::size_t>::max() / h) {
            return false;
        }
        const std::size_t pixel_count = w * h;
        if (pixel_count > std::numeric_limits<std::size_t>::max() / 4) {
            return false;
        }

        const std::size_t packed_row_size = w * source_channels;
        const std::size_t row_step = image->getRowStepInBytes();
        const std::size_t total_size = image->getTotalSizeInBytes();
        if (row_step < packed_row_size ||
            h - 1 > (std::numeric_limits<std::size_t>::max() - packed_row_size) /
                        row_step ||
            total_size < (h - 1) * row_step + packed_row_size) {
            return false;
        }

        const bool source_has_alpha = source_channels == 4;
        const bool source_is_bgr = format == GL_BGR || format == GL_BGRA;
        std::vector<unsigned char> rgba(pixel_count * 4);
        std::vector<unsigned char> rgb;
        if (!source_has_alpha) {
            rgb.resize(pixel_count * 3);
        }

        // Normalize padded rows and BGR channel order exactly once. RGBA feeds
        // PNG/KTX2; RGB is filled in the same pass only for the JPEG candidate.
        const unsigned char* source = image->data();
        for (std::size_t row = 0; row < h; ++row) {
            const unsigned char* source_row = source + row * row_step;
            for (std::size_t column = 0; column < w; ++column) {
                const unsigned char* source_pixel =
                    source_row + column * source_channels;
                const std::size_t pixel = row * w + column;
                const unsigned char red = source_pixel[source_is_bgr ? 2 : 0];
                const unsigned char green = source_pixel[1];
                const unsigned char blue = source_pixel[source_is_bgr ? 0 : 2];
                const unsigned char alpha = source_has_alpha ? source_pixel[3] : 255;
                rgba[pixel * 4 + 0] = red;
                rgba[pixel * 4 + 1] = green;
                rgba[pixel * 4 + 2] = blue;
                rgba[pixel * 4 + 3] = alpha;
                if (!source_has_alpha) {
                    rgb[pixel * 3 + 0] = red;
                    rgb[pixel * 3 + 1] = green;
                    rgb[pixel * 3 + 2] = blue;
                }
            }
        }

        std::vector<char> standard_bytes;
        int write_ok = 0;
        if (source_has_alpha) {
            // PNG is required for RGBA/BGRA. JPEG cannot preserve alpha, even
            // when all alpha samples in a particular source happen to be 255.
            write_ok = stbi_write_png_to_func(write_buf, &standard_bytes, width,
                                              height, 4, rgba.data(), width * 4);
            output.standard.mime_type = "image/png";
        } else {
            write_ok = stbi_write_jpg_to_func(write_buf, &standard_bytes, width,
                                              height, 3, rgb.data(), 80);
            output.standard.mime_type = "image/jpeg";
        }
        if (write_ok == 0 || standard_bytes.empty()) {
            output = TextureCandidateSet{};
            return false;
        }
        output.standard.data.assign(standard_bytes.begin(), standard_bytes.end());
        output.selected = output.standard;
        if (!estimate_texture_gpu_bytes(width, height, false,
                                        output.estimated_standard_gpu_bytes)) {
            output = TextureCandidateSet{};
            return false;
        }
        output.estimated_selected_gpu_bytes = output.estimated_standard_gpu_bytes;

        if (enable_ktx2) {
            output.ktx2_attempted = true;
            const bool generate_mipmaps =
                mesh_processor_detail::ShouldGenerateTextureMipmaps(width, height);
            EncodedTexture ktx2;
            if (compress_to_ktx2(rgba, width, height, generate_mipmaps,
                                 ktx2.data)) {
                ktx2.mime_type = "image/ktx2";
                ktx2.has_mipmaps = ktx2_has_multiple_levels(ktx2.data);
                // Keep valid bytes even when the exact-size selector chooses the
                // standard image. Failed/empty/invalid encodes never reach this
                // assignment, so output.ktx2 remains its empty default.
                output.ktx2 = std::move(ktx2);
                output.selected =
                    SelectTextureCandidate(output.standard, output.ktx2);
                output.ktx2_selected = output.selected.mime_type == "image/ktx2";
                if (output.ktx2_selected &&
                    !estimate_texture_gpu_bytes(width, height,
                                                output.selected.has_mipmaps,
                                                output.estimated_selected_gpu_bytes)) {
                    output = TextureCandidateSet{};
                    return false;
                }
            }
        }
        return true;
    } catch (...) {
        output = TextureCandidateSet{};
        return false;
    }
}

// Compatibility wrapper for FBX/SHP and older callers. It owns no filename or
// glTF extension policy: the writer must derive extension and KHR_texture_basisu
// solely from this returned MIME type, not from the compression request flag.
bool process_texture(osg::Texture* texture, std::vector<unsigned char>& image_data,
                     std::string& mime_type, bool enable_texture_compress) {
    image_data.clear();
    mime_type.clear();
    TextureCandidateSet candidates;
    if (!BuildTextureCandidates(texture, enable_texture_compress, candidates)) {
        return false;
    }
    image_data = std::move(candidates.selected.data);
    mime_type = std::move(candidates.selected.mime_type);
    return true;
}

// Function to optimize and simplify mesh data using meshoptimizer
bool optimize_and_simplify_mesh(
    std::vector<VertexData>& vertices,
    size_t& vertex_count,
    std::vector<unsigned int>& indices,
    size_t original_index_count,
    std::vector<unsigned int>& simplified_indices,
    size_t& simplified_index_count,
    const SimplificationParams& params) {
    simplified_indices.clear();
    simplified_index_count = 0;

    // Count fields are part of the public API, so validate them against their
    // backing vectors before any indexed access.  This closes the previous
    // out-of-bounds path in the validation loop itself.
    if (!params.enable_simplification || vertex_count == 0 || original_index_count < 3 ||
        vertex_count > vertices.size() || original_index_count > indices.size() ||
        original_index_count % 3 != 0 || !std::isfinite(params.target_ratio) ||
        params.target_ratio <= 0.0f || params.target_ratio > 1.0f ||
        !std::isfinite(params.target_error) || params.target_error < 0.0f ||
        params.target_error > 1.0f) {
        return false;
    }

    for (size_t i = 0; i < vertex_count; ++i) {
        if (!is_finite_vertex(vertices[i], params)) {
            return false;
        }
    }
    for (size_t i = 0; i < original_index_count; ++i) {
        if (indices[i] >= vertex_count) {
            return false;
        }
    }

    // meshoptimizer accepts a target index count, but only complete triangles
    // are valid for this pipeline.  Round down to a multiple of three and keep
    // at least one triangle.
    size_t target_index_count = static_cast<size_t>(original_index_count * params.target_ratio);
    target_index_count = std::max<size_t>(3, target_index_count - target_index_count % 3);
    target_index_count = std::min(target_index_count, original_index_count);
    if (target_index_count == original_index_count) {
        simplified_indices.assign(indices.begin(), indices.begin() + original_index_count);
        simplified_index_count = original_index_count;
        return true;
    }

    simplified_indices.resize(original_index_count);
    float result_error = 0.0f;

    // Preserve requested attributes in the error metric.  VertexData stores
    // normal and UV fields contiguously, so one strided attribute view can cover
    // normals, UVs, or both without copying another large buffer.
    const float* attributes = nullptr;
    const float* weights = nullptr;
    size_t attribute_count = 0;
    float attribute_weights[5] = {0.5f, 0.5f, 0.5f, 1.0f, 1.0f};
    if (params.preserve_normals && params.preserve_texture_coords) {
        attributes = &vertices[0].nx;
        weights = attribute_weights;
        attribute_count = 5;
    } else if (params.preserve_normals) {
        attributes = &vertices[0].nx;
        weights = attribute_weights;
        attribute_count = 3;
    } else if (params.preserve_texture_coords) {
        attributes = &vertices[0].u;
        weights = attribute_weights + 3;
        attribute_count = 2;
    }

    if (attributes) {
        simplified_index_count = meshopt_simplifyWithAttributes(
            simplified_indices.data(), indices.data(), original_index_count,
            &vertices[0].x, vertex_count, sizeof(VertexData),
            attributes, sizeof(VertexData), weights, attribute_count,
            nullptr, target_index_count, params.target_error, 0, &result_error);
    } else {
        simplified_index_count = meshopt_simplify(
            simplified_indices.data(), indices.data(), original_index_count,
            &vertices[0].x, vertex_count, sizeof(VertexData),
            target_index_count, params.target_error, 0, &result_error);
    }

    if (simplified_index_count == 0 || simplified_index_count > original_index_count ||
        simplified_index_count % 3 != 0) {
        simplified_indices.clear();
        simplified_index_count = 0;
        return false;
    }
    simplified_indices.resize(simplified_index_count);
    if (!std::all_of(simplified_indices.begin(), simplified_indices.end(),
                     [vertex_count](unsigned int index) { return index < vertex_count; })) {
        simplified_indices.clear();
        simplified_index_count = 0;
        return false;
    }

    // Do not remap or compact the shared vertex buffer here.  Multiple OSG
    // primitive sets may reference the same arrays, and changing those arrays
    // while simplifying only one primitive corrupts every other primitive.
    return true;
}

PrimitiveSimplificationResult SimplifyPrimitiveCandidate(
    const osg::Geometry& geometry,
    const NormalizedPrimitive& primitive,
    const SimplificationParams& params) {
    PrimitiveSimplificationResult result;
    if (!params.enable_simplification) {
        return result;
    }
    result.decision = SimplificationDecision::Invalid;

    // Validate all deterministic caller/source errors before invoking
    // meshoptimizer. A later false return from optimize_and_simplify_mesh can
    // then be classified as an operational Failed result instead of conflating
    // malformed input with an optimizer failure.
    if (primitive.indices.empty() || primitive.indices.size() % 3 != 0 ||
        !std::isfinite(params.target_ratio) || params.target_ratio <= 0.0f ||
        params.target_ratio > 1.0f || !std::isfinite(params.target_error) ||
        params.target_error < 0.0f || params.target_error > 1.0f) {
        return result;
    }

    const auto* vertex_array =
        dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
    if (!vertex_array || vertex_array->empty()) {
        return result;
    }
    const std::size_t vertex_count = vertex_array->size();

    const osg::Array* normal_source = geometry.getNormalArray();
    const osg::Array* texcoord_source = geometry.getTexCoordArray(0);
    const auto* normal_array = dynamic_cast<const osg::Vec3Array*>(normal_source);
    const auto* texcoord_array = dynamic_cast<const osg::Vec2Array*>(texcoord_source);

    // An attached array of an unreadable type is malformed regardless of its
    // length. Absence remains optional, matching the legacy path.
    if ((normal_source && !normal_array) ||
        (texcoord_source && !texcoord_array)) {
        return result;
    }

    // Keep the full global index space because meshoptimizer consumes the
    // normalized primitive's original global indices. The mask identifies the
    // only slots owned by this candidate; all other Geometry vertices belong to
    // other primitives and must not participate in this call's validation.
    std::vector<unsigned char> referenced(vertex_count, 0);
    for (std::uint32_t index : primitive.indices) {
        if (static_cast<std::size_t>(index) >= vertex_count ||
            index > std::numeric_limits<unsigned int>::max()) {
            return result;
        }
        referenced[index] = 1;
    }

    // Attribute arrays need only cover the vertices actually used by this
    // primitive. A short normal/UV tail that is referenced exclusively by a
    // different primitive cannot invalidate the current candidate; an index
    // this primitive does reference must still be readable.
    for (std::size_t index = 0; index < vertex_count; ++index) {
        if (!referenced[index]) {
            continue;
        }
        if (params.preserve_normals && normal_array &&
            index >= normal_array->size()) {
            return result;
        }
        if (params.preserve_texture_coords && texcoord_array &&
            index >= texcoord_array->size()) {
            return result;
        }
    }

    SimplificationParams effective_params = params;
    effective_params.preserve_normals =
        params.preserve_normals && normal_array != nullptr;
    effective_params.preserve_texture_coords =
        params.preserve_texture_coords && texcoord_array != nullptr;

    // Geometry is immutable input. Copy positions, optional attributes, and
    // normalized indices into call-local working buffers; meshoptimizer never
    // receives a pointer into an OSG array or PrimitiveSet. This is the key
    // boundary that makes per-primitive fallback independent and prevents a
    // failed candidate from partially rewriting shared Geometry state.
    //
    // Unreferenced slots deliberately retain VertexData's finite zero defaults.
    // The legacy optimizer helper validates its entire working array, but only
    // indices in this primitive reach meshoptimizer. Finite placeholders keep
    // unrelated NaN data from poisoning this candidate without remapping the
    // primitive's global index domain.
    std::vector<VertexData> working_vertices(vertex_count);
    for (std::size_t i = 0; i < vertex_count; ++i) {
        if (!referenced[i]) {
            continue;
        }
        const osg::Vec3& position = vertex_array->at(i);
        VertexData& vertex = working_vertices[i];
        vertex.x = position.x();
        vertex.y = position.y();
        vertex.z = position.z();
        if (effective_params.preserve_normals) {
            const osg::Vec3& normal = normal_array->at(i);
            vertex.nx = normal.x();
            vertex.ny = normal.y();
            vertex.nz = normal.z();
        }
        if (effective_params.preserve_texture_coords) {
            const osg::Vec2& texcoord = texcoord_array->at(i);
            vertex.u = texcoord.x();
            vertex.v = texcoord.y();
        }
        if (!is_finite_vertex(vertex, effective_params)) {
            return result;
        }
    }

    std::vector<unsigned int> working_indices(
        primitive.indices.begin(), primitive.indices.end());
    const std::vector<unsigned int> original_indices = working_indices;
    std::size_t working_vertex_count = working_vertices.size();
    std::vector<unsigned int> simplified_indices;
    std::size_t simplified_index_count = 0;
    if (!optimize_and_simplify_mesh(
            working_vertices, working_vertex_count, working_indices,
            working_indices.size(), simplified_indices,
            simplified_index_count, effective_params)) {
        result.decision = SimplificationDecision::Failed;
        return result;
    }

    // Treat any unusable optimizer output as a local operational failure. No
    // caller-visible indices are exposed in this state, so another primitive's
    // valid candidate can still be considered and adopted independently.
    if (simplified_indices.empty() ||
        simplified_indices.size() != simplified_index_count ||
        simplified_indices.size() % 3 != 0 ||
        simplified_indices.size() > original_indices.size() ||
        !std::all_of(simplified_indices.begin(), simplified_indices.end(),
                     [vertex_count](unsigned int index) {
                         return static_cast<std::size_t>(index) < vertex_count;
                     })) {
        result.decision = SimplificationDecision::Failed;
        return result;
    }

    // Adoption is deliberately stricter than optimizer success: only a valid,
    // non-empty triangle list with a strictly smaller index count may replace
    // the normalized source. Equal/reordered output is reported as Unchanged
    // and the original normalized order is retained.
    if (simplified_indices.size() >= original_indices.size() ||
        simplified_indices == original_indices) {
        result.decision = SimplificationDecision::Unchanged;
        result.indices = primitive.indices;
        return result;
    }

    result.decision = SimplificationDecision::Adopted;
    result.indices.assign(simplified_indices.begin(), simplified_indices.end());
    return result;
}

// Function to simplify mesh geometry using meshoptimizer
bool simplify_mesh_geometry(osg::Geometry* geometry, const SimplificationParams& params) {
    if (!params.enable_simplification || !geometry) {
        return false;
    }

    osg::Vec3Array* vertexArray = dynamic_cast<osg::Vec3Array*>(geometry->getVertexArray());
    if (!vertexArray || vertexArray->empty()) {
        return false;
    }
    if (geometry->getNumPrimitiveSets() == 0) {
        return false;
    }

    const size_t vertex_count = vertexArray->size();

    // Get normals if available and should be preserved
    osg::Vec3Array* normalArray = dynamic_cast<osg::Vec3Array*>(geometry->getNormalArray());
    bool hasNormals = params.preserve_normals && normalArray && normalArray->size() == vertex_count;

    // Get texture coordinates if available and should be preserved
    osg::Vec2Array* texCoordArray = dynamic_cast<osg::Vec2Array*>(geometry->getTexCoordArray(0));
    bool hasTexCoords = params.preserve_texture_coords && texCoordArray && texCoordArray->size() == vertex_count;
    SimplificationParams effective_params = params;
    // Only include attributes that are genuinely bound per vertex. Passing a
    // fabricated all-zero normal/UV stream wastes work and suggests a preserve
    // guarantee that the source geometry cannot provide.
    effective_params.preserve_normals = hasNormals;
    effective_params.preserve_texture_coords = hasTexCoords;

    std::vector<VertexData> vertices(vertex_count);
    for (size_t i = 0; i < vertex_count; ++i) {
        const osg::Vec3& vertex = vertexArray->at(i);
        vertices[i].x = vertex.x();
        vertices[i].y = vertex.y();
        vertices[i].z = vertex.z();
        if (hasNormals) {
            const osg::Vec3& normal = normalArray->at(i);
            vertices[i].nx = normal.x();
            vertices[i].ny = normal.y();
            vertices[i].nz = normal.z();
        } else {
            vertices[i].nx = 0.0f;
            vertices[i].ny = 0.0f;
            vertices[i].nz = 0.0f;
        }

        if (hasTexCoords) {
            const osg::Vec2& texcoord = texCoordArray->at(i);
            vertices[i].u = texcoord.x();
            vertices[i].v = texcoord.y();
        } else {
            vertices[i].u = 0.0f;
            vertices[i].v = 0.0f;
        }
    }

    // Build every replacement before touching the geometry.  If any primitive
    // is unsupported or invalid, the function returns with the entire OSG
    // object unchanged instead of leaving a half-simplified mesh behind.
    std::vector<osg::ref_ptr<osg::PrimitiveSet>> replacements;
    replacements.reserve(geometry->getNumPrimitiveSets());
    for (unsigned int primitive_index = 0;
         primitive_index < geometry->getNumPrimitiveSets(); ++primitive_index) {
        osg::PrimitiveSet* primitive_set = geometry->getPrimitiveSet(primitive_index);
        NormalizedPrimitive normalized;
        const PrimitiveConversionStatus conversion_status =
            ExtractTriangleIndices(primitive_set, vertex_count, normalized);
        if (conversion_status == PrimitiveConversionStatus::Unsupported ||
            conversion_status == PrimitiveConversionStatus::Invalid) {
            return false;
        }
        std::vector<unsigned int> indices(
            normalized.indices.begin(), normalized.indices.end());

        std::vector<VertexData> working_vertices = vertices;
        size_t working_vertex_count = vertex_count;
        std::vector<unsigned int> simplified_indices;
        size_t simplified_index_count = 0;
        if (!optimize_and_simplify_mesh(
                working_vertices, working_vertex_count, indices, indices.size(),
                simplified_indices, simplified_index_count, effective_params)) {
            return false;
        }

        if (simplified_indices == indices && !normalized.topology_changed) {
            replacements.emplace_back(primitive_set);
            continue;
        }
        osg::ref_ptr<osg::DrawElementsUInt> simplified =
            new osg::DrawElementsUInt(GL_TRIANGLES);
        simplified->insert(simplified->end(), simplified_indices.begin(), simplified_indices.end());
        replacements.emplace_back(simplified.get());
    }

    for (unsigned int i = 0; i < replacements.size(); ++i) {
        geometry->setPrimitiveSet(i, replacements[i]);
    }
    geometry->dirtyBound();
    geometry->dirtyGLObjects();
    return true;
}

namespace mesh_processor_detail {
namespace {

bool checked_multiply(
    std::size_t lhs, std::size_t rhs, std::size_t& product) {
    if (lhs != 0 &&
        rhs > std::numeric_limits<std::size_t>::max() / lhs) {
        return false;
    }
    product = lhs * rhs;
    return true;
}

bool checked_add(
    std::size_t lhs, std::size_t rhs, std::size_t& sum) {
    if (rhs > std::numeric_limits<std::size_t>::max() - lhs) {
        return false;
    }
    sum = lhs + rhs;
    return true;
}

} // namespace

DracoDecision ClassifyDracoCandidateSize(
    std::size_t encoded_bytes,
    std::size_t index_count,
    std::size_t index_component_bytes,
    std::size_t point_count,
    std::size_t attribute_bytes_per_point,
    std::size_t& raw_payload_bytes) {
    raw_payload_bytes = 0;

    // Keep both products and their sum checked. A wrapped raw size could turn a
    // larger/corrupt encoded candidate into an apparent win, so overflow is an
    // invalid candidate and must never reach the size comparison.
    std::size_t index_bytes = 0;
    std::size_t attribute_bytes = 0;
    std::size_t total_bytes = 0;
    if (!checked_multiply(
            index_count, index_component_bytes, index_bytes) ||
        !checked_multiply(
            point_count, attribute_bytes_per_point, attribute_bytes) ||
        !checked_add(index_bytes, attribute_bytes, total_bytes)) {
        return DracoDecision::Invalid;
    }
    raw_payload_bytes = total_bytes;

    // Draco reported success but produced no bytes. Treating 0 < raw as
    // Adopted would create an extension with an empty payload and make the
    // compatibility wrapper report success for unusable output.
    if (encoded_bytes == 0) {
        return DracoDecision::EncodeFailed;
    }
    return encoded_bytes < raw_payload_bytes
               ? DracoDecision::Adopted
               : DracoDecision::NoSizeBenefit;
}

bool CanRepresentDracoCounts(
    std::size_t point_count, std::size_t face_count) {
    const std::size_t maximum_count =
        std::numeric_limits<std::uint32_t>::max();
    return point_count <= maximum_count && face_count <= maximum_count;
}

bool CanAppendDracoPoint(std::size_t current_point_count) {
    // UINT32_MAX is the unmapped/invalid PointIndex sentinel. Checking before
    // the narrowing cast guarantees every assigned local index remains in
    // [0, UINT32_MAX - 1].
    return current_point_count <
           static_cast<std::size_t>(
               std::numeric_limits<std::uint32_t>::max());
}

} // namespace mesh_processor_detail

namespace {

bool is_implicit_or_per_vertex_binding(const osg::Array* array) {
    if (!array) {
        return false;
    }
    // Older project paths attach arrays without spelling out BIND_PER_VERTEX.
    // BIND_UNDEFINED is accepted only when the array length still proves a
    // one-value-per-source-vertex layout; every other binding is incompatible
    // with the single old->local remap shared by POSITION/NORMAL/TEXCOORD_0.
    const osg::Array::Binding binding = array->getBinding();
    return binding == osg::Array::BIND_UNDEFINED ||
           binding == osg::Array::BIND_PER_VERTEX;
}

DracoPrimitiveResult compress_primitive_candidate_impl(
    const osg::Geometry& geometry,
    const std::vector<std::uint32_t>& global_triangle_indices,
    const DracoCompressionParams& params,
    const std::vector<float>* batch_ids,
    int* out_batch_attribute_id) {
    DracoPrimitiveResult result;
    if (out_batch_attribute_id) {
        *out_batch_attribute_id = -1;
    }

    const auto* positions =
        dynamic_cast<const osg::Vec3Array*>(geometry.getVertexArray());
    if (!positions) {
        result.decision = DracoDecision::Unsupported;
        return result;
    }
    if (positions->empty() || global_triangle_indices.size() < 3 ||
        global_triangle_indices.size() % 3 != 0) {
        return result;
    }

    const osg::Array* normal_source = geometry.getNormalArray();
    const osg::Array* texcoord_source = geometry.getTexCoordArray(0);
    const auto* normals = dynamic_cast<const osg::Vec3Array*>(normal_source);
    const auto* texcoords = dynamic_cast<const osg::Vec2Array*>(texcoord_source);
    const std::size_t source_vertex_count = positions->size();

    // Optional attributes may be absent, but an attached attribute must use the
    // same global per-vertex domain as POSITION. Silently dropping a malformed
    // array would make the glTF accessor and Draco extension describe different
    // attribute sets, so this primitive alone is rejected instead.
    if ((normal_source &&
         (!normals || normals->size() != source_vertex_count ||
          !is_implicit_or_per_vertex_binding(normal_source))) ||
        (texcoord_source &&
         (!texcoords || texcoords->size() != source_vertex_count ||
          !is_implicit_or_per_vertex_binding(texcoord_source))) ||
        (batch_ids && batch_ids->size() != source_vertex_count)) {
        return result;
    }

    try {
        const std::uint32_t unmapped =
            std::numeric_limits<std::uint32_t>::max();
        std::vector<std::uint32_t> global_to_local(
            source_vertex_count, unmapped);
        result.local_triangle_indices.reserve(global_triangle_indices.size());
        result.source_vertex_indices.reserve(
            std::min(source_vertex_count, global_triangle_indices.size()));

        // Build one stable first-use map for this primitive only. All copied
        // attributes follow source_vertex_indices, and every face follows the
        // matching local index stream. This is the boundary that prevents a
        // second glTF primitive from reusing this primitive's vertex numbering.
        for (std::size_t triangle = 0;
             triangle < global_triangle_indices.size(); triangle += 3) {
            const std::uint32_t a = global_triangle_indices[triangle];
            const std::uint32_t b = global_triangle_indices[triangle + 1];
            const std::uint32_t c = global_triangle_indices[triangle + 2];
            if (a >= source_vertex_count || b >= source_vertex_count ||
                c >= source_vertex_count || a == b || b == c || a == c) {
                result.source_vertex_indices.clear();
                result.local_triangle_indices.clear();
                return result;
            }

            for (const std::uint32_t global_index : {a, b, c}) {
                std::uint32_t& local_index = global_to_local[global_index];
                if (local_index == unmapped) {
                    // UINT32_MAX is both our unmapped marker and Draco's
                    // invalid PointIndex. Check capacity before narrowing so
                    // the sentinel can never become a real local index.
                    if (!mesh_processor_detail::CanAppendDracoPoint(
                            result.source_vertex_indices.size())) {
                        result.source_vertex_indices.clear();
                        result.local_triangle_indices.clear();
                        return result;
                    }
                    local_index = static_cast<std::uint32_t>(
                        result.source_vertex_indices.size());
                    result.source_vertex_indices.push_back(global_index);
                }
                result.local_triangle_indices.push_back(local_index);
            }
        }

        result.point_count = result.source_vertex_indices.size();
        const std::size_t face_count =
            result.local_triangle_indices.size() / 3;
        if (result.point_count == 0 ||
            !mesh_processor_detail::CanRepresentDracoCounts(
                result.point_count, face_count)) {
            result.source_vertex_indices.clear();
            result.local_triangle_indices.clear();
            return result;
        }
        // PointIndex, FaceIndex, and AttributeValueIndex are uint32_t in the
        // linked Draco headers. The helper has proved these narrowing casts
        // safe and also kept UINT32_MAX out of every actual index value.
        const std::uint32_t draco_point_count =
            static_cast<std::uint32_t>(result.point_count);
        const std::uint32_t draco_face_count =
            static_cast<std::uint32_t>(face_count);

        osg::Vec3f minimum(
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max(),
            std::numeric_limits<float>::max());
        osg::Vec3f maximum(
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest(),
            std::numeric_limits<float>::lowest());
        for (const std::uint32_t source_index : result.source_vertex_indices) {
            const osg::Vec3& position = positions->at(source_index);
            if (!std::isfinite(position.x()) || !std::isfinite(position.y()) ||
                !std::isfinite(position.z())) {
                return result;
            }
            minimum.x() = std::min(minimum.x(), static_cast<float>(position.x()));
            minimum.y() = std::min(minimum.y(), static_cast<float>(position.y()));
            minimum.z() = std::min(minimum.z(), static_cast<float>(position.z()));
            maximum.x() = std::max(maximum.x(), static_cast<float>(position.x()));
            maximum.y() = std::max(maximum.y(), static_cast<float>(position.y()));
            maximum.z() = std::max(maximum.z(), static_cast<float>(position.z()));

            if (normals) {
                const osg::Vec3& normal = normals->at(source_index);
                if (!std::isfinite(normal.x()) || !std::isfinite(normal.y()) ||
                    !std::isfinite(normal.z())) {
                    return result;
                }
            }
            if (texcoords) {
                const osg::Vec2& texcoord = texcoords->at(source_index);
                if (!std::isfinite(texcoord.x()) ||
                    !std::isfinite(texcoord.y())) {
                    return result;
                }
            }
            if (batch_ids && !std::isfinite((*batch_ids)[source_index])) {
                return result;
            }
        }
        result.position_min = minimum;
        result.position_max = maximum;

        std::unique_ptr<draco::Mesh> mesh(new draco::Mesh());
        mesh->set_num_points(draco_point_count);

        draco::GeometryAttribute position_attribute;
        position_attribute.Init(
            draco::GeometryAttribute::POSITION, nullptr, 3, draco::DT_FLOAT32,
            false, sizeof(float) * 3, 0);
        result.position_attribute_id = mesh->AddAttribute(
            position_attribute, true, draco_point_count);
        if (result.position_attribute_id < 0) {
            result.decision = DracoDecision::EncodeFailed;
            return result;
        }

        for (std::size_t local_index = 0;
             local_index < result.point_count; ++local_index) {
            const osg::Vec3& source =
                positions->at(result.source_vertex_indices[local_index]);
            const float value[3] = {
                static_cast<float>(source.x()),
                static_cast<float>(source.y()),
                static_cast<float>(source.z())};
            mesh->attribute(result.position_attribute_id)->SetAttributeValue(
                draco::AttributeValueIndex(
                    static_cast<std::uint32_t>(local_index)),
                value);
        }

        if (normals) {
            draco::GeometryAttribute normal_attribute;
            normal_attribute.Init(
                draco::GeometryAttribute::NORMAL, nullptr, 3,
                draco::DT_FLOAT32, false, sizeof(float) * 3, 0);
            result.normal_attribute_id = mesh->AddAttribute(
                normal_attribute, true, draco_point_count);
            if (result.normal_attribute_id < 0) {
                result.decision = DracoDecision::EncodeFailed;
                return result;
            }
            for (std::size_t local_index = 0;
                 local_index < result.point_count; ++local_index) {
                const osg::Vec3& source =
                    normals->at(result.source_vertex_indices[local_index]);
                const float value[3] = {
                    static_cast<float>(source.x()),
                    static_cast<float>(source.y()),
                    static_cast<float>(source.z())};
                mesh->attribute(result.normal_attribute_id)->SetAttributeValue(
                    draco::AttributeValueIndex(
                        static_cast<std::uint32_t>(local_index)),
                    value);
            }
        }

        if (texcoords) {
            draco::GeometryAttribute texcoord_attribute;
            texcoord_attribute.Init(
                draco::GeometryAttribute::TEX_COORD, nullptr, 2,
                draco::DT_FLOAT32, false, sizeof(float) * 2, 0);
            result.texcoord_attribute_id = mesh->AddAttribute(
                texcoord_attribute, true, draco_point_count);
            if (result.texcoord_attribute_id < 0) {
                result.decision = DracoDecision::EncodeFailed;
                return result;
            }
            for (std::size_t local_index = 0;
                 local_index < result.point_count; ++local_index) {
                const osg::Vec2& source =
                    texcoords->at(result.source_vertex_indices[local_index]);
                const float value[2] = {
                    static_cast<float>(source.x()),
                    static_cast<float>(source.y())};
                mesh->attribute(result.texcoord_attribute_id)->SetAttributeValue(
                    draco::AttributeValueIndex(
                        static_cast<std::uint32_t>(local_index)),
                    value);
            }
        }

        if (batch_ids) {
            draco::GeometryAttribute batch_attribute;
            batch_attribute.Init(
                draco::GeometryAttribute::GENERIC, nullptr, 1,
                draco::DT_FLOAT32, false, sizeof(float), 0);
            const int batch_attribute_id = mesh->AddAttribute(
                batch_attribute, true, draco_point_count);
            if (batch_attribute_id < 0) {
                result.decision = DracoDecision::EncodeFailed;
                return result;
            }
            if (out_batch_attribute_id) {
                *out_batch_attribute_id = batch_attribute_id;
            }
            for (std::size_t local_index = 0;
                 local_index < result.point_count; ++local_index) {
                const float value =
                    (*batch_ids)[result.source_vertex_indices[local_index]];
                mesh->attribute(batch_attribute_id)->SetAttributeValue(
                    draco::AttributeValueIndex(
                        static_cast<std::uint32_t>(local_index)),
                    &value);
            }
        }

        mesh->SetNumFaces(draco_face_count);
        for (std::size_t face_index = 0;
             face_index < draco_face_count; ++face_index) {
            const std::size_t triangle = face_index * 3;
            draco::Mesh::Face face;
            face[0] = result.local_triangle_indices[triangle];
            face[1] = result.local_triangle_indices[triangle + 1];
            face[2] = result.local_triangle_indices[triangle + 2];
            mesh->SetFace(
                draco::FaceIndex(
                    static_cast<std::uint32_t>(face_index)),
                face);
        }

        draco::Encoder encoder;
        encoder.SetSpeedOptions(5, 5);
        encoder.SetAttributeQuantization(
            draco::GeometryAttribute::POSITION,
            params.position_quantization_bits);
        if (normals) {
            encoder.SetAttributeQuantization(
                draco::GeometryAttribute::NORMAL,
                params.normal_quantization_bits);
        }
        if (texcoords) {
            encoder.SetAttributeQuantization(
                draco::GeometryAttribute::TEX_COORD,
                params.tex_coord_quantization_bits);
        }
        if (batch_ids) {
            encoder.SetAttributeQuantization(
                draco::GeometryAttribute::GENERIC,
                params.generic_quantization_bits);
        }

        draco::EncoderBuffer buffer;
        const draco::Status status = encoder.EncodeMeshToBuffer(*mesh, &buffer);
        if (!status.ok()) {
            result.decision = DracoDecision::EncodeFailed;
            return result;
        }

        // Compare against the local, not whole-Geometry, raw representation.
        // glTF permits U8/U16/U32 triangle indices, so the smallest component
        // able to address this primitive's local points is used. Task 7 owns
        // the final extension/JSON/alignment decision and may still reject an
        // apparently beneficial Draco candidate at complete-B3DM granularity.
        const std::size_t index_component_bytes =
            result.point_count <= 256 ? 1 :
            (result.point_count <= 65536 ? 2 : 4);
        const std::size_t attribute_bytes_per_point =
            sizeof(float) * (3 + (normals ? 3 : 0) +
                             (texcoords ? 2 : 0) +
                             (batch_ids ? 1 : 0));
        result.decision = mesh_processor_detail::ClassifyDracoCandidateSize(
            buffer.size(),
            result.local_triangle_indices.size(),
            index_component_bytes,
            result.point_count,
            attribute_bytes_per_point,
            result.raw_payload_bytes);
        if (result.decision == DracoDecision::Invalid ||
            result.decision == DracoDecision::EncodeFailed) {
            return result;
        }

        result.data.resize(buffer.size());
        std::memcpy(result.data.data(), buffer.data(), buffer.size());
        return result;
    } catch (const std::bad_alloc&) {
        return result;
    } catch (const std::length_error&) {
        return result;
    }
}

} // namespace

DracoPrimitiveResult CompressPrimitiveCandidate(
    const osg::Geometry& geometry,
    const std::vector<std::uint32_t>& global_triangle_indices,
    const DracoCompressionParams& params) {
    // The candidate API intentionally ignores enable_compression: callers
    // decide whether to request a candidate. This keeps the result pure and
    // independently testable; flag interpretation remains at wrapper/writer.
    return compress_primitive_candidate_impl(
        geometry, global_triangle_indices, params, nullptr, nullptr);
}

// Compatibility wrapper for existing FBX/SHP and pre-Task-6 OSGB callers.
bool compress_mesh_geometry(osg::Geometry* geometry,
                           const DracoCompressionParams& params,
                           std::vector<unsigned char>& compressed_data,
                           size_t& compressed_size,
                           int* out_position_att_id,
                           int* out_normal_att_id,
                           int* out_texcoord_att_id,
                           int* out_batchid_att_id,
                           const std::vector<float>* batch_ids) {
    compressed_data.clear();
    compressed_size = 0;
    if (out_position_att_id) *out_position_att_id = -1;
    if (out_normal_att_id) *out_normal_att_id = -1;
    if (out_texcoord_att_id) *out_texcoord_att_id = -1;
    if (out_batchid_att_id) *out_batchid_att_id = -1;

    if (!params.enable_compression || !geometry ||
        geometry->getNumPrimitiveSets() != 1) {
        return false;
    }
    const auto* positions =
        dynamic_cast<const osg::Vec3Array*>(geometry->getVertexArray());
    if (!positions || positions->empty()) {
        return false;
    }

    // Legacy callers provide an OSG primitive instead of Task 2's final index
    // vector. Normalize that one surface primitive first, then encode without
    // mutating the source Geometry. Multi-primitive callers fail locally rather
    // than sharing one payload across multiple glTF primitives.
    NormalizedPrimitive normalized;
    const PrimitiveConversionStatus normalization = ExtractTriangleIndices(
        geometry->getPrimitiveSet(0), positions->size(), normalized);
    if (normalization == PrimitiveConversionStatus::Unsupported ||
        normalization == PrimitiveConversionStatus::Invalid) {
        return false;
    }

    int batch_attribute_id = -1;
    DracoPrimitiveResult candidate;
    if (batch_ids) {
        // The public OSGB candidate has no batch semantic. This private path
        // preserves the existing FBX/SHP generic attribute while retaining the
        // identical local remap and per-primitive failure boundary.
        candidate = compress_primitive_candidate_impl(
            *geometry, normalized.indices, params, batch_ids,
            &batch_attribute_id);
    } else {
        candidate = CompressPrimitiveCandidate(
            *geometry, normalized.indices, params);
    }
    if ((candidate.decision != DracoDecision::Adopted &&
         candidate.decision != DracoDecision::NoSizeBenefit) ||
        candidate.data.empty()) {
        return false;
    }

    compressed_data = std::move(candidate.data);
    compressed_size = compressed_data.size();
    if (out_position_att_id) {
        *out_position_att_id = candidate.position_attribute_id;
    }
    if (out_normal_att_id) {
        *out_normal_att_id = candidate.normal_attribute_id;
    }
    if (out_texcoord_att_id) {
        *out_texcoord_att_id = candidate.texcoord_attribute_id;
    }
    if (out_batchid_att_id) {
        *out_batchid_att_id = batch_attribute_id;
    }
    return true;
}

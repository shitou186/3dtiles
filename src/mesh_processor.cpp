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


bool IsValidKtx2Data(const std::vector<unsigned char>& data) {
    static constexpr unsigned char kIdentifier[] = {
        0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb,
        0x0d, 0x0a, 0x1a, 0x0a};
    return data.size() >= sizeof(kIdentifier) &&
           std::equal(std::begin(kIdentifier), std::end(kIdentifier), data.begin());
}

// Function to compress image data to KTX2 using Basis Universal
bool compress_to_ktx2(const std::vector<unsigned char>& rgba_data, int width, int height,
                      std::vector<unsigned char>& ktx2_data) {
    ktx2_data.clear();
    try {
        if (width <= 0 || height <= 0) {
            return false;
        }

        const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
        if (pixel_count > std::numeric_limits<size_t>::max() / 4 ||
            rgba_data.size() != pixel_count * 4) {
            return false;
        }

        // Serialize separate encoder invocations; Basis may still parallelize
        // the work inside this invocation via cFlagThreaded.
        std::lock_guard<std::mutex> lock(g_basisu_mutex);

        // Initialization is process-wide and must happen exactly once.
        static std::once_flag basisu_initialized;
        std::call_once(basisu_initialized, []() {
            basisu::basisu_encoder_init();
        });

        basisu::vector<basisu::image> source_images;
        source_images.push_back(basisu::image(rgba_data.data(), width, height, 4));
        constexpr unsigned int quality_level = 128;
        std::size_t file_size = 0;

        // cFlagThreaded is intentionally retained: the outer mutex prevents
        // concurrent encoder instances, while this flag speeds up one instance.
        unsigned int basis_flags = quality_level | basisu::cFlagKTX2 |
                                   basisu::cFlagGenMipsWrap | basisu::cFlagThreaded;
#ifdef DEBUG
        basis_flags |= basisu::cFlagDebug | basisu::cFlagPrintStatus;
#endif
        std::unique_ptr<void, BasisDataDeleter> encoded(basisu::basis_compress(
            basist::basis_tex_format::cETC1S, source_images,
            basis_flags, 1.0f,
            &file_size, nullptr
        ));

        if (!encoded || file_size == 0) {
            return false;
        }

        // RAII guarantees basis_free_data() even if vector allocation throws.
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

// Convert one OSG image into a glTF-supported embedded image.  The MIME type is
// part of the result contract: callers must decide whether to emit
// KHR_texture_basisu from this value, never merely from the request flag.
bool process_texture(osg::Texture* tex, std::vector<unsigned char>& image_data,
                     std::string& mime_type, bool enable_texture_compress) {
    image_data.clear();
    mime_type.clear();

    if (!tex || tex->getNumImages() == 0) {
        return false;
    }
    const osg::Image* image = tex->getImage(0);
    if (!image || !image->data() || image->s() <= 0 || image->t() <= 0 ||
        image->getDataType() != GL_UNSIGNED_BYTE) {
        return false;
    }

    const int width = image->s();
    const int height = image->t();
    if (width > std::numeric_limits<int>::max() / 4) {
        return false;
    }
    const size_t pixel_count = static_cast<size_t>(width) * static_cast<size_t>(height);
    if (pixel_count > std::numeric_limits<size_t>::max() / 4) {
        return false;
    }

    const GLenum format = image->getPixelFormat();
    const size_t source_channels = (format == GL_RGB || format == GL_BGR) ? 3 :
                                   (format == GL_RGBA || format == GL_BGRA) ? 4 : 0;
    if (source_channels == 0) {
        // Do not silently replace unsupported source data with a white texture:
        // that hides conversion failures and produces visually incorrect tiles.
        return false;
    }

    const size_t packed_row_size = static_cast<size_t>(width) * source_channels;
    const size_t row_step = image->getRowStepInBytes();
    const size_t total_size = image->getTotalSizeInBytes();
    if (row_step < packed_row_size ||
        static_cast<size_t>(height - 1) > (std::numeric_limits<size_t>::max() - packed_row_size) / row_step ||
        total_size < static_cast<size_t>(height - 1) * row_step + packed_row_size) {
        return false;
    }

    std::vector<unsigned char> rgba(pixel_count * 4);
    std::vector<unsigned char> rgb(pixel_count * 3);
    const unsigned char* source = image->data();
    const bool source_has_alpha = source_channels == 4;
    for (int row = 0; row < height; ++row) {
        const unsigned char* source_row = source + static_cast<size_t>(row) * row_step;
        for (int column = 0; column < width; ++column) {
            const unsigned char* source_pixel = source_row + static_cast<size_t>(column) * source_channels;
            const size_t pixel = static_cast<size_t>(row) * width + column;
            const bool source_is_bgr = format == GL_BGR || format == GL_BGRA;
            const unsigned char red = source_pixel[source_is_bgr ? 2 : 0];
            const unsigned char green = source_pixel[1];
            const unsigned char blue = source_pixel[source_is_bgr ? 0 : 2];
            const unsigned char alpha = source_has_alpha ? source_pixel[3] : 255;

            rgb[pixel * 3 + 0] = red;
            rgb[pixel * 3 + 1] = green;
            rgb[pixel * 3 + 2] = blue;
            rgba[pixel * 4 + 0] = red;
            rgba[pixel * 4 + 1] = green;
            rgba[pixel * 4 + 2] = blue;
            rgba[pixel * 4 + 3] = alpha;
        }
    }

    if (enable_texture_compress) {
        std::vector<unsigned char> ktx2_data;
        if (compress_to_ktx2(rgba, width, height, ktx2_data)) {
            image_data = std::move(ktx2_data);
            mime_type = "image/ktx2";
            return true;
        }
        // Compression failure is recoverable.  Fall through to a standard glTF
        // image format and let the returned MIME type drive glTF metadata.
    }

    std::vector<char> encoded;
    int write_ok = 0;
    if (source_has_alpha) {
        // JPEG cannot preserve alpha.  PNG is the lossless fallback for RGBA and
        // BGRA sources, including images whose alpha happens to be fully opaque.
        write_ok = stbi_write_png_to_func(write_buf, &encoded, width, height, 4,
                                          rgba.data(), width * 4);
        mime_type = "image/png";
    } else {
        write_ok = stbi_write_jpg_to_func(write_buf, &encoded, width, height, 3,
                                          rgb.data(), 80);
        mime_type = "image/jpeg";
    }

    if (write_ok == 0 || encoded.empty()) {
        mime_type.clear();
        return false;
    }
    image_data.assign(encoded.begin(), encoded.end());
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

// Function to compress mesh geometry using Draco
bool compress_mesh_geometry(osg::Geometry* geometry, const DracoCompressionParams& params,
                           std::vector<unsigned char>& compressed_data, size_t& compressed_size,
                           int* out_position_att_id, int* out_normal_att_id,
                           int* out_texcoord_att_id, int* out_batchid_att_id,
                           const std::vector<float>* batchIds) {
    compressed_data.clear();
    compressed_size = 0;
    if (out_position_att_id) *out_position_att_id = -1;
    if (out_normal_att_id) *out_normal_att_id = -1;
    if (out_texcoord_att_id) *out_texcoord_att_id = -1;
    if (out_batchid_att_id) *out_batchid_att_id = -1;

    // One Draco payload describes exactly one glTF primitive. Until the writer
    // encodes primitive sets independently, any multi-primitive geometry must
    // use the uncompressed path instead of reusing primitive zero's stream.
    if (!params.enable_compression || !geometry || geometry->getNumPrimitiveSets() != 1) {
        return false;
    }

    // Get vertex array
    osg::Vec3Array* vertexArray = dynamic_cast<osg::Vec3Array*>(geometry->getVertexArray());
    if (!vertexArray || vertexArray->empty()) {
        return false;
    }

    // Create Draco mesh
    std::unique_ptr<draco::Mesh> dracoMesh(new draco::Mesh());

    // Set up vertices
    const size_t vertexCount = vertexArray->size();
    // The glTF writer exposes any attached normal/UV array. A Draco stream that
    // silently omits a mismatched array would leave a no-bufferView accessor
    // which is not backed by the extension. Fall back to uncompressed output.
    osg::Array* normalSource = geometry->getNormalArray();
    osg::Array* texcoordSource = geometry->getTexCoordArray(0);
    const auto* checkedNormals = dynamic_cast<const osg::Vec3Array*>(normalSource);
    const auto* checkedTexcoords = dynamic_cast<const osg::Vec2Array*>(texcoordSource);
    if ((normalSource && (!checkedNormals || checkedNormals->size() != vertexCount)) ||
        (texcoordSource && (!checkedTexcoords || checkedTexcoords->size() != vertexCount))) {
        return false;
    }

    osg::PrimitiveSet* primitiveSet = geometry->getPrimitiveSet(0);
    if (!primitiveSet || primitiveSet->getMode() != GL_TRIANGLES) {
        return false;
    }
    // DrawArrays may expose only a (first,count) subrange while this encoder
    // currently writes the entire vertex stream. Reject it until the writer and
    // encoder share a subrange-remapping implementation.
    if (primitiveSet->getType() == osg::PrimitiveSet::DrawArraysPrimitiveType) {
        return false;
    }
    const size_t numIndices = primitiveSet->getNumIndices();
    if (numIndices < 3 || numIndices % 3 != 0) {
        return false;
    }
    for (size_t index = 0; index < numIndices; ++index) {
        if (primitiveSet->index(index) >= vertexCount) {
            return false;
        }
    }
    dracoMesh->set_num_points(vertexCount);

    // Add position attribute
    draco::GeometryAttribute posAttr;
    posAttr.Init(draco::GeometryAttribute::POSITION, nullptr, 3, draco::DT_FLOAT32, false, sizeof(float) * 3, 0);
    int posAttId = dracoMesh->AddAttribute(posAttr, true, vertexCount);
    if (out_position_att_id) *out_position_att_id = posAttId;

    // Copy vertex positions
    for (size_t i = 0; i < vertexCount; ++i) {
        const osg::Vec3& vertex = vertexArray->at(i);
        const float pos[3] = { static_cast<float>(vertex.x()), static_cast<float>(vertex.y()), static_cast<float>(vertex.z()) };
        dracoMesh->attribute(posAttId)->SetAttributeValue(draco::AttributeValueIndex(i), &pos[0]);
    }

    // Handle normals if present
    osg::Vec3Array* normalArray = dynamic_cast<osg::Vec3Array*>(geometry->getNormalArray());
    if (normalArray && normalArray->size() == vertexCount) {
        draco::GeometryAttribute normalAttr;
        normalAttr.Init(draco::GeometryAttribute::NORMAL, nullptr, 3, draco::DT_FLOAT32, false, sizeof(float) * 3, 0);
        int normalAttId = dracoMesh->AddAttribute(normalAttr, true, vertexCount);
        if (out_normal_att_id) *out_normal_att_id = normalAttId;

        // Copy normals
        for (size_t i = 0; i < vertexCount; ++i) {
            const osg::Vec3& normal = normalArray->at(i);
            const float norm[3] = { static_cast<float>(normal.x()), static_cast<float>(normal.y()), static_cast<float>(normal.z()) };
            dracoMesh->attribute(normalAttId)->SetAttributeValue(draco::AttributeValueIndex(i), &norm[0]);
        }
    }

    // Handle texture coordinates if present
    osg::Vec2Array* texCoordArray = dynamic_cast<osg::Vec2Array*>(geometry->getTexCoordArray(0));
    if (texCoordArray && texCoordArray->size() == vertexCount) {
        draco::GeometryAttribute uvAttr;
        uvAttr.Init(draco::GeometryAttribute::TEX_COORD, nullptr, 2, draco::DT_FLOAT32, false, sizeof(float) * 2, 0);
        int uvAttId = dracoMesh->AddAttribute(uvAttr, true, vertexCount);
        if (out_texcoord_att_id) *out_texcoord_att_id = uvAttId;

        for (size_t i = 0; i < vertexCount; ++i) {
            const osg::Vec2& uv = texCoordArray->at(i);
            const float tex[2] = { static_cast<float>(uv.x()), static_cast<float>(uv.y()) };
            dracoMesh->attribute(uvAttId)->SetAttributeValue(draco::AttributeValueIndex(i), &tex[0]);
        }
    }

    // Handle Batch IDs if present
    if (batchIds && batchIds->size() == vertexCount) {
        draco::GeometryAttribute batchIdAttr;
        batchIdAttr.Init(draco::GeometryAttribute::GENERIC, nullptr, 1, draco::DT_FLOAT32, false, sizeof(float), 0);
        int batchIdAttId = dracoMesh->AddAttribute(batchIdAttr, true, vertexCount);
        if (out_batchid_att_id) *out_batchid_att_id = batchIdAttId;

        for (size_t i = 0; i < vertexCount; ++i) {
            float val = (*batchIds)[i];
            dracoMesh->attribute(batchIdAttId)->SetAttributeValue(draco::AttributeValueIndex(i), &val);
        }
    }

    // Handle primitive sets (indices)
    {
            // Create faces for the mesh
            std::vector<uint32_t> indices(numIndices);
            for (unsigned int i = 0; i < numIndices; ++i) {
                indices[i] = primitiveSet->index(i);
            }

            // Convert triangle list to faces
            const size_t faceCount = numIndices / 3;
            dracoMesh->SetNumFaces(faceCount);

            for (size_t i = 0; i < faceCount; ++i) {
                draco::Mesh::Face face;
                face[0] = indices[i * 3];
                face[1] = indices[i * 3 + 1];
                face[2] = indices[i * 3 + 2];
                dracoMesh->SetFace(draco::FaceIndex(i), face);
            }
    }

    // Encode the mesh
    draco::Encoder encoder;

    // Set encoding options
    encoder.SetSpeedOptions(5, 5); // Default speed options
    encoder.SetAttributeQuantization(draco::GeometryAttribute::POSITION, params.position_quantization_bits);

    if (normalArray) {
        encoder.SetAttributeQuantization(draco::GeometryAttribute::NORMAL, params.normal_quantization_bits);
    }
    if (texCoordArray) {
        encoder.SetAttributeQuantization(draco::GeometryAttribute::TEX_COORD, params.tex_coord_quantization_bits);
    }

    // Encode the mesh
    draco::EncoderBuffer buffer;
    draco::Status status = encoder.EncodeMeshToBuffer(*dracoMesh, &buffer);

    if (!status.ok()) {
        return false;
    }

    // Copy compressed data
    compressed_size = buffer.size();
    compressed_data.resize(compressed_size);
    std::memcpy(compressed_data.data(), buffer.data(), compressed_size);

    return true;
}

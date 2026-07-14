#ifndef MESH_PROCESSOR_H
#define MESH_PROCESSOR_H

#include <cstddef>
#include <cstdint>
#include <vector>
#include <string>
#include <osg/Geometry>

// Forward declarations for Draco
namespace draco {
    class Mesh;
}

// Structure to encapsulate vertex data for mesh processing
struct VertexData {
    float x, y, z;          // Position
    float nx, ny, nz;       // Normal
    float u, v;             // Texture coordinates

    VertexData() : x(0), y(0), z(0), nx(0), ny(0), nz(0), u(0), v(0) {}
};

// Structure to hold mesh simplification parameters
struct SimplificationParams {
    float target_error = 0.01f;           // Target error for simplification (0.01 = 1%)
    float target_ratio = 0.5f;            // Target ratio of triangles to keep (0.5 = 50%)
    bool enable_simplification = false;   // Whether to enable mesh simplification
    bool preserve_texture_coords = true;  // Whether to preserve texture coordinates
    bool preserve_normals = true;         // Whether to preserve normals
};

// Structure to hold Draco compression parameters
struct DracoCompressionParams {
    // 14 bits is intentional: 11-bit position quantization produced visible
    // cracks and broken surfaces on large meshes after Draco decoding.
    int position_quantization_bits = 14;  // Quantization bits for position (10-16)
    int normal_quantization_bits = 10;    // Quantization bits for normals (8-16)
    int tex_coord_quantization_bits = 12; // Quantization bits for texture coordinates (8-16)
    int generic_quantization_bits = 8;    // Quantization bits for other attributes (8-16)
    bool enable_compression = false;      // Whether to enable Draco compression
};

enum class DracoDecision {
    Adopted,
    Unsupported,
    Invalid,
    EncodeFailed,
    NoSizeBenefit,
};

namespace mesh_processor_detail {

// Classify an encoded candidate using checked local raw-payload arithmetic.
// raw_payload_bytes is reset to zero on arithmetic overflow. A successful Draco
// status with zero output bytes is an encoding failure, never a size win.
DracoDecision ClassifyDracoCandidateSize(
    std::size_t encoded_bytes,
    std::size_t index_count,
    std::size_t index_component_bytes,
    std::size_t point_count,
    std::size_t attribute_bytes_per_point,
    std::size_t& raw_payload_bytes);

// Draco PointIndex/FaceIndex use uint32_t and reserve UINT32_MAX as their
// invalid sentinel. Counts may equal UINT32_MAX, but appending another local
// point when the current count is already UINT32_MAX would require that
// sentinel as a real index.
bool CanRepresentDracoCounts(std::size_t point_count, std::size_t face_count);
bool CanAppendDracoPoint(std::size_t current_point_count);

// Small textures usually spend more bytes on extra mip levels and KTX2
// metadata than they save at runtime. The inclusive 256-pixel threshold is a
// deterministic policy shared by candidate construction and regression tests.
bool ShouldGenerateTextureMipmaps(int width, int height);

} // namespace mesh_processor_detail

// A result belongs to exactly one glTF primitive.  The source-to-local mapping,
// remapped triangle stream, encoded bytes, and Draco attribute ids are kept
// together so a writer cannot accidentally reuse primitive A's state for
// primitive B.
struct DracoPrimitiveResult {
    DracoDecision decision = DracoDecision::Invalid;
    std::vector<unsigned char> data;
    std::vector<std::uint32_t> source_vertex_indices;
    std::vector<std::uint32_t> local_triangle_indices;
    std::size_t point_count = 0;
    std::size_t raw_payload_bytes = 0;
    int position_attribute_id = -1;
    int normal_attribute_id = -1;
    int texcoord_attribute_id = -1;
    osg::Vec3f position_min;
    osg::Vec3f position_max;
};

DracoPrimitiveResult CompressPrimitiveCandidate(
    const osg::Geometry& geometry,
    const std::vector<std::uint32_t>& global_triangle_indices,
    const DracoCompressionParams& params);


// Result of converting one supported OSG surface primitive to an explicit
// GL_TRIANGLES index stream. The source PrimitiveSet is read-only and is never
// rewritten; callers decide transactionally whether to replace it.
enum class PrimitiveConversionStatus {
    Unchanged,
    Converted,
    Unsupported,
    Invalid,
};

struct NormalizedPrimitive {
    std::vector<std::uint32_t> indices;
    bool topology_changed = false;
    std::size_t removed_degenerate_triangles = 0;
};

PrimitiveConversionStatus ExtractTriangleIndices(
    const osg::PrimitiveSet* primitive_set,
    std::size_t vertex_count,
    NormalizedPrimitive& output);

enum class SimplificationDecision {
    Disabled,
    Adopted,
    Unchanged,
    Invalid,
    Failed,
};

struct PrimitiveSimplificationResult {
    SimplificationDecision decision = SimplificationDecision::Disabled;
    std::vector<std::uint32_t> indices;
};

// Build a simplification candidate for exactly one normalized primitive. The
// Geometry and all of its arrays/PrimitiveSets are immutable source data: this
// function works only on copies and leaves adoption to the caller. Invalid or
// failed candidates therefore remain local to this call and cannot suppress a
// successful candidate produced for another primitive in the same Geometry.
PrimitiveSimplificationResult SimplifyPrimitiveCandidate(
    const osg::Geometry& geometry,
    const NormalizedPrimitive& primitive,
    const SimplificationParams& params);


// Encoded bytes and their MIME type travel together so a caller cannot label
// JPEG/PNG fallback bytes as KTX2. has_mipmaps describes the encoded payload.
struct EncodedTexture {
    std::vector<unsigned char> data;
    std::string mime_type;
    bool has_mipmaps = false;
};

// Both the portable candidate and the selected candidate are retained for the
// OSGB writer. File extensions and KHR_texture_basisu are writer concerns and
// must be derived from selected.mime_type, never from the request flag.
struct TextureCandidateSet {
    EncodedTexture standard;
    // Retain a successfully encoded and signature-validated KTX2 candidate even
    // when its disk bytes are larger and standard is selected. This keeps the
    // mip metadata auditable and lets later tile-level selection reuse bytes
    // without depending on a particular Basis compression ratio.
    EncodedTexture ktx2;
    EncodedTexture selected;
    bool ktx2_attempted = false;
    bool ktx2_selected = false;
    std::uint64_t estimated_standard_gpu_bytes = 0;
    std::uint64_t estimated_selected_gpu_bytes = 0;
};

EncodedTexture SelectTextureCandidate(
    const EncodedTexture& standard,
    const EncodedTexture& ktx2);

bool BuildTextureCandidates(
    osg::Texture* texture,
    bool enable_ktx2,
    TextureCandidateSet& output);

// Function to compress image data to KTX2 using Basis Universal
bool IsValidKtx2Data(const std::vector<unsigned char>& data);

bool compress_to_ktx2(const std::vector<unsigned char>& rgba_data, int width, int height,
                      bool generate_mipmaps,
                      std::vector<unsigned char>& ktx2_data);

// Legacy callers that do not choose a mip policy keep their previous no-policy
// behavior; new candidate construction always passes the decision explicitly.
inline bool compress_to_ktx2(const std::vector<unsigned char>& rgba_data,
                             int width, int height,
                             std::vector<unsigned char>& ktx2_data) {
    return compress_to_ktx2(rgba_data, width, height, true, ktx2_data);
}

// Simplify a validated triangle-list index buffer using meshoptimizer.
// The vertex and source-index arrays are intentionally not remapped or compacted:
// OSG geometries may share them across multiple primitive sets. Only the output
// index vector and count are changed on success.
bool optimize_and_simplify_mesh(
    std::vector<VertexData>& vertices,
    size_t& vertex_count,
    std::vector<unsigned int>& indices,
    size_t original_index_count,
    std::vector<unsigned int>& simplified_indices,
    size_t& simplified_index_count,
    const SimplificationParams& params);

// Simplify every supported surface primitive transactionally. Unsupported or
// invalid input returns false without partially mutating the geometry.
bool simplify_mesh_geometry(osg::Geometry* geometry, const SimplificationParams& params);

// Function to compress mesh geometry using Draco
// Optional out parameters allow callers to retrieve Draco attribute ids for glTF extension mapping
bool compress_mesh_geometry(osg::Geometry* geometry, const DracoCompressionParams& params,
                           std::vector<unsigned char>& compressed_data, size_t& compressed_size,
                           int* out_position_att_id = nullptr, int* out_normal_att_id = nullptr,
                           int* out_texcoord_att_id = nullptr, int* out_batchid_att_id = nullptr,
                           const std::vector<float>* batchIds = nullptr);

// Compatibility wrapper: build both candidates, then return only the selected
// bytes. mime_type always describes image_data; writers decide extension and
// KHR_texture_basisu from that MIME value.
bool process_texture(osg::Texture* tex, std::vector<unsigned char>& image_data, std::string& mime_type, bool enable_texture_compress = false);

#endif // MESH_PROCESSOR_H

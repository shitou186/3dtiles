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


// Function to compress image data to KTX2 using Basis Universal
bool IsValidKtx2Data(const std::vector<unsigned char>& data);

bool compress_to_ktx2(const std::vector<unsigned char>& rgba_data, int width, int height,
                      std::vector<unsigned char>& ktx2_data);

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

// Encode the first texture image. When compression is requested, KTX2 is tried
// first; a failure falls back to PNG for alpha images or JPEG for RGB images.
// mime_type always describes the actual bytes returned in image_data.
bool process_texture(osg::Texture* tex, std::vector<unsigned char>& image_data, std::string& mime_type, bool enable_texture_compress = false);

#endif // MESH_PROCESSOR_H

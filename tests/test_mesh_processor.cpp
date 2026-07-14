#include "mesh_processor.h"

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

#include <osg/Geometry>
#include <osg/Image>
#include <osg/PrimitiveSet>
#include <osg/Texture2D>

#include <algorithm>
#include <array>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <iostream>
#include <iterator>
#include <limits>
#include <string>
#include <thread>
#include <vector>

namespace {

template <typename DrawElementsType>
osg::ref_ptr<DrawElementsType> make_elements(
    GLenum mode, std::initializer_list<std::uint32_t> indices) {
    osg::ref_ptr<DrawElementsType> elements = new DrawElementsType(mode);
    for (std::uint32_t index : indices) {
        elements->push_back(static_cast<typename DrawElementsType::value_type>(index));
    }
    return elements;
}

void triangles_remain_unchanged_for_all_draw_elements_widths() {
    const std::vector<std::uint32_t> expected = {0, 1, 2};

    osg::ref_ptr<osg::DrawElementsUByte> bytes =
        make_elements<osg::DrawElementsUByte>(GL_TRIANGLES, {0, 1, 2});
    osg::ref_ptr<osg::DrawElementsUShort> shorts =
        make_elements<osg::DrawElementsUShort>(GL_TRIANGLES, {0, 1, 2});
    osg::ref_ptr<osg::DrawElementsUInt> ints =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLES, {0, 1, 2});

    for (const osg::PrimitiveSet* primitive :
         {static_cast<const osg::PrimitiveSet*>(bytes.get()),
          static_cast<const osg::PrimitiveSet*>(shorts.get()),
          static_cast<const osg::PrimitiveSet*>(ints.get())}) {
        NormalizedPrimitive result;
        assert(ExtractTriangleIndices(primitive, 3, result) ==
               PrimitiveConversionStatus::Unchanged);
        assert(result.indices == expected);
        assert(!result.topology_changed);
        assert(result.removed_degenerate_triangles == 0);
    }
}

void triangle_strip_preserves_front_face_winding() {
    osg::ref_ptr<osg::DrawElementsUInt> strip =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLE_STRIP, {0, 1, 2, 3});
    const std::vector<unsigned int> original(strip->begin(), strip->end());

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(strip, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 2, 1, 3}));
    assert(result.topology_changed);
    assert(std::vector<unsigned int>(strip->begin(), strip->end()) == original);
}

void triangle_fan_uses_the_first_vertex_as_center() {
    osg::ref_ptr<osg::DrawElementsUInt> fan =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLE_FAN, {0, 1, 2, 3});

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(fan, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3}));
    assert(result.topology_changed);
}

void quads_are_split_on_a_stable_diagonal() {
    osg::ref_ptr<osg::DrawElementsUShort> quads =
        make_elements<osg::DrawElementsUShort>(GL_QUADS, {0, 1, 2, 3});

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(quads, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3}));
}

void quad_strip_preserves_quad_winding() {
    osg::ref_ptr<osg::DrawElementsUByte> strip =
        make_elements<osg::DrawElementsUByte>(GL_QUAD_STRIP, {0, 1, 2, 3});

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(strip, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 1, 3, 2}));
}

void draw_arrays_uses_first_as_the_global_index_base() {
    osg::ref_ptr<osg::DrawArrays> strip =
        new osg::DrawArrays(GL_TRIANGLE_STRIP, 5, 4);

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(strip, 9, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{5, 6, 7, 7, 6, 8}));
}

void degenerate_strip_triangles_are_counted_and_filtered() {
    osg::ref_ptr<osg::DrawElementsUInt> strip =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLE_STRIP, {0, 1, 2, 2, 2, 3});

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(strip, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2}));
    assert(result.removed_degenerate_triangles == 3);
}

void invalid_indices_clear_the_output() {
    osg::ref_ptr<osg::DrawElementsUInt> triangles =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLES, {0, 1, 4});
    NormalizedPrimitive result;
    result.indices = {99};
    result.topology_changed = true;
    result.removed_degenerate_triangles = 7;

    assert(ExtractTriangleIndices(triangles, 4, result) ==
           PrimitiveConversionStatus::Invalid);
    assert(result.indices.empty());
    assert(!result.topology_changed);
    assert(result.removed_degenerate_triangles == 0);
}

void incomplete_groups_and_empty_triangle_results_are_invalid() {
    osg::ref_ptr<osg::DrawElementsUInt> incomplete_quads =
        make_elements<osg::DrawElementsUInt>(GL_QUADS, {0, 1, 2});
    osg::ref_ptr<osg::DrawElementsUInt> incomplete_quad_strip =
        make_elements<osg::DrawElementsUInt>(GL_QUAD_STRIP, {0, 1, 2, 3, 4});
    osg::ref_ptr<osg::DrawElementsUInt> all_degenerate =
        make_elements<osg::DrawElementsUInt>(GL_TRIANGLES, {1, 1, 2});

    for (const osg::PrimitiveSet* primitive :
         {static_cast<const osg::PrimitiveSet*>(incomplete_quads.get()),
          static_cast<const osg::PrimitiveSet*>(incomplete_quad_strip.get()),
          static_cast<const osg::PrimitiveSet*>(all_degenerate.get())}) {
        NormalizedPrimitive result;
        assert(ExtractTriangleIndices(primitive, 5, result) ==
               PrimitiveConversionStatus::Invalid);
        assert(result.indices.empty());
    }
}

void unsupported_modes_do_not_mutate_the_source() {
    osg::ref_ptr<osg::DrawElementsUInt> lines =
        make_elements<osg::DrawElementsUInt>(GL_LINES, {0, 1, 2, 3});
    const std::vector<unsigned int> original(lines->begin(), lines->end());
    NormalizedPrimitive result;

    assert(ExtractTriangleIndices(lines, 4, result) ==
           PrimitiveConversionStatus::Unsupported);
    assert(result.indices.empty());
    assert(std::vector<unsigned int>(lines->begin(), lines->end()) == original);
}

std::vector<VertexData> make_vertices() {
    std::vector<VertexData> vertices(4);
    vertices[0].x = 0.0f; vertices[0].y = 0.0f;
    vertices[1].x = 1.0f; vertices[1].y = 0.0f;
    vertices[2].x = 1.0f; vertices[2].y = 1.0f;
    vertices[3].x = 0.0f; vertices[3].y = 1.0f;
    return vertices;
}

void rejects_non_triangle_index_count_without_mutating_input() {
    std::vector<VertexData> vertices = make_vertices();
    const std::vector<VertexData> original_vertices = vertices;
    std::vector<unsigned int> indices = {0, 1, 2, 3};
    const std::vector<unsigned int> original_indices = indices;
    std::vector<unsigned int> output;
    size_t vertex_count = vertices.size();
    size_t output_count = 0;
    SimplificationParams params;
    params.enable_simplification = true;

    const bool ok = optimize_and_simplify_mesh(
        vertices, vertex_count, indices, indices.size(), output, output_count, params);

    assert(!ok);
    assert(vertex_count == original_vertices.size());
    assert(indices == original_indices);
}

void invalid_texture_is_reported_instead_of_replaced_with_white_jpeg() {
    std::vector<unsigned char> image_data = {1, 2, 3};
    std::string mime_type = "unchanged";

    const bool ok = process_texture(nullptr, image_data, mime_type, false);

    assert(!ok);
    assert(image_data.empty());
    assert(mime_type.empty());

    TextureCandidateSet candidates;
    candidates.ktx2.data = {1, 2, 3};
    candidates.ktx2.mime_type = "image/ktx2";
    candidates.ktx2_attempted = true;
    assert(!BuildTextureCandidates(nullptr, true, candidates));
    assert(candidates.ktx2.data.empty());
    assert(candidates.ktx2.mime_type.empty());
    assert(!candidates.ktx2_attempted);
}


std::vector<unsigned char> make_valid_ktx2_bytes(std::size_t size) {
    const std::array<unsigned char, 12> signature = {
        0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb,
        0x0d, 0x0a, 0x1a, 0x0a};
    assert(size >= signature.size());
    std::vector<unsigned char> data(size, 0);
    std::copy(signature.begin(), signature.end(), data.begin());
    return data;
}

void texture_selection_never_selects_a_larger_or_invalid_ktx2() {
    EncodedTexture standard{std::vector<unsigned char>(16, 1), "image/jpeg", false};
    EncodedTexture larger_ktx2{make_valid_ktx2_bytes(17), "image/ktx2", true};
    EncodedTexture equal_ktx2{make_valid_ktx2_bytes(16), "image/ktx2", true};
    EncodedTexture empty_ktx2{{}, "image/ktx2", true};
    EncodedTexture invalid_ktx2{std::vector<unsigned char>(15, 0), "image/ktx2", true};
    const EncodedTexture larger_result = SelectTextureCandidate(standard, larger_ktx2);
    const EncodedTexture equal_result = SelectTextureCandidate(standard, equal_ktx2);
    const EncodedTexture empty_result = SelectTextureCandidate(standard, empty_ktx2);
    const EncodedTexture invalid_result = SelectTextureCandidate(standard, invalid_ktx2);
    assert(larger_result.mime_type == "image/jpeg" && larger_result.data == standard.data);
    assert(equal_result.mime_type == "image/ktx2" && equal_result.data == equal_ktx2.data);
    assert(empty_result.mime_type == "image/jpeg" && empty_result.data == standard.data);
    assert(invalid_result.mime_type == "image/jpeg" && invalid_result.data == standard.data);
}

void texture_mipmap_policy_changes_at_256_pixels() {
    assert(!mesh_processor_detail::ShouldGenerateTextureMipmaps(255, 1));
    assert(!mesh_processor_detail::ShouldGenerateTextureMipmaps(1, 255));
    assert(mesh_processor_detail::ShouldGenerateTextureMipmaps(256, 1));
    assert(mesh_processor_detail::ShouldGenerateTextureMipmaps(1, 256));
}

std::uint32_t ktx2_level_count(const std::vector<unsigned char>& data) {
    assert(IsValidKtx2Data(data));
    assert(data.size() >= 44);
    return static_cast<std::uint32_t>(data[40]) |
           (static_cast<std::uint32_t>(data[41]) << 8) |
           (static_cast<std::uint32_t>(data[42]) << 16) |
           (static_cast<std::uint32_t>(data[43]) << 24);
}

void real_texture_candidates_apply_the_256_pixel_mipmap_boundary() {
    for (int width : {255, 256}) {
        constexpr int height = 4;
        osg::ref_ptr<osg::Image> image = new osg::Image();
        image->allocateImage(width, height, 1, GL_RGBA, GL_UNSIGNED_BYTE, 1);
        std::uint32_t state = 0x9e3779b9u;
        for (std::size_t offset = 0; offset < image->getTotalSizeInBytes(); ++offset) {
            state ^= state << 13;
            state ^= state >> 17;
            state ^= state << 5;
            image->data()[offset] = static_cast<unsigned char>(state);
        }
        osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
        TextureCandidateSet candidates;
        assert(BuildTextureCandidates(texture, true, candidates));
        assert(candidates.ktx2_attempted);
        assert(IsValidKtx2Data(candidates.ktx2.data));
        assert(candidates.ktx2.has_mipmaps == (width == 256));
        const std::uint32_t level_count = ktx2_level_count(candidates.ktx2.data);
        assert(width == 255 ? level_count == 1 : level_count > 1);

        const EncodedTexture expected =
            SelectTextureCandidate(candidates.standard, candidates.ktx2);
        assert(candidates.selected.data == expected.data);
        assert(candidates.selected.mime_type == expected.mime_type);
        assert(candidates.ktx2_selected ==
               (candidates.selected.mime_type == "image/ktx2"));
        const std::uint64_t base = static_cast<std::uint64_t>(width) * height * 4;
        assert(candidates.estimated_standard_gpu_bytes == base);
        assert(candidates.estimated_selected_gpu_bytes ==
               base + (candidates.selected.has_mipmaps ? base / 3 : 0));
    }
}

void padded_rgba_texture_falls_back_to_png_without_losing_alpha() {
    osg::ref_ptr<osg::Image> image = new osg::Image();
    image->allocateImage(1, 2, 1, GL_RGBA, GL_UNSIGNED_BYTE, 8);
    assert(image->getRowStepInBytes() > 4);
    unsigned char* first = image->data(0, 0);
    unsigned char* second = image->data(0, 1);
    first[0] = 255; first[1] = 0; first[2] = 0; first[3] = 64;
    second[0] = 0; second[1] = 255; second[2] = 0; second[3] = 128;

    osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
    TextureCandidateSet candidates;
    const bool ok = BuildTextureCandidates(texture, false, candidates);

    const unsigned char png_signature[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    assert(ok);
    assert(candidates.standard.mime_type == "image/png");
    assert(candidates.selected.mime_type == "image/png");
    assert(!candidates.ktx2_attempted);
    assert(!candidates.ktx2_selected);
    assert(candidates.standard.data.size() >= std::size(png_signature));
    assert(std::equal(std::begin(png_signature), std::end(png_signature),
                      candidates.standard.data.begin()));
    assert(candidates.standard.data.size() <=
           static_cast<std::size_t>(std::numeric_limits<int>::max()));
    int decoded_width = 0;
    int decoded_height = 0;
    int decoded_channels = 0;
    stbi_uc* decoded = stbi_load_from_memory(
        candidates.standard.data.data(),
        static_cast<int>(candidates.standard.data.size()),
        &decoded_width, &decoded_height, &decoded_channels, 4);
    assert(decoded != nullptr);
    assert(decoded_width == 1 && decoded_height == 2);
    assert(decoded[0] == 255 && decoded[1] == 0 && decoded[2] == 0 && decoded[3] == 64);
    assert(decoded[4] == 0 && decoded[5] == 255 && decoded[6] == 0 && decoded[7] == 128);
    stbi_image_free(decoded);
}

void padded_bgra_texture_is_reordered_and_preserves_alpha() {
    osg::ref_ptr<osg::Image> image = new osg::Image();
    image->allocateImage(1, 2, 1, GL_BGRA, GL_UNSIGNED_BYTE, 8);
    assert(image->getRowStepInBytes() > 4);
    unsigned char* first = image->data(0, 0);
    unsigned char* second = image->data(0, 1);
    first[0] = 3; first[1] = 2; first[2] = 1; first[3] = 17;
    second[0] = 30; second[1] = 20; second[2] = 10; second[3] = 129;

    osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
    TextureCandidateSet candidates;
    assert(BuildTextureCandidates(texture, false, candidates));
    assert(candidates.standard.mime_type == "image/png");
    int decoded_width = 0;
    int decoded_height = 0;
    int decoded_channels = 0;
    stbi_uc* decoded = stbi_load_from_memory(
        candidates.standard.data.data(),
        static_cast<int>(candidates.standard.data.size()),
        &decoded_width, &decoded_height, &decoded_channels, 4);
    assert(decoded != nullptr);
    assert(decoded_width == 1 && decoded_height == 2);
    assert(decoded[0] == 1 && decoded[1] == 2 && decoded[2] == 3 && decoded[3] == 17);
    assert(decoded[4] == 10 && decoded[5] == 20 && decoded[6] == 30 && decoded[7] == 129);
    stbi_image_free(decoded);
}

void padded_rgb_texture_falls_back_to_jpeg() {
    osg::ref_ptr<osg::Image> image = new osg::Image();
    image->allocateImage(1, 2, 1, GL_RGB, GL_UNSIGNED_BYTE, 4);
    assert(image->getRowStepInBytes() > 3);
    unsigned char* first = image->data(0, 0);
    unsigned char* second = image->data(0, 1);
    first[0] = 255; first[1] = 0; first[2] = 0;
    second[0] = 0; second[1] = 255; second[2] = 0;

    osg::ref_ptr<osg::Texture2D> texture = new osg::Texture2D(image);
    TextureCandidateSet candidates;
    const bool ok = BuildTextureCandidates(texture, false, candidates);

    assert(ok);
    assert(candidates.standard.mime_type == "image/jpeg");
    assert(candidates.selected.mime_type == "image/jpeg");
    assert(!candidates.ktx2_attempted);
    assert(candidates.standard.data.size() >= 2);
    assert(candidates.standard.data[0] == 0xff && candidates.standard.data[1] == 0xd8);

    std::vector<unsigned char> wrapper_data;
    std::string wrapper_mime;
    assert(process_texture(texture, wrapper_data, wrapper_mime, false));
    assert(wrapper_mime == candidates.selected.mime_type);
    assert(wrapper_data == candidates.selected.data);
}

void valid_rgba_data_produces_a_ktx2_file() {
    std::vector<unsigned char> rgba(4 * 4 * 4, 255);
    for (size_t pixel = 0; pixel < 16; ++pixel) {
        rgba[pixel * 4 + 0] = static_cast<unsigned char>(pixel * 11);
        rgba[pixel * 4 + 1] = static_cast<unsigned char>(255 - pixel * 7);
    }
    std::vector<unsigned char> encoded;
    const bool ok = compress_to_ktx2(rgba, 4, 4, false, encoded);

    const unsigned char ktx2_signature[] = {
        0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb, 0x0d, 0x0a, 0x1a, 0x0a};
    assert(ok);
    assert(encoded.size() >= std::size(ktx2_signature));
    assert(std::equal(std::begin(ktx2_signature), std::end(ktx2_signature), encoded.begin()));
}

void concurrent_ktx2_requests_are_serialized_safely() {
    std::vector<std::thread> workers;
    std::array<bool, 4> results{};
    for (size_t worker = 0; worker < results.size(); ++worker) {
        workers.emplace_back([worker, &results]() {
            std::vector<unsigned char> rgba(4 * 4 * 4, 255);
            rgba[0] = static_cast<unsigned char>(worker * 40);
            std::vector<unsigned char> encoded;
            results[worker] = compress_to_ktx2(rgba, 4, 4, false, encoded) &&
                              encoded.size() >= 4 && encoded[0] == 0xab;
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    assert(std::all_of(results.begin(), results.end(), [](bool result) { return result; }));
}

osg::ref_ptr<osg::Geometry> make_grid_geometry() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            vertices->push_back(
                osg::Vec3(static_cast<float>(x), static_cast<float>(y), 0.0f));
        }
    }
    geometry->setVertexArray(vertices);

    const std::uint32_t grid_indices[] = {
        0, 1, 4, 0, 4, 3,
        1, 2, 5, 1, 5, 4,
        3, 4, 7, 3, 7, 6,
        4, 5, 8, 4, 8, 7,
    };
    osg::ref_ptr<osg::DrawElementsUInt> triangles =
        new osg::DrawElementsUInt(GL_TRIANGLES);
    triangles->insert(triangles->end(), std::begin(grid_indices),
                      std::end(grid_indices));
    geometry->addPrimitiveSet(triangles);
    return geometry;
}

void primitive_simplification_does_not_modify_source_geometry() {
    osg::ref_ptr<osg::Geometry> geometry = make_grid_geometry();
    osg::PrimitiveSet* original = geometry->getPrimitiveSet(0);
    const std::size_t original_count = original->getNumIndices();

    NormalizedPrimitive normalized;
    assert(ExtractTriangleIndices(
               original, geometry->getVertexArray()->getNumElements(), normalized) !=
           PrimitiveConversionStatus::Invalid);

    SimplificationParams params;
    params.enable_simplification = true;
    params.target_ratio = 0.25f;
    params.target_error = 1.0f;
    PrimitiveSimplificationResult result =
        SimplifyPrimitiveCandidate(*geometry, normalized, params);

    assert(result.decision == SimplificationDecision::Adopted);
    assert(result.indices.size() < original_count);
    assert(geometry->getPrimitiveSet(0) == original);
    assert(original->getNumIndices() == original_count);
}

void primitive_simplification_failures_are_local_to_each_candidate() {
    osg::ref_ptr<osg::Geometry> geometry = make_grid_geometry();
    osg::PrimitiveSet* valid_source = geometry->getPrimitiveSet(0);
    const std::size_t valid_source_count = valid_source->getNumIndices();

    osg::ref_ptr<osg::DrawElementsUInt> invalid_source =
        new osg::DrawElementsUInt(GL_TRIANGLES);
    invalid_source->push_back(0);
    invalid_source->push_back(1);
    invalid_source->push_back(99);
    geometry->addPrimitiveSet(invalid_source);
    const std::size_t invalid_source_count = invalid_source->getNumIndices();

    NormalizedPrimitive valid;
    assert(ExtractTriangleIndices(
               valid_source, geometry->getVertexArray()->getNumElements(), valid) !=
           PrimitiveConversionStatus::Invalid);
    NormalizedPrimitive invalid;
    invalid.indices = {0, 1, 99};

    SimplificationParams params;
    params.enable_simplification = true;
    params.target_ratio = 0.25f;
    params.target_error = 1.0f;
    const PrimitiveSimplificationResult valid_result =
        SimplifyPrimitiveCandidate(*geometry, valid, params);
    const PrimitiveSimplificationResult invalid_result =
        SimplifyPrimitiveCandidate(*geometry, invalid, params);

    assert(valid_result.decision == SimplificationDecision::Adopted);
    assert(invalid_result.decision == SimplificationDecision::Invalid);
    assert(geometry->getPrimitiveSet(0) == valid_source);
    assert(geometry->getPrimitiveSet(1) == invalid_source.get());
    assert(valid_source->getNumIndices() == valid_source_count);
    assert(invalid_source->getNumIndices() == invalid_source_count);
}

void primitive_simplification_only_validates_referenced_vertex_domains() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    for (int domain = 0; domain < 2; ++domain) {
        for (int y = 0; y < 3; ++y) {
            for (int x = 0; x < 3; ++x) {
                vertices->push_back(osg::Vec3(
                    static_cast<float>(domain * 10 + x),
                    static_cast<float>(y), 0.0f));
            }
        }
    }
    const float nan = std::numeric_limits<float>::quiet_NaN();
    vertices->at(9).x() = nan;
    geometry->setVertexArray(vertices);

    osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array();
    normals->resize(vertices->size());
    std::fill(normals->begin(), normals->end(), osg::Vec3(0.0f, 0.0f, 1.0f));
    normals->at(10).x() = nan;
    geometry->setNormalArray(normals);

    const std::uint32_t local_grid_indices[] = {
        0, 1, 4, 0, 4, 3,
        1, 2, 5, 1, 5, 4,
        3, 4, 7, 3, 7, 6,
        4, 5, 8, 4, 8, 7,
    };
    for (std::uint32_t base : {0u, 9u}) {
        osg::ref_ptr<osg::DrawElementsUInt> triangles =
            new osg::DrawElementsUInt(GL_TRIANGLES);
        for (std::uint32_t index : local_grid_indices) {
            triangles->push_back(base + index);
        }
        geometry->addPrimitiveSet(triangles);
    }

    osg::PrimitiveSet* source_a = geometry->getPrimitiveSet(0);
    osg::PrimitiveSet* source_b = geometry->getPrimitiveSet(1);
    const std::size_t source_a_count = source_a->getNumIndices();
    const std::size_t source_b_count = source_b->getNumIndices();
    NormalizedPrimitive primitive_a;
    NormalizedPrimitive primitive_b;
    assert(ExtractTriangleIndices(source_a, vertices->size(), primitive_a) !=
           PrimitiveConversionStatus::Invalid);
    assert(ExtractTriangleIndices(source_b, vertices->size(), primitive_b) !=
           PrimitiveConversionStatus::Invalid);

    SimplificationParams params;
    params.enable_simplification = true;
    params.target_ratio = 0.25f;
    params.target_error = 1.0f;

    const PrimitiveSimplificationResult a_then_b_a =
        SimplifyPrimitiveCandidate(*geometry, primitive_a, params);
    const PrimitiveSimplificationResult a_then_b_b =
        SimplifyPrimitiveCandidate(*geometry, primitive_b, params);
    const PrimitiveSimplificationResult b_then_a_b =
        SimplifyPrimitiveCandidate(*geometry, primitive_b, params);
    const PrimitiveSimplificationResult b_then_a_a =
        SimplifyPrimitiveCandidate(*geometry, primitive_a, params);

    assert(a_then_b_a.decision == SimplificationDecision::Adopted);
    assert(b_then_a_a.decision == SimplificationDecision::Adopted);
    assert(a_then_b_a.indices == b_then_a_a.indices);
    assert(a_then_b_b.decision == SimplificationDecision::Invalid);
    assert(b_then_a_b.decision == SimplificationDecision::Invalid);

    assert(geometry->getVertexArray() == vertices.get());
    assert(geometry->getNormalArray() == normals.get());
    assert(geometry->getPrimitiveSet(0) == source_a);
    assert(geometry->getPrimitiveSet(1) == source_b);
    assert(source_a->getNumIndices() == source_a_count);
    assert(source_b->getNumIndices() == source_b_count);
    assert(std::isnan(vertices->at(9).x()));
    assert(std::isnan(normals->at(10).x()));

    // A short attribute tail is valid for A when it covers every index A uses;
    // B still fails because its own global indices cannot read those arrays.
    vertices->at(9).x() = 10.0f;
    osg::ref_ptr<osg::Vec3Array> short_normals = new osg::Vec3Array();
    short_normals->resize(9);
    std::fill(short_normals->begin(), short_normals->end(),
              osg::Vec3(0.0f, 0.0f, 1.0f));
    osg::ref_ptr<osg::Vec2Array> short_texcoords = new osg::Vec2Array();
    short_texcoords->resize(9);
    std::fill(short_texcoords->begin(), short_texcoords->end(),
              osg::Vec2(0.0f, 0.0f));
    geometry->setNormalArray(short_normals);
    geometry->setTexCoordArray(0, short_texcoords);

    const PrimitiveSimplificationResult short_attributes_a =
        SimplifyPrimitiveCandidate(*geometry, primitive_a, params);
    const PrimitiveSimplificationResult short_attributes_b =
        SimplifyPrimitiveCandidate(*geometry, primitive_b, params);
    assert(short_attributes_a.decision == SimplificationDecision::Adopted);
    assert(short_attributes_b.decision == SimplificationDecision::Invalid);
    assert(geometry->getNormalArray() == short_normals.get());
    assert(geometry->getTexCoordArray(0) == short_texcoords.get());
    assert(short_normals->size() == 9);
    assert(short_texcoords->size() == 9);
    assert(geometry->getPrimitiveSet(0) == source_a);
    assert(geometry->getPrimitiveSet(1) == source_b);
    assert(source_a->getNumIndices() == source_a_count);
    assert(source_b->getNumIndices() == source_b_count);
}

void primitive_simplification_reports_disabled_and_unchanged_candidates() {
    osg::ref_ptr<osg::Geometry> geometry = make_grid_geometry();
    NormalizedPrimitive normalized;
    assert(ExtractTriangleIndices(
               geometry->getPrimitiveSet(0),
               geometry->getVertexArray()->getNumElements(), normalized) !=
           PrimitiveConversionStatus::Invalid);

    SimplificationParams disabled;
    const PrimitiveSimplificationResult disabled_result =
        SimplifyPrimitiveCandidate(*geometry, normalized, disabled);
    assert(disabled_result.decision == SimplificationDecision::Disabled);

    SimplificationParams unchanged;
    unchanged.enable_simplification = true;
    unchanged.target_ratio = 1.0f;
    unchanged.target_error = 1.0f;
    const PrimitiveSimplificationResult unchanged_result =
        SimplifyPrimitiveCandidate(*geometry, normalized, unchanged);
    assert(unchanged_result.decision == SimplificationDecision::Unchanged);
    assert(unchanged_result.indices == normalized.indices);
}

void primitive_simplification_rejects_mismatched_and_non_finite_attributes() {
    osg::ref_ptr<osg::Geometry> geometry = make_grid_geometry();
    NormalizedPrimitive normalized;
    assert(ExtractTriangleIndices(
               geometry->getPrimitiveSet(0),
               geometry->getVertexArray()->getNumElements(), normalized) !=
           PrimitiveConversionStatus::Invalid);

    osg::ref_ptr<osg::Vec3Array> short_normals = new osg::Vec3Array();
    short_normals->push_back({0.0f, 0.0f, 1.0f});
    geometry->setNormalArray(short_normals);

    SimplificationParams params;
    params.enable_simplification = true;
    params.target_ratio = 0.25f;
    params.target_error = 1.0f;
    const PrimitiveSimplificationResult mismatched =
        SimplifyPrimitiveCandidate(*geometry, normalized, params);
    assert(mismatched.decision == SimplificationDecision::Invalid);

    osg::ref_ptr<osg::Vec2Array> wrong_normal_type = new osg::Vec2Array();
    wrong_normal_type->resize(
        geometry->getVertexArray()->getNumElements(), osg::Vec2(0.0f, 1.0f));
    geometry->setNormalArray(wrong_normal_type);
    const PrimitiveSimplificationResult unreadable =
        SimplifyPrimitiveCandidate(*geometry, normalized, params);
    assert(unreadable.decision == SimplificationDecision::Invalid);

    geometry->setNormalArray(nullptr);
    auto* vertices = dynamic_cast<osg::Vec3Array*>(geometry->getVertexArray());
    assert(vertices);
    const osg::Vec3 original_vertex = vertices->front();
    vertices->front().x() = std::numeric_limits<float>::quiet_NaN();
    const PrimitiveSimplificationResult non_finite =
        SimplifyPrimitiveCandidate(*geometry, normalized, params);
    assert(non_finite.decision == SimplificationDecision::Invalid);
    vertices->front() = original_vertex;
}

void non_triangle_geometry_is_rejected_without_mutation() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 1.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);
    osg::ref_ptr<osg::DrawArrays> lines = new osg::DrawArrays(GL_LINES, 0, 4);
    geometry->addPrimitiveSet(lines);

    SimplificationParams params;
    params.enable_simplification = true;
    const bool ok = simplify_mesh_geometry(geometry, params);

    assert(!ok);
    assert(geometry->getVertexArray() == vertices.get());
    assert(geometry->getPrimitiveSet(0) == lines.get());
}

void every_triangle_primitive_is_processed_without_replacing_vertices() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    for (int y = 0; y < 3; ++y) {
        for (int x = 0; x < 3; ++x) {
            vertices->push_back(osg::Vec3(static_cast<float>(x), static_cast<float>(y), 0.0f));
        }
    }
    geometry->setVertexArray(vertices);

    const unsigned int grid_indices[] = {
        0, 1, 4, 0, 4, 3,
        1, 2, 5, 1, 5, 4,
        3, 4, 7, 3, 7, 6,
        4, 5, 8, 4, 8, 7,
    };
    for (int primitive = 0; primitive < 2; ++primitive) {
        osg::ref_ptr<osg::DrawElementsUInt> triangles = new osg::DrawElementsUInt(GL_TRIANGLES);
        triangles->insert(triangles->end(), std::begin(grid_indices), std::end(grid_indices));
        geometry->addPrimitiveSet(triangles);
    }

    SimplificationParams params;
    params.enable_simplification = true;
    params.target_ratio = 0.25f;
    params.target_error = 1.0f;
    const bool ok = simplify_mesh_geometry(geometry, params);

    assert(ok);
    assert(geometry->getVertexArray() == vertices.get());
    assert(geometry->getNumPrimitiveSets() == 2);
    assert(geometry->getPrimitiveSet(0)->getNumIndices() < std::size(grid_indices));
    assert(geometry->getPrimitiveSet(1)->getNumIndices() < std::size(grid_indices));
}

void draco_rejects_multiple_primitive_sets_instead_of_reusing_first_stream() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);
    for (int primitive = 0; primitive < 2; ++primitive) {
        osg::ref_ptr<osg::DrawElementsUInt> triangles =
            new osg::DrawElementsUInt(GL_TRIANGLES);
        triangles->push_back(0);
        triangles->push_back(1);
        triangles->push_back(2);
        geometry->addPrimitiveSet(triangles);
    }

    DracoCompressionParams params;
    params.enable_compression = true;
    std::vector<unsigned char> encoded;
    size_t encoded_size = 0;

    const bool ok = compress_mesh_geometry(
        geometry, params, encoded, encoded_size, nullptr, nullptr, nullptr, nullptr, nullptr);

    assert(!ok);
    assert(encoded.empty());
    assert(encoded_size == 0);
}

void draco_candidates_remap_vertices_in_stable_first_use_order_independently() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec2Array> texcoords = new osg::Vec2Array();
    for (int i = 0; i < 6; ++i) {
        vertices->push_back({static_cast<float>(i), static_cast<float>(i % 2), 0.0f});
        normals->push_back({0.0f, 0.0f, 1.0f});
        texcoords->push_back({static_cast<float>(i) / 5.0f, 0.0f});
    }
    geometry->setVertexArray(vertices);
    geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
    geometry->setTexCoordArray(0, texcoords, osg::Array::BIND_PER_VERTEX);

    DracoCompressionParams params;
    const DracoPrimitiveResult first =
        CompressPrimitiveCandidate(*geometry, {2, 0, 1}, params);
    const DracoPrimitiveResult second =
        CompressPrimitiveCandidate(*geometry, {5, 3, 4}, params);

    assert(first.decision == DracoDecision::NoSizeBenefit);
    assert(second.decision == DracoDecision::NoSizeBenefit);
    assert(first.point_count == 3 && second.point_count == 3);
    assert((first.source_vertex_indices == std::vector<std::uint32_t>{2, 0, 1}));
    assert((second.source_vertex_indices == std::vector<std::uint32_t>{5, 3, 4}));
    assert((first.local_triangle_indices == std::vector<std::uint32_t>{0, 1, 2}));
    assert((second.local_triangle_indices == std::vector<std::uint32_t>{0, 1, 2}));
    assert(!first.data.empty() && !second.data.empty());
    assert(first.data.data() != second.data.data());
    assert(first.source_vertex_indices.data() != second.source_vertex_indices.data());
    assert(first.local_triangle_indices.data() != second.local_triangle_indices.data());
    assert(first.data != second.data);
    assert(first.position_attribute_id >= 0 && second.position_attribute_id >= 0);
    assert(first.normal_attribute_id >= 0 && second.normal_attribute_id >= 0);
    assert(first.texcoord_attribute_id >= 0 && second.texcoord_attribute_id >= 0);
    assert(first.position_min == osg::Vec3f(0.0f, 0.0f, 0.0f));
    assert(first.position_max == osg::Vec3f(2.0f, 1.0f, 0.0f));
    assert(second.position_min == osg::Vec3f(3.0f, 0.0f, 0.0f));
    assert(second.position_max == osg::Vec3f(5.0f, 1.0f, 0.0f));
    assert(DracoCompressionParams{}.position_quantization_bits == 14);
    assert(DracoCompressionParams{}.normal_quantization_bits == 10);
    assert(DracoCompressionParams{}.tex_coord_quantization_bits == 12);
}

void draco_candidate_rejects_invalid_degenerate_and_mismatched_inputs() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);

    DracoCompressionParams params;
    params.enable_compression = true;
    assert(CompressPrimitiveCandidate(*geometry, {0, 1, 3}, params).decision ==
           DracoDecision::Invalid);
    assert(CompressPrimitiveCandidate(*geometry, {0, 0, 1}, params).decision ==
           DracoDecision::Invalid);
    assert(CompressPrimitiveCandidate(*geometry, {0, 1}, params).decision ==
           DracoDecision::Invalid);

    osg::ref_ptr<osg::Vec3Array> short_normals = new osg::Vec3Array();
    short_normals->push_back({0.0f, 0.0f, 1.0f});
    geometry->setNormalArray(short_normals);
    assert(CompressPrimitiveCandidate(*geometry, {0, 1, 2}, params).decision ==
           DracoDecision::Invalid);

    geometry->setNormalArray(nullptr);
    osg::ref_ptr<osg::Vec2Array> short_texcoords = new osg::Vec2Array();
    short_texcoords->push_back({0.0f, 0.0f});
    geometry->setTexCoordArray(0, short_texcoords);
    assert(CompressPrimitiveCandidate(*geometry, {0, 1, 2}, params).decision ==
           DracoDecision::Invalid);

    geometry->setTexCoordArray(0, nullptr);
    osg::ref_ptr<osg::Vec3Array> overall_normals = new osg::Vec3Array(3);
    geometry->setNormalArray(overall_normals, osg::Array::BIND_OVERALL);
    assert(CompressPrimitiveCandidate(*geometry, {0, 1, 2}, params).decision ==
           DracoDecision::Invalid);
    geometry->setNormalArray(nullptr);

}

void draco_candidate_keeps_tiny_payload_uncompressed_when_not_smaller() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);

    DracoCompressionParams params;
    params.enable_compression = true;
    const DracoPrimitiveResult result =
        CompressPrimitiveCandidate(*geometry, {0, 1, 2}, params);
    assert(result.decision == DracoDecision::NoSizeBenefit);
    assert(!result.data.empty());
    assert(result.point_count == 3);
    assert(result.raw_payload_bytes == 39);
}

void draco_candidate_adopts_a_beneficial_non_degenerate_grid() {
    constexpr std::uint32_t side = 16;
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array();
    osg::ref_ptr<osg::Vec2Array> texcoords = new osg::Vec2Array();
    for (std::uint32_t y = 0; y < side; ++y) {
        for (std::uint32_t x = 0; x < side; ++x) {
            vertices->push_back({
                static_cast<float>(x), static_cast<float>(y), 0.0f});
            normals->push_back({0.0f, 0.0f, 1.0f});
            texcoords->push_back({
                static_cast<float>(x) / static_cast<float>(side - 1),
                static_cast<float>(y) / static_cast<float>(side - 1)});
        }
    }
    geometry->setVertexArray(vertices);
    geometry->setNormalArray(normals, osg::Array::BIND_PER_VERTEX);
    geometry->setTexCoordArray(0, texcoords, osg::Array::BIND_PER_VERTEX);

    std::vector<std::uint32_t> indices;
    for (std::uint32_t y = 0; y + 1 < side; ++y) {
        for (std::uint32_t x = 0; x + 1 < side; ++x) {
            const std::uint32_t lower_left = y * side + x;
            const std::uint32_t lower_right = lower_left + 1;
            const std::uint32_t upper_left = lower_left + side;
            const std::uint32_t upper_right = upper_left + 1;
            indices.insert(indices.end(), {
                lower_left, lower_right, upper_right,
                lower_left, upper_right, upper_left});
        }
    }

    const DracoPrimitiveResult result = CompressPrimitiveCandidate(
        *geometry, indices, DracoCompressionParams{});

    assert(result.decision == DracoDecision::Adopted);
    assert(!result.data.empty());
    assert(result.data.size() < result.raw_payload_bytes);
    assert(result.point_count == vertices->size());
    assert(result.source_vertex_indices.size() == result.point_count);
    assert(result.local_triangle_indices.size() == indices.size());
    assert(result.position_attribute_id >= 0);
    assert(result.normal_attribute_id >= 0);
    assert(result.texcoord_attribute_id >= 0);
    assert(result.position_min == osg::Vec3f(0.0f, 0.0f, 0.0f));
    assert(result.position_max == osg::Vec3f(15.0f, 15.0f, 0.0f));
    assert(DracoCompressionParams{}.position_quantization_bits == 14);
    for (std::size_t i = 0; i < indices.size(); ++i) {
        const std::uint32_t local_index = result.local_triangle_indices[i];
        assert(local_index < result.source_vertex_indices.size());
        assert(result.source_vertex_indices[local_index] == indices[i]);
    }
}

void draco_accepts_one_valid_triangle_list() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);
    osg::ref_ptr<osg::DrawElementsUInt> triangles =
        new osg::DrawElementsUInt(GL_TRIANGLES);
    triangles->push_back(0);
    triangles->push_back(1);
    triangles->push_back(2);
    geometry->addPrimitiveSet(triangles);

    DracoCompressionParams params;
    params.enable_compression = true;
    std::vector<unsigned char> encoded;
    size_t encoded_size = 0;

    const bool ok = compress_mesh_geometry(
        geometry, params, encoded, encoded_size, nullptr, nullptr, nullptr, nullptr, nullptr);

    assert(ok);
    assert(encoded_size == encoded.size());
    assert(!encoded.empty());
}

void draco_wrapper_normalizes_draw_arrays_subranges() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    for (int i = 0; i < 6; ++i) {
        vertices->push_back({static_cast<float>(i), 0.0f, 0.0f});
    }
    geometry->setVertexArray(vertices);
    geometry->addPrimitiveSet(new osg::DrawArrays(GL_TRIANGLES, 3, 3));

    DracoCompressionParams params;
    params.enable_compression = true;
    std::vector<unsigned char> encoded;
    size_t encoded_size = 0;

    assert(compress_mesh_geometry(
        geometry, params, encoded, encoded_size,
        nullptr, nullptr, nullptr, nullptr, nullptr));
    assert(!encoded.empty());
    assert(encoded_size == encoded.size());
}

osg::ref_ptr<osg::Geometry> make_indexed_triangle_geometry() {
    osg::ref_ptr<osg::Geometry> geometry = new osg::Geometry();
    osg::ref_ptr<osg::Vec3Array> vertices = new osg::Vec3Array();
    vertices->push_back({0.0f, 0.0f, 0.0f});
    vertices->push_back({1.0f, 0.0f, 0.0f});
    vertices->push_back({0.0f, 1.0f, 0.0f});
    geometry->setVertexArray(vertices);
    osg::ref_ptr<osg::DrawElementsUInt> triangles =
        new osg::DrawElementsUInt(GL_TRIANGLES);
    triangles->push_back(0);
    triangles->push_back(1);
    triangles->push_back(2);
    geometry->addPrimitiveSet(triangles);
    return geometry;
}

void draco_rejects_mismatched_normal_array() {
    osg::ref_ptr<osg::Geometry> geometry = make_indexed_triangle_geometry();
    osg::ref_ptr<osg::Vec3Array> normals = new osg::Vec3Array();
    normals->push_back({0.0f, 0.0f, 1.0f});
    normals->push_back({0.0f, 0.0f, 1.0f});
    geometry->setNormalArray(normals);

    DracoCompressionParams params;
    params.enable_compression = true;
    std::vector<unsigned char> encoded;
    size_t encoded_size = 0;
    int normal_id = 99;

    assert(!compress_mesh_geometry(
        geometry, params, encoded, encoded_size,
        nullptr, &normal_id, nullptr, nullptr, nullptr));
    assert(normal_id == -1);
}

void draco_rejects_mismatched_texcoord_array() {
    osg::ref_ptr<osg::Geometry> geometry = make_indexed_triangle_geometry();
    osg::ref_ptr<osg::Vec2Array> texcoords = new osg::Vec2Array();
    texcoords->push_back({0.0f, 0.0f});
    texcoords->push_back({1.0f, 0.0f});
    geometry->setTexCoordArray(0, texcoords);

    DracoCompressionParams params;
    params.enable_compression = true;
    std::vector<unsigned char> encoded;
    size_t encoded_size = 0;
    int texcoord_id = 99;

    assert(!compress_mesh_geometry(
        geometry, params, encoded, encoded_size,
        nullptr, nullptr, &texcoord_id, nullptr, nullptr));
    assert(texcoord_id == -1);
}

void validates_ktx2_identifier_before_assigning_mime_type() {
    const std::vector<unsigned char> invalid(12, 0);
    const std::vector<unsigned char> short_data = {0xab, 'K', 'T', 'X'};
    const std::vector<unsigned char> valid = {
        0xab, 'K', 'T', 'X', ' ', '2', '0', 0xbb,
        0x0d, 0x0a, 0x1a, 0x0a};

    assert(!IsValidKtx2Data(invalid));
    assert(!IsValidKtx2Data(short_data));
    assert(IsValidKtx2Data(valid));
}

void draco_size_decision_rejects_empty_encoded_payload() {
    std::size_t raw_payload_bytes = 999;
    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               0, 3, 1, 3, sizeof(float) * 3, raw_payload_bytes) ==
           DracoDecision::EncodeFailed);
    assert(raw_payload_bytes == 39);

    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               38, 3, 1, 3, sizeof(float) * 3, raw_payload_bytes) ==
           DracoDecision::Adopted);
    assert(raw_payload_bytes == 39);
    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               39, 3, 1, 3, sizeof(float) * 3, raw_payload_bytes) ==
           DracoDecision::NoSizeBenefit);
    assert(raw_payload_bytes == 39);
}

void draco_raw_payload_size_rejects_multiply_and_add_overflow() {
    const std::size_t maximum = std::numeric_limits<std::size_t>::max();
    std::size_t raw_payload_bytes = 999;

    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               1, maximum, 2, 1, 1, raw_payload_bytes) ==
           DracoDecision::Invalid);
    assert(raw_payload_bytes == 0);

    raw_payload_bytes = 999;
    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               1, 1, 1, maximum, 2, raw_payload_bytes) ==
           DracoDecision::Invalid);
    assert(raw_payload_bytes == 0);

    raw_payload_bytes = 999;
    assert(mesh_processor_detail::ClassifyDracoCandidateSize(
               1, maximum / 2, 2, 1, 2, raw_payload_bytes) ==
           DracoDecision::Invalid);
    assert(raw_payload_bytes == 0);
}

void draco_count_validation_matches_uint32_sentinel_boundaries() {
    const std::size_t maximum_draco_count =
        std::numeric_limits<std::uint32_t>::max();

    assert(mesh_processor_detail::CanRepresentDracoCounts(
        maximum_draco_count, maximum_draco_count));
    assert(!mesh_processor_detail::CanRepresentDracoCounts(
        maximum_draco_count + 1, maximum_draco_count));
    assert(!mesh_processor_detail::CanRepresentDracoCounts(
        maximum_draco_count, maximum_draco_count + 1));

    assert(mesh_processor_detail::CanAppendDracoPoint(
        maximum_draco_count - 1));
    assert(!mesh_processor_detail::CanAppendDracoPoint(
        maximum_draco_count));
}

} // namespace

int main() {
    triangles_remain_unchanged_for_all_draw_elements_widths();
    triangle_strip_preserves_front_face_winding();
    triangle_fan_uses_the_first_vertex_as_center();
    quads_are_split_on_a_stable_diagonal();
    quad_strip_preserves_quad_winding();
    draw_arrays_uses_first_as_the_global_index_base();
    degenerate_strip_triangles_are_counted_and_filtered();
    invalid_indices_clear_the_output();
    incomplete_groups_and_empty_triangle_results_are_invalid();
    unsupported_modes_do_not_mutate_the_source();
    rejects_non_triangle_index_count_without_mutating_input();
    invalid_texture_is_reported_instead_of_replaced_with_white_jpeg();
    texture_selection_never_selects_a_larger_or_invalid_ktx2();
    texture_mipmap_policy_changes_at_256_pixels();
    real_texture_candidates_apply_the_256_pixel_mipmap_boundary();
    padded_rgba_texture_falls_back_to_png_without_losing_alpha();
    padded_bgra_texture_is_reordered_and_preserves_alpha();
    padded_rgb_texture_falls_back_to_jpeg();
    valid_rgba_data_produces_a_ktx2_file();
    concurrent_ktx2_requests_are_serialized_safely();
    primitive_simplification_does_not_modify_source_geometry();
    primitive_simplification_failures_are_local_to_each_candidate();
    primitive_simplification_only_validates_referenced_vertex_domains();
    primitive_simplification_reports_disabled_and_unchanged_candidates();
    primitive_simplification_rejects_mismatched_and_non_finite_attributes();
    non_triangle_geometry_is_rejected_without_mutation();
    every_triangle_primitive_is_processed_without_replacing_vertices();
    draco_candidates_remap_vertices_in_stable_first_use_order_independently();
    draco_candidate_rejects_invalid_degenerate_and_mismatched_inputs();
    draco_candidate_keeps_tiny_payload_uncompressed_when_not_smaller();
    draco_candidate_adopts_a_beneficial_non_degenerate_grid();
    draco_size_decision_rejects_empty_encoded_payload();
    draco_raw_payload_size_rejects_multiply_and_add_overflow();
    draco_count_validation_matches_uint32_sentinel_boundaries();
    draco_rejects_multiple_primitive_sets_instead_of_reusing_first_stream();
    draco_accepts_one_valid_triangle_list();
    draco_wrapper_normalizes_draw_arrays_subranges();
    draco_rejects_mismatched_normal_array();
    draco_rejects_mismatched_texcoord_array();
    validates_ktx2_identifier_before_assigning_mime_type();
    std::cout << "mesh processor regression tests passed\n";
    return 0;
}

#include "mesh_processor.h"

#include <osg/Geometry>
#include <osg/Image>
#include <osg/PrimitiveSet>
#include <osg/Texture2D>

#include <algorithm>
#include <array>
#include <cassert>
#include <iostream>
#include <iterator>
#include <string>
#include <thread>
#include <vector>

namespace {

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
    std::vector<unsigned char> encoded;
    std::string mime_type;
    const bool ok = process_texture(texture, encoded, mime_type, false);

    const unsigned char png_signature[] = {0x89, 'P', 'N', 'G', 0x0d, 0x0a, 0x1a, 0x0a};
    assert(ok);
    assert(mime_type == "image/png");
    assert(encoded.size() >= std::size(png_signature));
    assert(std::equal(std::begin(png_signature), std::end(png_signature), encoded.begin()));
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
    std::vector<unsigned char> encoded;
    std::string mime_type;
    const bool ok = process_texture(texture, encoded, mime_type, false);

    assert(ok);
    assert(mime_type == "image/jpeg");
    assert(encoded.size() >= 2);
    assert(encoded[0] == 0xff && encoded[1] == 0xd8);
}

void valid_rgba_data_produces_a_ktx2_file() {
    std::vector<unsigned char> rgba(4 * 4 * 4, 255);
    for (size_t pixel = 0; pixel < 16; ++pixel) {
        rgba[pixel * 4 + 0] = static_cast<unsigned char>(pixel * 11);
        rgba[pixel * 4 + 1] = static_cast<unsigned char>(255 - pixel * 7);
    }
    std::vector<unsigned char> encoded;
    const bool ok = compress_to_ktx2(rgba, 4, 4, encoded);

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
            results[worker] = compress_to_ktx2(rgba, 4, 4, encoded) &&
                              encoded.size() >= 4 && encoded[0] == 0xab;
        });
    }
    for (auto& worker : workers) {
        worker.join();
    }
    assert(std::all_of(results.begin(), results.end(), [](bool result) { return result; }));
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

void draco_rejects_draw_arrays_subranges() {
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

    assert(!compress_mesh_geometry(
        geometry, params, encoded, encoded_size,
        nullptr, nullptr, nullptr, nullptr, nullptr));
    assert(encoded.empty());
    assert(encoded_size == 0);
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

} // namespace

int main() {
    rejects_non_triangle_index_count_without_mutating_input();
    invalid_texture_is_reported_instead_of_replaced_with_white_jpeg();
    padded_rgba_texture_falls_back_to_png_without_losing_alpha();
    padded_rgb_texture_falls_back_to_jpeg();
    valid_rgba_data_produces_a_ktx2_file();
    concurrent_ktx2_requests_are_serialized_safely();
    non_triangle_geometry_is_rejected_without_mutation();
    every_triangle_primitive_is_processed_without_replacing_vertices();
    draco_rejects_multiple_primitive_sets_instead_of_reusing_first_stream();
    draco_accepts_one_valid_triangle_list();
    draco_rejects_draw_arrays_subranges();
    draco_rejects_mismatched_normal_array();
    draco_rejects_mismatched_texcoord_array();
    validates_ktx2_identifier_before_assigning_mime_type();
    std::cout << "mesh processor regression tests passed\n";
    return 0;
}

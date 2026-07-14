#include <osg/Material>
#include <osg/PagedLOD>
#include <osgDB/ReadFile>
#include <osgDB/ConvertUTF>
#include <osgUtil/Optimizer>
#include <osgUtil/SmoothingVisitor>
#include <Eigen/Eigen>

#include <set>
#include <cmath>
#include <spdlog/spdlog.h>
#include <vector>
#include <string>
#include <cstring>
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <limits>
#include <filesystem>
#include <mutex>
#include <system_error>

// Add Basis Universal includes for KTX2 compression
#include <basisu/encoder/basisu_comp.h>
#include <basisu/transcoder/basisu_transcoder.h>

// Add Draco compression includes
#include "mesh_processor.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define TINYGLTF_IMPLEMENTATION
#include <tiny_gltf.h>
#include <nlohmann/json.hpp>
#include "extern.h"
#include "coordinate_transformer.h"
#include "osgb_conversion_utils.h"

using namespace std;

#ifdef max
#undef max
#endif // max
#ifdef min
#undef min
#endif // max

// 引入osg插件和序列化
// USE_OSGPLUGIN is needed for static plugin registration on Linux/macOS
// On Windows with dynamic linking, plugins are loaded at runtime instead
#if defined(__unix__) || defined(__APPLE__)
#include <osgDB/Registry>
USE_OSGPLUGIN(osg)
USE_OSGPLUGIN(osg2)
USE_OSGPLUGIN(rgb)
USE_OSGPLUGIN(tga)
USE_OSGPLUGIN(jpeg)
USE_OSGPLUGIN(png)
USE_SERIALIZER_WRAPPER_LIBRARY(osg)
#endif

struct DracoState {
    bool compressed;
    int bufferView;
    int posId;
    int normId;
    int texId;
    int batchId;
};

// Helper function to log OSG plugin search paths
void log_osg_plugin_info() {
    printf("\n=== OpenSceneGraph Plugin Loading Information ===\n");

    // Get OSG Registry singleton
    osgDB::Registry* registry = osgDB::Registry::instance();

    // Log OSG_LIBRARY_PATH environment variable
    const char* osg_lib_path = getenv("OSG_LIBRARY_PATH");
    if (osg_lib_path) {
        printf("OSG_LIBRARY_PATH env variable: %s\n", osg_lib_path);
    } else {
        printf("OSG_LIBRARY_PATH env variable: NOT SET\n");
    }

    // Log library file paths that OSG will search
    const osgDB::FilePathList& libPaths = registry->getLibraryFilePathList();
    printf("OSG Library Search Paths (%zu paths):\n", libPaths.size());
    for (size_t i = 0; i < libPaths.size(); ++i) {
        printf("  [%zu] %s\n", i, libPaths[i].c_str());
    }

    // Log data file paths
    const osgDB::FilePathList& dataPaths = registry->getDataFilePathList();
    printf("OSG Data File Search Paths (%zu paths):\n", dataPaths.size());
    for (size_t i = 0; i < dataPaths.size(); ++i) {
        printf("  [%zu] %s\n", i, dataPaths[i].c_str());
    }

    printf("=== End of OSG Plugin Information ===\n\n");
}

template<class T>
void put_val(std::vector<unsigned char>& buf, T val) {
    buf.insert(buf.end(), (unsigned char*)&val, (unsigned char*)&val + sizeof(T));
}

template<class T>
void put_val(std::string& buf, T val) {
    buf.append((unsigned char*)&val, (unsigned char*)&val + sizeof(T));
}

void write_buf(void* context, void* data, int len) {
    std::vector<char> *buf = (std::vector<char>*)context;
    buf->insert(buf->end(), (char*)data, (char*)data + len);
}

struct TileBox
{
    std::vector<double> max;
    std::vector<double> min;

    void extend(double ratio) {
        ratio /= 2;
        double x = max[0] - min[0];
        double y = max[1] - min[1];
        double z = max[2] - min[2];
        max[0] += x * ratio;
        max[1] += y * ratio;
        max[2] += z * ratio;

        min[0] -= x * ratio;
        min[1] -= y * ratio;
        min[2] -= z * ratio;
    }
};

struct osg_tree {
    TileBox bbox;
    double geometricError;
    std::string file_name;
    std::string b3dm_name;
    std::vector<osg_tree> sub_nodes;
    // When the node contains PagedLOD and Other nodes, create a new group node
    int type; // 0: group, 1: PagedLOD nodes (default), 2: Other nodes;
};

class InfoVisitor : public osg::NodeVisitor
{
    std::string path;
    bool skip_missing;
public:
    bool coordinate_conversion_failed = false;
    InfoVisitor(std::string _path, bool loadAllType = false, bool skipMissing = false)
    :osg::NodeVisitor(TRAVERSE_ALL_CHILDREN)
    , path(_path), skip_missing(skipMissing), is_loadAllType(loadAllType), is_pagedlod(loadAllType)
    {}

    ~InfoVisitor() {
    }

    void apply(osg::Geometry& geometry){
        if (geometry.getVertexArray() == nullptr
            || geometry.getVertexArray()->getDataSize() == 0U
            || geometry.getNumPrimitiveSets() == 0U)
            return;

        if (is_pagedlod)
            geometry_array.push_back(&geometry);
        else
            other_geometry_array.push_back(&geometry);

        // 获取全局坐标转换器
        coords::CoordinateTransformer* transformer = GetGlobalTransformer();

        // 检查是否有坐标转换器且需要OGR转换
        bool needs_transform = transformer && transformer->HasGeoReference();

        if (needs_transform)
        {
            osg::Vec3Array *vertexArr = (osg::Vec3Array *)geometry.getVertexArray();

            /** 1. We obtain the bound of this tile */
            glm::dvec3 Min = glm::dvec3(DBL_MAX);
            glm::dvec3 Max = glm::dvec3(-DBL_MAX);
            for (int VertexIndex = 0; VertexIndex < vertexArr->size(); VertexIndex++)
            {
                osg::Vec3d Vertex = vertexArr->at(VertexIndex);
                glm::dvec3 vertex = glm::dvec3(Vertex.x(), Vertex.y(), Vertex.z());
                Min = glm::min(vertex, Min);
                Max = glm::max(vertex, Max);
            }

            /**
             * 2. We correct the eight points of the bounding box.
             * The point will be transformed from projected coordinate system
             * which is given by the original osgb tileset to geographic coordinate system,
             * and then transformed to Cesium ECEF coordinate system,
             * at last we transform the point from ECEF to the ENU of the origin.
             * We do this to correct the coordinate offset that
             * can occur when the tile is located far from the origin.
             */
            auto Correction = [&](glm::dvec3 Point) {
                glm::dvec3 corrected;
                if (!transformer->TryToLocalENU(Point, corrected)) {
                    coordinate_conversion_failed = true;
                    return Point;
                }
                return corrected;
            };
            vector<glm::dvec4> OriginalPoints(8);
            vector<glm::dvec4> CorrectedPoints(8);
            OriginalPoints[0] = glm::dvec4(Min.x, Min.y, Min.z, 1);
            OriginalPoints[1] = glm::dvec4(Max.x, Min.y, Min.z, 1);
            OriginalPoints[2] = glm::dvec4(Min.x, Max.y, Min.z, 1);
            OriginalPoints[3] = glm::dvec4(Min.x, Min.y, Max.z, 1);
            OriginalPoints[4] = glm::dvec4(Max.x, Max.y, Min.z, 1);
            OriginalPoints[5] = glm::dvec4(Min.x, Max.y, Max.z, 1);
            OriginalPoints[6] = glm::dvec4(Max.x, Min.y, Max.z, 1);
            OriginalPoints[7] = glm::dvec4(Max.x, Max.y, Max.z, 1);
            for (int i = 0; i < 8; i++)
                CorrectedPoints[i] = glm::dvec4(Correction(OriginalPoints[i]), 1);
            if (coordinate_conversion_failed) {
                return;
            }

            /**
             * 3. We use the least squares method to calculate the transformation matrix
             * that transforms the original box to the corrected box.
            */
            Eigen::MatrixXd A, B;
            A.resize(8, 4);
            B.resize(8, 4);
            for (int row = 0; row < 8; row++)
            {
                A.row(row) << OriginalPoints[row].x, OriginalPoints[row].y, OriginalPoints[row].z, 1;
            }
            for (int row = 0; row < 8; row++)
            {
                B.row(row) << CorrectedPoints[row].x, CorrectedPoints[row].y, CorrectedPoints[row].z, 1;
            }
            Eigen::BDCSVD<Eigen::MatrixXd> SVD(A, Eigen::ComputeThinU | Eigen::ComputeThinV);
            Eigen::MatrixXd X = SVD.solve(B);

            /*
             * 4. At last we apply the matrix to all the points of the tile to correct the offset.
            */
            glm::dmat4 Transform = glm::dmat4(
                X(0, 0), X(0, 1), X(0, 2), X(0, 3),
                X(1, 0), X(1, 1), X(1, 2), X(1, 3),
                X(2, 0), X(2, 1), X(2, 2), X(2, 3),
                X(3, 0), X(3, 1), X(3, 2), X(3, 3));

            for (int VertexIndex = 0; VertexIndex < vertexArr->size(); VertexIndex++)
            {
                osg::Vec3d Vertex = vertexArr->at(VertexIndex);
                glm::dvec4 v = Transform * glm::dvec4(Vertex.x(), Vertex.y(), Vertex.z(), 1);
                Vertex = osg::Vec3d(v.x, v.y, v.z);
                vertexArr->at(VertexIndex) = Vertex;
            }
        }
        if (auto ss = geometry.getStateSet() ) {
            osg::Texture* tex = dynamic_cast<osg::Texture*>(ss->getTextureAttribute(0, osg::StateAttribute::TEXTURE));
            if (tex) {
                if (is_pagedlod)
                    texture_array.insert(tex);
                else
                    other_texture_array.insert(tex);
                texture_map[&geometry] = tex;
            }
        }
    }

    void apply(osg::PagedLOD& node) {
        //std::string path = node.getDatabasePath();
        int n = node.getNumFileNames();
        for (size_t i = 1; i < n; i++)
        {
            std::string file_name = path + "/" + node.getFileName(i);
            std::error_code file_error;
            const bool exists = std::filesystem::exists(file_name, file_error);
            if (file_error) {
                // Permission and I/O errors are not "missing file" cases and
                // must never be hidden by --skip-missing.
                LOG_E("Failed to inspect PagedLOD file %s: %s",
                      file_name.c_str(), file_error.message().c_str());
                missing_sub_node_names.push_back(file_name);
                continue;
            }
            if (!exists) {
                if (skip_missing) {
                    LOG_W("Skipping missing PagedLOD file: %s", file_name.c_str());
                    continue;
                }
                // Strict mode records the missing dependency so tree building
                // can fail explicitly after the visitor finishes.  Throwing
                // from an OSG visitor would make cleanup and FFI handling harder.
                missing_sub_node_names.push_back(file_name);
                continue;
            }
            sub_node_names.push_back(file_name);
        }
        if (!is_loadAllType) is_pagedlod = true;
        traverse(node);
        if (!is_loadAllType) is_pagedlod = false;
    }

public:
    // Storing PagedLOD Geometry
    std::vector<osg::Geometry*> geometry_array;
    std::set<osg::Texture*> texture_array;
    std::map<osg::Geometry*, osg::Texture*> texture_map;
    std::vector<std::string> sub_node_names;
    std::vector<std::string> missing_sub_node_names;
    bool is_loadAllType; // true: Store all geometry to geometry_array, false: Store by type
    bool is_pagedlod;
    // Storing Other Geometry
    std::vector<osg::Geometry*> other_geometry_array;
    std::set<osg::Texture*> other_texture_array;
};

double get_geometric_error(TileBox& bbox){
    if (bbox.max.empty() || bbox.min.empty())
    {
        //LOG_E("bbox is empty!");
        return 0;
    }

    double max_err = std::max((bbox.max[0] - bbox.min[0]),(bbox.max[1] - bbox.min[1]));
    max_err = std::max(max_err, (bbox.max[2] - bbox.min[2]));
    return max_err / 2.0;
//     const double pi = std::acos(-1);
//     double round = 2 * pi * 6378137.0 / 128.0;
//     return round / std::pow(2.0, lvl );
}

std::string get_file_name(std::string path) {
    auto p0 = path.find_last_of("/\\");
    if (p0 == std::string::npos)
        return path;
    return path.substr(p0 + 1);
}

std::string replace(std::string str, std::string s0, std::string s1) {
    auto p0 = str.find(s0);
    if (p0 == std::string::npos)
        return str;
    return str.replace(p0, s0.length(), s1);
}

std::string get_parent(std::string str) {
    auto p0 = str.find_last_of("/\\");
    if (p0 != std::string::npos)
        return str.substr(0, p0);
    else
        return "";
}

std::string normalize_path(const char* path)
{
    if (!path) {
        return std::string();
    }

#ifdef _WIN32
    std::string p(path);

    // \\?\UNC\server\share\xxx  ->  \\server\share\xxx
    const std::string uncPrefix = R"(\\?\UNC\)";
    if (p.rfind(uncPrefix, 0) == 0)
    {
        return R"(\\)" + p.substr(uncPrefix.length());
    }

    // \\?\C:\xxx  ->  C:\xxx
    const std::string longPrefix = R"(\\?\)";
    if (p.rfind(longPrefix, 0) == 0)
    {
        return p.substr(longPrefix.length());
    }

    return p;
#else
    return std::string(path);
#endif
}

std::string osg_string ( const char* path ) {
    #ifdef WIN32
        std::string root_path =
        osgDB::convertStringFromUTF8toCurrentCodePage(normalize_path(path));
    #else
        std::string root_path = (path);
    #endif // WIN32
    return root_path;
}

std::string utf8_string (const char* path) {
    #ifdef WIN32
        std::string utf8 =
        osgDB::convertStringFromCurrentCodePageToUTF8(path);
    #else
        std::string utf8 = (path);
    #endif // WIN32
    return utf8;
}

int get_lvl_num(std::string file_name){
    std::string stem = get_file_name(file_name);
    auto p0 = stem.find("_L");
    auto p1 = stem.find("_", p0 + 2);
    if (p0 != std::string::npos && p1 != std::string::npos) {
        std::string substr = stem.substr(p0 + 2, p1 - p0 - 2);
        try { return std::stol(substr); }
        catch (...) {
            return -1;
        }
    }
    else if(p0 != std::string::npos){
        size_t end = p0 + 2;
        while (end < stem.size() &&
               std::isdigit(static_cast<unsigned char>(stem[end]))) {
            ++end;
        }
        if (end == p0 + 2) return -1;
        std::string substr = stem.substr(p0 + 2, end - p0 - 2);
        try { return std::stol(substr); }
        catch (...) {
            return -1;
        }
    }
    return -1;
}

osgb_utils::OsgbBuildStatus get_all_tree(const std::string& file_name, bool skip_missing, osg_tree& root_tile) {
    root_tile = osg_tree{};
    vector<string> fileNames = { file_name };

    // Log OSG plugin information on first call
    static std::once_flag plugin_log_once;
    std::call_once(plugin_log_once, []() {
        log_osg_plugin_info();
    });

    InfoVisitor infoVisitor(get_parent(file_name), false, skip_missing);
    {   // add block to release Node
        osg::ref_ptr<osg::Node> root = osgDB::readNodeFiles(fileNames);
        if (!root) {
            std::string name = utf8_string(file_name.c_str());
            LOG_E("read node files [%s] fail!", name.c_str());
            return osgb_utils::OsgbBuildStatus::SourceFailure;
        }
        root_tile.file_name = file_name;
        root_tile.type = 1;
        root->accept(infoVisitor);
    }

    const auto visitor_status = osgb_utils::StatusFromCoordinateVisitor(
        infoVisitor.coordinate_conversion_failed);
    if (osgb_utils::ShouldAbortConversion(visitor_status)) {
        LOG_E("Coordinate conversion failed while reading %s", file_name.c_str());
        return visitor_status;
    }

    if (!infoVisitor.missing_sub_node_names.empty()) {
        for (const std::string& missing : infoVisitor.missing_sub_node_names) {
            LOG_E("Required PagedLOD file is missing: %s", missing.c_str());
        }
        return osgb_utils::OsgbBuildStatus::SourceFailure;
    }

    for (auto& i : infoVisitor.sub_node_names) {
        osg_tree tree;
        const auto child_status = get_all_tree(i, skip_missing, tree);
        const auto aggregate_status = osgb_utils::MergeRecursiveBuildStatus(
            osgb_utils::OsgbBuildStatus::Success, child_status);
        if (osgb_utils::ShouldAbortConversion(aggregate_status)) {
            // CoordinateFailure must cross every recursive boundary; unlike a
            // deliberately pruned branch it must never be treated as an empty tree.
            return aggregate_status;
        }
        if (child_status == osgb_utils::OsgbBuildStatus::PrunedOrEmpty) {
            continue;
        }
        // When the node type is Group, simply add its child nodes to the current node
        if (tree.type == 0) {
            for (auto& node : tree.sub_nodes)
                root_tile.sub_nodes.push_back(node);
        }
        else {
            root_tile.sub_nodes.push_back(tree);
        }
    }

    // PagedLOD geometry and non-PagedLOD geometry are independent siblings.
    // Keeping a content-less group above them ensures REPLACE refinement never
    // hides the "Other" geometry at the coarse level or treats it as an LOD child.
    if (!infoVisitor.other_geometry_array.empty() && !infoVisitor.geometry_array.empty()) {
        osg_tree grouped_root;
        grouped_root.type = 0;
        grouped_root.file_name = file_name;
        osg_tree other_tile;
        other_tile.type = 2;
        other_tile.file_name = file_name;
        grouped_root.sub_nodes.push_back(std::move(root_tile));
        grouped_root.sub_nodes.push_back(std::move(other_tile));
        root_tile = std::move(grouped_root);
    }
    return osgb_utils::OsgbBuildStatus::Success;
}

struct MeshInfo
{
    string name;
    std::vector<double> min;
    std::vector<double> max;
};

template<class T>
void alignment_buffer(std::vector<T>& buf) {
    while (buf.size() % 8 != 0) {
        buf.push_back(0x00);
    }
}

template<class T>
void alignment_buffer_4(std::vector<T>& buf) {
    while (buf.size() % 4 != 0) {
        buf.push_back(0x00);
    }
}

tinygltf::Material make_color_material_osgb(double r, double g, double b) {
    tinygltf::Material material;
    material.name = "default";
    material.pbrMetallicRoughness.baseColorFactor = {r, g, b, 1.0};
    material.pbrMetallicRoughness.metallicFactor = 0.0;
    material.pbrMetallicRoughness.roughnessFactor = 1.0;
    return material;
}

struct OsgBuildState
{
    tinygltf::Buffer* buffer;
    tinygltf::Model* model;
    osg::Vec3f point_max;
    osg::Vec3f point_min;
    int draw_array_first;
    int draw_array_count;
};

void expand_bbox3d(osg::Vec3f& point_max, osg::Vec3f& point_min, osg::Vec3f point)
{
    point_max.x() = std::max(point.x(), point_max.x());
    point_min.x() = std::min(point.x(), point_min.x());
    point_max.y() = std::max(point.y(), point_max.y());
    point_min.y() = std::min(point.y(), point_min.y());
    point_max.z() = std::max(point.z(), point_max.z());
    point_min.z() = std::min(point.z(), point_min.z());
}

void expand_bbox2d(osg::Vec2f& point_max, osg::Vec2f& point_min, osg::Vec2f point)
{
    point_max.x() = std::max(point.x(), point_max.x());
    point_min.x() = std::min(point.x(), point_min.x());
    point_max.y() = std::max(point.y(), point_max.y());
    point_min.y() = std::min(point.y(), point_min.y());
}

template<class T> void
write_osg_indecis(T* drawElements, OsgBuildState* osgState, int componentType)
{
    unsigned max_index = 0;
    unsigned min_index = 1 << 30;
    unsigned buffer_start = osgState->buffer->data.size();

    unsigned IndNum = drawElements->getNumIndices();
    for (unsigned m = 0; m < IndNum; m++)
    {
        auto idx = drawElements->at(m);
        put_val(osgState->buffer->data, idx);
        if (idx > max_index) max_index = idx;
        if (idx < min_index) min_index = idx;
    }
    alignment_buffer(osgState->buffer->data);

    tinygltf::Accessor acc;
    acc.bufferView = osgState->model->bufferViews.size();
    acc.type = TINYGLTF_TYPE_SCALAR;
    acc.componentType = componentType;
    acc.count = IndNum;
    acc.maxValues = { (double)max_index };
    acc.minValues = { (double)min_index };
    osgState->model->accessors.push_back(acc);

    tinygltf::BufferView bfv;
    bfv.buffer = 0;
    bfv.target = TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER;
    bfv.byteOffset = buffer_start;
    bfv.byteLength = osgState->buffer->data.size() - buffer_start;
    osgState->model->bufferViews.push_back(bfv);
}

// Selects the smallest glTF component type that can hold the given max index.
// Returns UNSIGNED_BYTE, UNSIGNED_SHORT, or UNSIGNED_INT based on max_index.
int pick_index_component_type(uint32_t max_index) {
  if (max_index <= std::numeric_limits<uint8_t>::max()) {
    return TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE;
  }
  if (max_index <= std::numeric_limits<uint16_t>::max()) {
    return TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT;
  }
  return TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT;
}

// Writes a vector of indices to the glTF buffer and creates corresponding
// accessor and buffer view. Selects the smallest component type that fits the
// index range. For Draco-compressed meshes, creates a placeholder accessor.
// Returns the accessor index in the model, or -1 if indices is empty.
int write_index_vector(const std::vector<uint32_t>& indices, OsgBuildState* osgState,
                       DracoState* dracoState) {
  if (indices.empty()) {
    return -1;
  }

  uint32_t max_index = 0;
  uint32_t min_index = std::numeric_limits<uint32_t>::max();
  for (auto idx : indices) {
    max_index = std::max(max_index, idx);
    min_index = std::min(min_index, idx);
  }

  const int componentType = pick_index_component_type(max_index);
  if (dracoState && dracoState->compressed) {
    tinygltf::Accessor acc;
    acc.bufferView = -1;
    acc.type = TINYGLTF_TYPE_SCALAR;
    acc.componentType = componentType;
    acc.count = indices.size();
    acc.maxValues = {(double)max_index};
    acc.minValues = {(double)min_index};
    int accIdx = (int)osgState->model->accessors.size();
    osgState->model->accessors.push_back(acc);
    return accIdx;
  }

  unsigned buffer_start = osgState->buffer->data.size();
  switch (componentType) {
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE:
      for (auto idx : indices) {
        put_val(osgState->buffer->data, static_cast<uint8_t>(idx));
      }
      break;
    case TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT:
      for (auto idx : indices) {
        put_val(osgState->buffer->data, static_cast<uint16_t>(idx));
      }
      break;
    default:
      for (auto idx : indices) {
        put_val(osgState->buffer->data, static_cast<uint32_t>(idx));
      }
      break;
  }
  alignment_buffer(osgState->buffer->data);

  tinygltf::Accessor acc;
  acc.bufferView = osgState->model->bufferViews.size();
  acc.type = TINYGLTF_TYPE_SCALAR;
  acc.componentType = componentType;
  acc.count = indices.size();
  acc.maxValues = {(double)max_index};
  acc.minValues = {(double)min_index};
  int accIdx = (int)osgState->model->accessors.size();
  osgState->model->accessors.push_back(acc);

  tinygltf::BufferView bfv;
  bfv.buffer = 0;
  bfv.target = TINYGLTF_TARGET_ELEMENT_ARRAY_BUFFER;
  bfv.byteOffset = buffer_start;
  bfv.byteLength = osgState->buffer->data.size() - buffer_start;
  osgState->model->bufferViews.push_back(bfv);

  return accIdx;
}

// Converts GL_QUADS or GL_QUAD_STRIP index sequences to triangle indices.
// GL_QUADS: every 4 indices form a quad, split into 2 triangles.
// GL_QUAD_STRIP: pairs of indices form quads in strip order, split into 2 triangles per quad.
// Returns true if triangulation succeeded and filled 'out', false otherwise.
bool triangulate_quad_like(const std::vector<uint32_t>& indices, GLenum mode,
                           std::vector<uint32_t>& out) {
  out.clear();

  if (mode == GL_QUADS) {
    if (indices.size() < 4) {
      return false;
    }
    if (indices.size() % 4 != 0) {
      LOG_E("GL_QUADS index count (%zu) is not divisible by 4, trailing vertices will be ignored",
            indices.size());
    }
    size_t quad_count = indices.size() / 4;
    out.reserve(quad_count * 6);
    for (size_t q = 0; q < quad_count; ++q) {
      size_t base = q * 4;
      out.push_back(indices[base]);
      out.push_back(indices[base + 1]);
      out.push_back(indices[base + 2]);
      out.push_back(indices[base]);
      out.push_back(indices[base + 2]);
      out.push_back(indices[base + 3]);
    }
    return !out.empty();
  }

  if (mode == GL_QUAD_STRIP) {
    if (indices.size() < 4) {
      return false;
    }
    if (indices.size() % 2 != 0) {
      LOG_E("GL_QUAD_STRIP index count (%zu) is not even, trailing vertex will be ignored",
            indices.size());
    }
    size_t pair_count = indices.size() / 2;
    if (pair_count < 2) {
      return false;
    }
    out.reserve((pair_count - 1) * 6);
    for (size_t i = 0; i + 1 < pair_count; ++i) {
      size_t base = i * 2;
      if (base + 3 >= indices.size()) {
        break;
      }
      uint32_t a = indices[base];
      uint32_t b = indices[base + 1];
      uint32_t c = indices[base + 2];
      uint32_t d = indices[base + 3];
      out.push_back(a);
      out.push_back(b);
      out.push_back(c);
      out.push_back(b);
      out.push_back(d);
      out.push_back(c);
    }
    return !out.empty();
  }

  return false;
}

void
write_vec3_array(osg::Vec3Array* v3f, OsgBuildState* osgState, osg::Vec3f& point_max, osg::Vec3f& point_min, bool isNormal = false)
{
    int vec_start = 0;
    int vec_end   = v3f->size();
    if (osgState->draw_array_first >= 0)
    {
        vec_start = osgState->draw_array_first;
        vec_end   = osgState->draw_array_count + vec_start;
    }
    unsigned buffer_start = osgState->buffer->data.size();
    for (int vidx = vec_start; vidx < vec_end; vidx++)
    {
        osg::Vec3f point = v3f->at(vidx);
        // Per glTF spec: Normal vectors must be unit length
        // Fix zero-length normals by replacing with (0, 0, 1)
        if (isNormal) {
            float len = point.length();
            if (len < 0.0001f) {
                point.set(0.0f, 0.0f, 1.0f);
            } else if (std::abs(len - 1.0f) > 0.0001f) {
                // Normalize if not already unit length
                point.normalize();
            }
        }
        put_val(osgState->buffer->data, point.x());
        put_val(osgState->buffer->data, point.y());
        put_val(osgState->buffer->data, point.z());
        expand_bbox3d(point_max, point_min, point);
    }
    alignment_buffer(osgState->buffer->data);

    tinygltf::Accessor acc;
    acc.bufferView = osgState->model->bufferViews.size();
    acc.count = vec_end - vec_start;
    acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    acc.type = TINYGLTF_TYPE_VEC3;
    acc.maxValues = {point_max.x(), point_max.y(), point_max.z()};
    acc.minValues = {point_min.x(), point_min.y(), point_min.z()};
    osgState->model->accessors.push_back(acc);

    tinygltf::BufferView bfv;
    bfv.buffer = 0;
    bfv.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bfv.byteOffset = buffer_start;
    bfv.byteLength = osgState->buffer->data.size() - buffer_start;
    osgState->model->bufferViews.push_back(bfv);
}

void
write_vec2_array(osg::Vec2Array* v2f, OsgBuildState* osgState)
{
    int vec_start = 0;
    int vec_end   = v2f->size();
    if (osgState->draw_array_first >= 0)
    {
        vec_start = osgState->draw_array_first;
        vec_end   = osgState->draw_array_count + vec_start;
    }
    osg::Vec2f point_max(-1e38, -1e38);
    osg::Vec2f point_min(1e38, 1e38);
    unsigned buffer_start = osgState->buffer->data.size();
    for (int vidx = vec_start; vidx < vec_end; vidx++)
    {
        osg::Vec2f point = v2f->at(vidx);
        put_val(osgState->buffer->data, point.x());
        put_val(osgState->buffer->data, point.y());
        expand_bbox2d(point_max, point_min, point);
    }
    alignment_buffer(osgState->buffer->data);

    tinygltf::Accessor acc;
    acc.bufferView = osgState->model->bufferViews.size();
    acc.count = vec_end - vec_start;
    acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
    acc.type = TINYGLTF_TYPE_VEC2;
    acc.maxValues = {point_max.x(), point_max.y()};
    acc.minValues = {point_min.x(), point_min.y()};
    osgState->model->accessors.push_back(acc);

    tinygltf::BufferView bfv;
    bfv.buffer = 0;
    bfv.target = TINYGLTF_TARGET_ARRAY_BUFFER;
    bfv.byteOffset = buffer_start;
    bfv.byteLength = osgState->buffer->data.size() - buffer_start;
    osgState->model->bufferViews.push_back(bfv);
}

struct PrimitiveState
{
    int vertexAccessor;
    int normalAccessor;
    int textcdAccessor;
};

bool write_element_array_primitive(osg::Geometry* g, osg::PrimitiveSet* ps,
                                   OsgBuildState* osgState, PrimitiveState* pmtState,
                                   DracoState* dracoState) {
  tinygltf::Primitive primits;
  primits.indices = osgState->model->accessors.size();
  // reset draw_array state
  osgState->draw_array_first = -1;
  const GLenum gl_mode = ps->getMode();
  const bool needs_quad_triangulation = (gl_mode == GL_QUADS || gl_mode == GL_QUAD_STRIP);
  std::vector<uint32_t> triangulated_indices;

  auto collect_and_triangulate = [&](auto* drawElements) {
    std::vector<uint32_t> source;
    source.reserve(drawElements->getNumIndices());
    for (unsigned m = 0; m < drawElements->getNumIndices(); ++m) {
      source.push_back(drawElements->at(m));
    }
    return triangulate_quad_like(source, gl_mode, triangulated_indices);
  };

  auto write_triangulated = [&](auto* drawElements, int componentType) {
    if (!needs_quad_triangulation) {
      if (dracoState && dracoState->compressed) {
        tinygltf::Accessor acc;
        acc.bufferView = -1;
        acc.type = TINYGLTF_TYPE_SCALAR;
        acc.componentType = componentType;
        acc.count = drawElements->getNumIndices();
        int accIdx = (int)osgState->model->accessors.size();
        osgState->model->accessors.push_back(acc);
        primits.indices = accIdx;
      } else {
        write_osg_indecis(drawElements, osgState, componentType);
      }
      return;
    }

    if (collect_and_triangulate(drawElements)) {
      primits.indices = write_index_vector(triangulated_indices, osgState, dracoState);
    } else {
      primits.indices = -1;
    }
  };
  osg::PrimitiveSet::Type t = ps->getType();
  switch (t) {
    case (osg::PrimitiveSet::DrawElementsUBytePrimitiveType): {
      const osg::DrawElementsUByte* drawElements =
          static_cast<const osg::DrawElementsUByte*>(ps);
      write_triangulated(drawElements, TINYGLTF_COMPONENT_TYPE_UNSIGNED_BYTE);
      break;
    }
    case (osg::PrimitiveSet::DrawElementsUShortPrimitiveType): {
      const osg::DrawElementsUShort* drawElements =
          static_cast<const osg::DrawElementsUShort*>(ps);
      write_triangulated(drawElements, TINYGLTF_COMPONENT_TYPE_UNSIGNED_SHORT);
      break;
    }
    case (osg::PrimitiveSet::DrawElementsUIntPrimitiveType): {
      const osg::DrawElementsUInt* drawElements =
          static_cast<const osg::DrawElementsUInt*>(ps);
      write_triangulated(drawElements, TINYGLTF_COMPONENT_TYPE_UNSIGNED_INT);
      break;
    }
    case osg::PrimitiveSet::DrawArraysPrimitiveType: {
      primits.indices = -1;
      osg::DrawArrays* da = dynamic_cast<osg::DrawArrays*>(ps);
      osgState->draw_array_first = da->getFirst();
      osgState->draw_array_count = da->getCount();
      if (needs_quad_triangulation && da->getCount() > 0) {
        std::vector<uint32_t> source;
        source.reserve(da->getCount());
        for (int i = 0; i < da->getCount(); ++i) {
          source.push_back(i);
        }
        if (triangulate_quad_like(source, gl_mode, triangulated_indices)) {
          primits.indices = write_index_vector(triangulated_indices, osgState, dracoState);
        }
      }
      break;
    }
    default: {
      LOG_E("unsupport osg::PrimitiveSet::Type [%d]", t);
      return false;
    }
  }
  // vertex: full vertex and part indecis
  if (pmtState->vertexAccessor > -1 && osgState->draw_array_first == -1) {
    primits.attributes["POSITION"] = pmtState->vertexAccessor;
  } else {
    osg::Vec3Array* vertexArr = (osg::Vec3Array*)g->getVertexArray();
    if (dracoState && dracoState->compressed) {
      // Create a placeholder accessor (no bufferView) with correct count/type
      tinygltf::Accessor acc;
      acc.bufferView = -1;
      acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
      acc.count = (osgState->draw_array_first >= 0) ? osgState->draw_array_count : (int)vertexArr->size();
      acc.type = TINYGLTF_TYPE_VEC3;
      // Compute min/max for bbox
      osg::Vec3f point_max(-1e38, -1e38, -1e38);
      osg::Vec3f point_min(1e38, 1e38, 1e38);
      int vec_start = (osgState->draw_array_first >= 0) ? osgState->draw_array_first : 0;
      int vec_end = (osgState->draw_array_first >= 0) ? (osgState->draw_array_count + vec_start) : (int)vertexArr->size();
      for (int vidx = vec_start; vidx < vec_end; vidx++) {
        osg::Vec3f point = vertexArr->at(vidx);
        expand_bbox3d(point_max, point_min, point);
      }
      acc.minValues = {point_min.x(), point_min.y(), point_min.z()};
      acc.maxValues = {point_max.x(), point_max.y(), point_max.z()};
      int accIdx = (int)osgState->model->accessors.size();
      osgState->model->accessors.push_back(acc);
      primits.attributes["POSITION"] = accIdx;
      if (pmtState->vertexAccessor == -1 && osgState->draw_array_first == -1) {
        pmtState->vertexAccessor = accIdx;
      }
      if (point_min.x() <= point_max.x() && point_min.y() <= point_max.y() &&
          point_min.z() <= point_max.z()) {
        expand_bbox3d(osgState->point_max, osgState->point_min, point_max);
        expand_bbox3d(osgState->point_max, osgState->point_min, point_min);
      }
    } else {
      osg::Vec3f point_max(-1e38, -1e38, -1e38);
      osg::Vec3f point_min(1e38, 1e38, 1e38);
      primits.attributes["POSITION"] = osgState->model->accessors.size();
      if (pmtState->vertexAccessor == -1 && osgState->draw_array_first == -1) {
        pmtState->vertexAccessor = osgState->model->accessors.size();
      }
      write_vec3_array(vertexArr, osgState, point_max, point_min);
      if (point_min.x() <= point_max.x() && point_min.y() <= point_max.y() &&
          point_min.z() <= point_max.z()) {
        expand_bbox3d(osgState->point_max, osgState->point_min, point_max);
        expand_bbox3d(osgState->point_max, osgState->point_min, point_min);
      }
    }
  }
  // normal
  osg::Vec3Array* normalArr = dynamic_cast<osg::Vec3Array*>(g->getNormalArray());
  if (normalArr && normalArr->size() == g->getVertexArray()->getNumElements()) {
    if (pmtState->normalAccessor > -1 && osgState->draw_array_first == -1) {
      primits.attributes["NORMAL"] = pmtState->normalAccessor;
    } else {
      if (dracoState && dracoState->compressed) {
        tinygltf::Accessor acc;
        acc.bufferView = -1;
        acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
        acc.count = (osgState->draw_array_first >= 0) ? osgState->draw_array_count : (int)normalArr->size();
        acc.type = TINYGLTF_TYPE_VEC3;
        int accIdx = (int)osgState->model->accessors.size();
        osgState->model->accessors.push_back(acc);
        primits.attributes["NORMAL"] = accIdx;
        if (pmtState->normalAccessor == -1 && osgState->draw_array_first == -1) {
          pmtState->normalAccessor = accIdx;
        }
      } else {
        osg::Vec3f point_max(-1e38, -1e38, -1e38);
        osg::Vec3f point_min(1e38, 1e38, 1e38);
        primits.attributes["NORMAL"] = osgState->model->accessors.size();
        if (pmtState->normalAccessor == -1 && osgState->draw_array_first == -1) {
          pmtState->normalAccessor = osgState->model->accessors.size();
        }
        write_vec3_array(normalArr, osgState, point_max, point_min, true);
      }
    }
  } else if (g->getNormalArray()) {
    LOG_W("Skipping mismatched or unsupported normal array");
  }
  // textcoord
  osg::Vec2Array* texArr = dynamic_cast<osg::Vec2Array*>(g->getTexCoordArray(0));
  if (texArr && texArr->size() == g->getVertexArray()->getNumElements()) {
    if (pmtState->textcdAccessor > -1 && osgState->draw_array_first == -1) {
      primits.attributes["TEXCOORD_0"] = pmtState->textcdAccessor;
    } else {
      if (dracoState && dracoState->compressed) {
        tinygltf::Accessor acc;
        acc.bufferView = -1;
        acc.componentType = TINYGLTF_COMPONENT_TYPE_FLOAT;
        acc.count = (osgState->draw_array_first >= 0) ? osgState->draw_array_count : (int)texArr->size();
        acc.type = TINYGLTF_TYPE_VEC2;
        int accIdx = (int)osgState->model->accessors.size();
        osgState->model->accessors.push_back(acc);
        primits.attributes["TEXCOORD_0"] = accIdx;
        if (pmtState->textcdAccessor == -1 && osgState->draw_array_first == -1) {
          pmtState->textcdAccessor = accIdx;
        }
      } else {
        primits.attributes["TEXCOORD_0"] = osgState->model->accessors.size();
        if (pmtState->textcdAccessor == -1 && osgState->draw_array_first == -1) {
          pmtState->textcdAccessor = osgState->model->accessors.size();
        }
        write_vec2_array(texArr, osgState);
      }
    }
  } else if (g->getTexCoordArray(0)) {
    LOG_W("Skipping mismatched or unsupported texture-coordinate array");
  }
  // material
  primits.material = -1;

  switch (ps->getMode()) {
    case GL_POINTS:
      primits.mode = TINYGLTF_MODE_POINTS;
      break;
    case GL_LINES:
      primits.mode = TINYGLTF_MODE_LINE;
      break;
    case GL_LINE_LOOP:
      primits.mode = TINYGLTF_MODE_LINE_LOOP;
      break;
    case GL_LINE_STRIP:
      primits.mode = TINYGLTF_MODE_LINE_STRIP;
      break;
    case GL_TRIANGLES:
      primits.mode = TINYGLTF_MODE_TRIANGLES;
      break;
    case GL_TRIANGLE_STRIP:
      primits.mode = TINYGLTF_MODE_TRIANGLE_STRIP;
      break;
    case GL_TRIANGLE_FAN:
      primits.mode = TINYGLTF_MODE_TRIANGLE_FAN;
      break;
    case GL_QUADS:
      primits.mode = TINYGLTF_MODE_TRIANGLES;
      break;
    case GL_QUAD_STRIP:
      primits.mode = TINYGLTF_MODE_TRIANGLES;
      break;
    default:
      LOG_E("Unsupport Primitive Mode: %d", (int)ps->getMode());
      return false;
  }
  osgState->model->meshes.back().primitives.push_back(primits);
  if (dracoState && dracoState->compressed) {
    tinygltf::Primitive& backPrim = osgState->model->meshes.back().primitives.back();
    tinygltf::Value::Object dracoExt;
    dracoExt["bufferView"] = tinygltf::Value(dracoState->bufferView);
    tinygltf::Value::Object dracoAttribs;
    if (dracoState->posId != -1) dracoAttribs["POSITION"] = tinygltf::Value(dracoState->posId);
    if (dracoState->normId != -1) dracoAttribs["NORMAL"] = tinygltf::Value(dracoState->normId);
    if (dracoState->texId != -1) dracoAttribs["TEXCOORD_0"] = tinygltf::Value(dracoState->texId);
    if (dracoState->batchId != -1) dracoAttribs["_BATCHID"] = tinygltf::Value(dracoState->batchId);
    dracoExt["attributes"] = tinygltf::Value(dracoAttribs);
    backPrim.extensions["KHR_draco_mesh_compression"] = tinygltf::Value(dracoExt);
  }
  return true;
}

bool write_osgGeometry(osg::Geometry* g, OsgBuildState* osgState,
                       bool enable_simplify, bool enable_draco,
                       bool& draco_compressed)
{
    draco_compressed = false;
    if (enable_simplify) {
        try {
            const SimplificationParams simplication_params = { .enable_simplification = true };
            // simplify_mesh_geometry() is transactional: it prepares and
            // validates replacements for every primitive before touching the
            // OSG object.  A false result therefore means the original geometry
            // is already intact and no incomplete array-only rollback is needed.
            if (!::simplify_mesh_geometry(g, simplication_params)) {
                LOG_W("Mesh simplification skipped: unsupported or invalid triangle data");
            }
        } catch (const std::exception& error) {
            // Allocation failures and other C++ exceptions are non-fatal for
            // conversion.  The transactional simplifier has not partially
            // replaced primitive sets when an exception escapes.
            LOG_W("Mesh simplification failed: %s", error.what());
        } catch (...) {
            LOG_W("Mesh simplification failed with an unknown error");
        }
    }
    // Apply Draco compression if enabled
    DracoState dracoState = {false, -1, -1, -1, -1, -1};
    if (enable_draco) {
        std::vector<unsigned char> compressed_data;
        size_t compressed_size = 0;
        const DracoCompressionParams draco_params = { .enable_compression = true };
        int dracoPosId = -1, dracoNormId = -1, dracoTexId = -1, dracoBatchId = -1;
        bool ok = ::compress_mesh_geometry(g, draco_params, compressed_data, compressed_size,
                                         &dracoPosId, &dracoNormId, &dracoTexId, &dracoBatchId, nullptr);
        if (ok && compressed_size > 0) {
            unsigned bufOffset = osgState->buffer->data.size();
            alignment_buffer(osgState->buffer->data);
            bufOffset = osgState->buffer->data.size();
            osgState->buffer->data.resize(bufOffset + compressed_size);
            std::memcpy(osgState->buffer->data.data() + bufOffset, compressed_data.data(), compressed_size);
            tinygltf::BufferView bv;
            bv.buffer = 0;
            bv.byteOffset = bufOffset;
            bv.byteLength = compressed_size;
            int bvIdx = (int)osgState->model->bufferViews.size();
            osgState->model->bufferViews.push_back(bv);
            dracoState.compressed = true;
            dracoState.bufferView = bvIdx;
            dracoState.posId = dracoPosId;
            dracoState.normId = dracoNormId;
            dracoState.texId = dracoTexId;
            dracoState.batchId = dracoBatchId;
            draco_compressed = true;
        }
  }

  PrimitiveState pmtState = {-1, -1, -1};
  for (unsigned int k = 0; k < g->getNumPrimitiveSets(); k++) {
    osg::PrimitiveSet* ps = g->getPrimitiveSet(k);
    if (!write_element_array_primitive(g, ps, osgState, &pmtState, &dracoState)) {
        return false;
    }
  }
  return true;
}

bool osgb2glb_buf(std::string path, std::string& glb_buff, MeshInfo& mesh_info, int node_type, bool enable_texture_compress = false, bool enable_meshopt = false, bool enable_draco = false, bool enable_unlit = true) {
    vector<string> fileNames = { path };
    std::string parent_path = get_parent(path);

    // Log OSG plugin information on first call
    static std::once_flag plugin_log_once;
    std::call_once(plugin_log_once, []() {
        log_osg_plugin_info();
    });

    osg::ref_ptr<osg::Node> root = osgDB::readNodeFiles(fileNames);
    if (!root.valid()) {
        return false;
    }
    InfoVisitor infoVisitor(parent_path, node_type == -1);
    root->accept(infoVisitor);
    const auto visitor_status = osgb_utils::StatusFromCoordinateVisitor(
        infoVisitor.coordinate_conversion_failed);
    if (osgb_utils::ShouldAbortConversion(visitor_status)) {
        LOG_E("Coordinate conversion failed while building GLB for %s", path.c_str());
        return false;
    }
    if (node_type == 2 || infoVisitor.geometry_array.empty()) {
        infoVisitor.geometry_array = infoVisitor.other_geometry_array;
        infoVisitor.texture_array = infoVisitor.other_texture_array;
    }
    if (infoVisitor.geometry_array.empty())
        return false;

    osgUtil::SmoothingVisitor sv;
    root->accept(sv);

    tinygltf::TinyGLTF gltf;
    tinygltf::Model model;
    tinygltf::Buffer buffer;

    osg::Vec3f point_max, point_min;
    OsgBuildState osgState = {
        &buffer, &model, osg::Vec3f(-1e38,-1e38,-1e38), osg::Vec3f(1e38,1e38,1e38), -1, -1
    };
    // mesh
    model.meshes.resize(1);
    int primitive_idx = 0;
    bool has_draco_mesh = false;
    for (auto g : infoVisitor.geometry_array)
    {
        if (!g->getVertexArray() || g->getVertexArray()->getDataSize() == 0)
            continue;

        bool geometry_draco_compressed = false;
        if (!write_osgGeometry(g, &osgState, enable_meshopt, enable_draco,
                               geometry_draco_compressed)) {
            return false;
        }
        has_draco_mesh = has_draco_mesh || geometry_draco_compressed;
        // update primitive material index
        if (infoVisitor.texture_array.size())
        {
            // Check if geometry still has valid primitive sets after simplification
            if (g->getNumPrimitiveSets() > 0) {
                for (unsigned int k = 0; k < g->getNumPrimitiveSets(); k++)
                {
                    auto tex = infoVisitor.texture_map[g];
                    // if hava texture
                    if (tex)
                    {
                        for (auto texture : infoVisitor.texture_array)
                        {
                            model.meshes[0].primitives[primitive_idx].material++;
                            if (tex == texture)
                                break;
                        }
                    }
                    primitive_idx++;
                }
            }
        }
    }
    // empty geometry or empty vertex-array
    if (model.meshes[0].primitives.empty())
        return false;

    mesh_info.min = {
        osgState.point_min.x(),
        osgState.point_min.y(),
        osgState.point_min.z()
    };
    mesh_info.max = {
        osgState.point_max.x(),
        osgState.point_max.y(),
        osgState.point_max.z()
    };
    // Record the actual format produced for each image.  A compression request
    // may legitimately fall back to PNG/JPEG, so the request flag alone must
    // never drive KHR_texture_basisu metadata.
    std::vector<bool> image_is_ktx2;
    // image
    {
        for (auto tex : infoVisitor.texture_array)
        {
            unsigned buffer_start = buffer.data.size();

            // Process texture using our mesh processor
            std::vector<unsigned char> image_data;
            std::string mime_type;
            if (!::process_texture(tex, image_data, mime_type, enable_texture_compress)) {
                // Silently inserting a white placeholder hides corrupt or
                // unsupported input and shifts texture/image indices.  Fail the
                // tile conversion instead so the caller can report the source.
                LOG_E("Failed to encode an OSGB texture");
                return false;
            }

            buffer.data.insert(buffer.data.end(), image_data.begin(), image_data.end());

            tinygltf::Image image;
            image.mimeType = mime_type;
            image.bufferView = model.bufferViews.size();
            model.images.push_back(image);
            image_is_ktx2.push_back(mime_type == "image/ktx2");

            tinygltf::BufferView bfv;
            bfv.buffer = 0;
            bfv.byteOffset = buffer_start;
            // Padding belongs between buffer views, not inside the encoded
            // image's byteLength; image decoders must receive exact file bytes.
            bfv.byteLength = image_data.size();
            model.bufferViews.push_back(bfv);
            alignment_buffer(buffer.data);
        }
    }
    // node
    {
        tinygltf::Node node;
        node.mesh = 0;
        model.nodes.push_back(node);
    }
    // scene
    {
        tinygltf::Scene sence;
        sence.nodes.push_back(0);
        model.scenes = { sence };
        model.defaultScene = 0;
    }
    // sample
    {
        tinygltf::Sampler sample;
        sample.magFilter = TINYGLTF_TEXTURE_FILTER_LINEAR;
        sample.minFilter = TINYGLTF_TEXTURE_FILTER_NEAREST_MIPMAP_LINEAR;
        sample.wrapS = TINYGLTF_TEXTURE_WRAP_REPEAT;
        sample.wrapT = TINYGLTF_TEXTURE_WRAP_REPEAT;
        model.samplers = { sample };
    }
    // use KHR_materials_unlit
    if (enable_unlit) {
        model.extensionsRequired.push_back("KHR_materials_unlit");
        model.extensionsUsed.push_back("KHR_materials_unlit");
    }

    const bool has_ktx2_images = std::any_of(
        image_is_ktx2.begin(), image_is_ktx2.end(), [](bool value) { return value; });
    // Declare BasisU only when at least one image really is KTX2.  This keeps a
    // JPEG/PNG fallback valid even when --enable-texture-compress was requested.
    if (has_ktx2_images) {
        model.extensionsRequired.push_back("KHR_texture_basisu");
        model.extensionsUsed.push_back("KHR_texture_basisu");
    }

    // Add Draco extension if compression is enabled
    if (has_draco_mesh) {
        model.extensionsRequired.push_back("KHR_draco_mesh_compression");
        model.extensionsUsed.push_back("KHR_draco_mesh_compression");
    }

    for (int i = 0 ; i < infoVisitor.texture_array.size(); i++)
    {
        tinygltf::Material mat = make_color_material_osgb(1.0, 1.0, 1.0);
        if (enable_unlit) {
            mat.extensions["KHR_materials_unlit"] = tinygltf::Value(tinygltf::Value::Object());
        }
        mat.pbrMetallicRoughness.baseColorTexture.index = i;
        model.materials.push_back(mat);
    }

    // finish buffer
    model.buffers.push_back(std::move(buffer));
    // texture
    {
        int texture_index = 0;
        for (auto tex : infoVisitor.texture_array)
        {
            tinygltf::Texture texture;
            texture.sampler = 0;

            // Choose the texture representation per encoded image.  Mixed KTX2
            // and PNG/JPEG output is valid and can occur after a recoverable
            // Basis compression failure.
            if (image_is_ktx2.at(texture_index)) {
                tinygltf::Value::Object basisu_ext;
                basisu_ext["source"] = tinygltf::Value(texture_index);
                texture.extensions["KHR_texture_basisu"] = tinygltf::Value(basisu_ext);
            } else {
                texture.source = texture_index;
            }

            texture_index++;
            model.textures.push_back(texture);
        }
    }
    model.asset.version = "2.0";
    model.asset.generator = "fanvanzh";

    // A material that samples a base-color texture requires the corresponding
    // TEXCOORD_n attribute on every primitive using it. Invalid OSG UV arrays
    // are intentionally omitted above, so fail this tile instead of emitting a
    // textured material that cannot be sampled legally.
    if (!osgb_utils::HasValidTexturedPrimitiveBindings(model)) {
        LOG_E("Textured material is missing its required texture coordinates");
        return false;
    }

    std::ostringstream ss;
    bool res = gltf.WriteGltfSceneToStream(&model, ss, false, true);
    if (!res) {
        return false;
    }
    glb_buff = ss.str();
    return osgb_utils::IsValidGlb(glb_buff);
}

bool osgb2b3dm_buf(std::string path, std::string& b3dm_buf, TileBox& tile_box, int node_type, bool enable_texture_compress = false, bool enable_meshopt = false, bool enable_draco = false, bool enable_unlit = true)
{
    std::string glb_buf;
    MeshInfo minfo;
    if (!osgb2glb_buf(path, glb_buf, minfo, node_type, enable_texture_compress,
                      enable_meshopt, enable_draco, enable_unlit)) {
        return false;
    }
    tile_box.max = minfo.max;
    tile_box.min = minfo.min;
    return osgb_utils::BuildB3dmFromGlb(glb_buf, b3dm_buf);
}

std::vector<double> convert_bbox(TileBox tile) {
    double center_mx = (tile.max[0] + tile.min[0]) / 2;
    double center_my = (tile.max[1] + tile.min[1]) / 2;
    double center_mz = (tile.max[2] + tile.min[2]) / 2;
    double x_meter = (tile.max[0] - tile.min[0]) * 1;
    double y_meter = (tile.max[1] - tile.min[1]) * 1;
    double z_meter = (tile.max[2] - tile.min[2]) * 1;
    if (x_meter < 0.01) { x_meter = 0.01; }
    if (y_meter < 0.01) { y_meter = 0.01; }
    if (z_meter < 0.01) { z_meter = 0.01; }
    std::vector<double> v = {
        center_mx,center_my,center_mz,
        x_meter/2, 0, 0,
        0, y_meter/2, 0,
        0, 0, z_meter/2
    };
    return v;
}

enum class TileJobResult {
    Success,
    Pruned,
    Failed,
};

TileJobResult do_tile_job(osg_tree& tree, const std::string& out_path, int max_lvl,
                          std::uint64_t& local_sequence,
                          bool enable_texture_compress = false,
                          bool enable_meshopt = false,
                          bool enable_draco = false,
                          bool enable_unlit = true) {
    if (tree.file_name.empty()) {
        return TileJobResult::Failed;
    }
    const int lvl = get_lvl_num(tree.file_name);
    if (lvl >= 0 && lvl > max_lvl) {
        // The caller removes pruned nodes from the hierarchy, preventing an
        // empty b3dm_name from becoming content.uri="./" in tileset JSON.
        return TileJobResult::Pruned;
    }

    if (tree.type > 0) {
        std::string b3dm_buf;
        if (!osgb2b3dm_buf(tree.file_name, b3dm_buf, tree.bbox, tree.type,
                           enable_texture_compress, enable_meshopt,
                           enable_draco, enable_unlit) || b3dm_buf.empty()) {
            LOG_E("Failed to build B3DM for %s", tree.file_name.c_str());
            return TileJobResult::Failed;
        }

        // The counter belongs to this one output directory and follows the
        // deterministic depth-first tree order. Parallel conversion of sibling
        // directories therefore cannot affect names in this tileset.
        tree.b3dm_name = osgb_utils::MakeStableB3dmName(
            tree.file_name, tree.type, local_sequence++);
        const std::filesystem::path out_file =
            std::filesystem::path(out_path) / tree.b3dm_name;
        if (!write_file(out_file.string().c_str(), b3dm_buf.data(), b3dm_buf.size())) {
            LOG_E("Failed to write B3DM file: %s", out_file.string().c_str());
            tree.b3dm_name.clear();
            return TileJobResult::Failed;
        }
    }

    std::vector<osg_tree> retained_children;
    retained_children.reserve(tree.sub_nodes.size());
    for (auto& child : tree.sub_nodes) {
        const TileJobResult child_result = do_tile_job(
            child, out_path, max_lvl, local_sequence,
            enable_texture_compress, enable_meshopt, enable_draco, enable_unlit);
        if (child_result == TileJobResult::Failed) {
            return TileJobResult::Failed;
        }
        if (child_result == TileJobResult::Success) {
            retained_children.push_back(std::move(child));
        }
    }
    tree.sub_nodes = std::move(retained_children);

    // A content-less group with no retained children would serialize as an
    // unusable empty tile; allow its parent to prune it too.
    if (tree.type == 0 && tree.sub_nodes.empty()) {
        return TileJobResult::Pruned;
    }
    return TileJobResult::Success;
}

void expend_box(TileBox& box, TileBox& box_new) {
    if (box_new.max.empty() || box_new.min.empty()) {
        return;
    }
    if (box.max.empty()) {
        box.max = box_new.max;
    }
    if (box.min.empty()) {
        box.min = box_new.min;
    }
    for (int i = 0; i < 3; i++) {
        if (box.min[i] > box_new.min[i])
            box.min[i] = box_new.min[i];
        if (box.max[i] < box_new.max[i])
            box.max[i] = box_new.max[i];
    }
}

TileBox extend_tile_box(osg_tree& tree) {
    TileBox box = tree.bbox;
    for (auto& i : tree.sub_nodes) {
        TileBox sub_tile = extend_tile_box(i);
        expend_box(box, sub_tile);
    }
    tree.bbox = box;
    return box;
}

std::string get_boundingBox(TileBox bbox) {
    std::string box_str = "\"boundingVolume\":{";
    box_str += "\"box\":[";
    std::vector<double> v_box = convert_bbox(bbox);
    for (auto v: v_box) {
        box_str += std::to_string(v);
        box_str += ",";
    }
    box_str.pop_back();
    box_str += "]}";
    return box_str;
}

std::string get_boundingRegion(TileBox bbox, double x, double y) {
    std::string box_str = "\"boundingVolume\":{";
    box_str += "\"region\":[";
    std::vector<double> v_box(6);
    v_box[0] = meter_to_longti(bbox.min[0],y) + x;
    v_box[1] = meter_to_lati(bbox.min[1]) + y;
    v_box[2] = meter_to_longti(bbox.max[0], y) + x;
    v_box[3] = meter_to_lati(bbox.max[1]) + y;
    v_box[4] = bbox.min[2];
    v_box[5] = bbox.max[2];

    for (auto v : v_box) {
        box_str += std::to_string(v);
        box_str += ",";
    }
    box_str.pop_back();
    box_str += "]}";
    return box_str;
}

void calc_geometric_error(osg_tree& tree, double error_scale = 1.5) {
    // depth first
    for (auto& i : tree.sub_nodes) {
        calc_geometric_error(i, error_scale);
    }
    if (tree.sub_nodes.empty()) {
        tree.geometricError = get_geometric_error(tree.bbox);
    }
    else {
        double max_sub_geometric_error = 0.0;
        for (auto &sub_node : tree.sub_nodes) {
            max_sub_geometric_error = std::max(max_sub_geometric_error, sub_node.geometricError);
        }

        tree.geometricError = max_sub_geometric_error * error_scale;
    }
}

std::string
encode_tile_json(osg_tree& tree, double x, double y)
{
    if (tree.bbox.max.empty() || tree.bbox.min.empty())
        return "";

    char buf[512];
    sprintf(buf, "{ \"geometricError\":%.2f,", tree.geometricError);
    std::string tile = buf;
    // Per 3D Tiles spec: refine property must be set in root tiles
    tile += " \"refine\":\"REPLACE\",";
    TileBox bbox = tree.bbox;
    std::string tile_box = get_boundingBox(bbox);

    tile += tile_box;
    if (tree.type > 0) {
        if (tree.b3dm_name.empty()) {
            // A generated content tile must always point to a successfully
            // written B3DM. Treat an empty name as an internal consistency error.
            return "";
        }
        tile += ", \"content\":{ \"uri\":";
        // JSON serialization performs all required escaping for unusual source
        // file names instead of concatenating untrusted text between quotes.
        tile += nlohmann::json("./" + osgb_utils::PercentEncodeUriPathSegment(
                                      tree.b3dm_name)).dump();
        tile += "}";
    }
    // Only include children array if there are sub-nodes
    // Per 3D Tiles spec: Empty children arrays cause validation warnings
    if (!tree.sub_nodes.empty()) {
        tile += ",\"children\":[";
        for ( auto& i : tree.sub_nodes ){
            std::string node_json = encode_tile_json(i,x,y);
            if (!node_json.empty()) {
                tile += node_json;
                tile += ",";
            }
        }
        if (tile.back() == ',')
            tile.pop_back();
        tile += "]";
    }
    tile += "}";
    return tile;
}

/***/
extern "C" void*
osgb23dtile_path(const char* in_path, const char* out_path,
                    double *box, int* len, double x, double y,
                    int max_lvl,
                    bool enable_texture_compress = false, bool enable_meshopt = false, bool enable_draco = false, bool enable_unlit = true,
                    bool skip_missing = false,
                    double error_scale = 1.5)
{
    try {
        if (!in_path || !out_path || !box || !len ||
            !osgb_utils::IsValidErrorScale(error_scale)) {
            LOG_E("Invalid OSGB conversion arguments or error_scale");
            return NULL;
        }

        const std::string path = osg_string(in_path);
        osg_tree root;
        const auto tree_status = get_all_tree(path, skip_missing, root);
        if (tree_status != osgb_utils::OsgbBuildStatus::Success ||
            root.file_name.empty()) {
            LOG_E("Failed to build OSGB tree for [%s]", in_path);
            return NULL;
        }

        // A per-call counter makes names stable and removes all shared mutable
        // state from the Rayon-parallel FFI entry point.
        std::uint64_t local_sequence = 0;
        const TileJobResult job_result = do_tile_job(
            root, out_path, max_lvl, local_sequence,
            enable_texture_compress, enable_meshopt, enable_draco, enable_unlit);
        if (job_result != TileJobResult::Success) {
            LOG_E("OSGB tile generation failed or all nodes were pruned: %s", in_path);
            return NULL;
        }

        extend_tile_box(root);
        if (root.bbox.max.empty() || root.bbox.min.empty()) {
            LOG_E("[%s] bbox is empty!", in_path);
            return NULL;
        }
        calc_geometric_error(root, error_scale);
        const std::string json = encode_tile_json(root, x, y);
        if (json.empty() || json.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
            LOG_E("Failed to serialize tileset JSON for %s", in_path);
            return NULL;
        }

        root.bbox.extend(0.2);
        memcpy(box, root.bbox.max.data(), 3 * sizeof(double));
        memcpy(box + 3, root.bbox.min.data(), 3 * sizeof(double));
        void* str = malloc(json.length());
        if (!str && !json.empty()) {
            LOG_E("Failed to allocate tileset JSON buffer");
            return NULL;
        }
        memcpy(str, json.data(), json.length());
        *len = static_cast<int>(json.length());
        return str;
    } catch (const std::exception& error) {
        // Never allow a C++ exception to cross the extern "C" boundary into
        // Rust; doing so is undefined behavior and can abort the whole batch.
        LOG_E("OSGB conversion exception: %s", error.what());
        return NULL;
    } catch (...) {
        LOG_E("OSGB conversion failed with an unknown exception");
        return NULL;
    }
}

extern "C" bool
osgb2glb(const char* in, const char* out)
{
    MeshInfo minfo;
    std::string glb_buf;
    std::string path = osg_string(in);
    bool ret = osgb2glb_buf(path, glb_buf, minfo, -1);
    if (!ret)
    {
        LOG_E("convert to glb failed");
        return false;
    }

    ret = write_file(out, glb_buf.data(), (unsigned long)glb_buf.size());
    if (!ret)
    {
        LOG_E("write glb file failed");
        return false;
    }
    return true;
}

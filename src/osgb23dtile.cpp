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
#include <unordered_map>

// Add Basis Universal includes for KTX2 compression
#include <basisu/encoder/basisu_comp.h>
#include <basisu/transcoder/basisu_transcoder.h>

// Add Draco compression includes
#include "mesh_processor.h"
#include "gltf_validation.h"
#include "osgb_gltf_writer.h"
#include "compression_stats.h"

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

struct GlbBuildOptions {
    bool enable_texture_compress = false;
    bool enable_simplify = false;
    bool enable_draco = false;
    bool enable_unlit = true;
    bool write_y_up_root_transform = false;
};

struct LoadedOsgTile {
    // The root owns all raw geometry, texture and image pointers below. Keep
    // this ref_ptr alive until both candidates and the per-tile cache die.
    osg::ref_ptr<osg::Node> root;
    std::vector<osg::Geometry*> geometries;
    std::vector<osg::Texture*> textures;
    std::map<osg::Geometry*, osg::Texture*> texture_map;
};

std::uint64_t ToStatBytes(std::size_t value) noexcept {
    if constexpr (sizeof(std::size_t) > sizeof(std::uint64_t)) {
        if (value > std::numeric_limits<std::uint64_t>::max()) {
            return std::numeric_limits<std::uint64_t>::max();
        }
    }
    return static_cast<std::uint64_t>(value);
}

void AddStat(std::uint64_t& target, std::uint64_t value) noexcept {
    target = CompressionStatsC::SaturatingAdd(target, value);
}

using TextureCandidateCache =
    std::unordered_map<const osg::Image*, TextureCandidateSet>;

bool LoadOsgTile(const std::string& path, int node_type,
                 LoadedOsgTile& output) {
    output = LoadedOsgTile{};
    vector<string> fileNames = {path};
    const std::string parent_path = get_parent(path);

    // Plugin diagnostics and the OSGB read belong to the loading phase. Both
    // baseline and optimized serialization reuse this exact loaded scene.
    static std::once_flag plugin_log_once;
    std::call_once(plugin_log_once, []() {
        log_osg_plugin_info();
    });

    osg::ref_ptr<osg::Node> root = osgDB::readNodeFiles(fileNames);
    if (!root.valid()) {
        LOG_E("Failed to read OSGB file: %s", path.c_str());
        return false;
    }

    InfoVisitor infoVisitor(parent_path, node_type == -1);
    root->accept(infoVisitor);
    const auto visitor_status = osgb_utils::StatusFromCoordinateVisitor(
        infoVisitor.coordinate_conversion_failed);
    if (osgb_utils::ShouldAbortConversion(visitor_status)) {
        LOG_E("Coordinate conversion failed while loading GLB source %s",
              path.c_str());
        return false;
    }
    if (node_type == 2 || infoVisitor.geometry_array.empty()) {
        infoVisitor.geometry_array = infoVisitor.other_geometry_array;
        infoVisitor.texture_array = infoVisitor.other_texture_array;
    }
    if (infoVisitor.geometry_array.empty()) {
        LOG_E("No geometry found in OSGB file: %s (node_type=%d)", path.c_str(), node_type);
        return false;
    }

    // Smoothing can update geometry state, therefore it runs once before the
    // loaded arrays become immutable inputs to both candidate builds.
    osgUtil::SmoothingVisitor smoothing_visitor;
    root->accept(smoothing_visitor);

    output.root = std::move(root);
    output.geometries = std::move(infoVisitor.geometry_array);
    output.textures.assign(infoVisitor.texture_array.begin(),
                           infoVisitor.texture_array.end());
    output.texture_map = std::move(infoVisitor.texture_map);
    return true;
}

const TextureCandidateSet* GetTextureCandidates(
    osg::Texture* texture,
    bool enable_ktx2_candidates,
    TextureCandidateCache& cache) {
    if (!texture || texture->getNumImages() == 0 || !texture->getImage(0)) {
        return nullptr;
    }
    const osg::Image* image = texture->getImage(0);
    const auto cached = cache.find(image);
    if (cached != cache.end()) {
        return &cached->second;
    }

    // Candidate-generation capability is derived from the final tile request,
    // not from the baseline's selection flags. Thus a baseline-first build
    // caches both standard and KTX2 candidates when compression was requested,
    // while still selecting only standard bytes below.
    TextureCandidateSet candidates;
    if (!BuildTextureCandidates(texture, enable_ktx2_candidates, candidates)) {
        return nullptr;
    }
    return &cache.emplace(image, std::move(candidates)).first->second;
}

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


bool BuildGlbFromLoadedTile(const LoadedOsgTile& loaded,
                            std::string& glb_buff,
                            MeshInfo& mesh_info,
                            const GlbBuildOptions& options,
                            bool enable_ktx2_candidates,
                            TextureCandidateCache& texture_cache,
                            CompressionStatsC* build_stats = nullptr) {
    tinygltf::TinyGLTF gltf;
    tinygltf::Model model;
    tinygltf::Buffer buffer;

    osg::Vec3f point_max, point_min;
    osgb_gltf_writer::BuildState osgState{&buffer, &model};
    // mesh
    model.meshes.resize(1);
    bool has_draco_mesh = false;
    for (auto g : loaded.geometries)
    {
        if (!g->getVertexArray() || g->getVertexArray()->getDataSize() == 0)
            continue;
        bool has_valid_primitive = false;
        for (unsigned int pi = 0; pi < g->getNumPrimitiveSets(); ++pi) {
            const auto* ps = g->getPrimitiveSet(pi);
            if (ps && osgb_gltf_writer::HasPrimitiveContent(*ps)) {
                has_valid_primitive = true;
                break;
            }
        }
        if (!has_valid_primitive)
            continue;

        bool geometry_draco_compressed = false;
        const osgb_gltf_writer::Options writer_options{
            options.enable_simplify, options.enable_draco};
        const std::size_t primitive_begin = model.meshes[0].primitives.size();
        if (build_stats && options.enable_draco) {
            const auto* positions = dynamic_cast<const osg::Vec3Array*>(
                g->getVertexArray());
            if (positions) {
                for (unsigned int source_index = 0;
                     source_index < g->getNumPrimitiveSets(); ++source_index) {
                    const osg::PrimitiveSet* source =
                        g->getPrimitiveSet(source_index);
                    if (!source ||
                        !osgb_gltf_writer::HasPrimitiveContent(*source)) continue;
                    NormalizedPrimitive normalized;
                    const PrimitiveConversionStatus status =
                        ExtractTriangleIndices(
                            source, positions->size(), normalized);
                    // Unsupported/invalid topology never reaches the writer's
                    // compression hook. Count that requested Draco decision
                    // here; supported surfaces are counted exactly once by the
                    // hook when their real candidate is constructed below.
                    if (status == PrimitiveConversionStatus::Unsupported) {
                        AddStat(build_stats->draco_attempted, 1);
                        AddStat(build_stats->draco_unsupported, 1);
                    } else if (status == PrimitiveConversionStatus::Invalid) {
                        AddStat(build_stats->draco_attempted, 1);
                        AddStat(build_stats->draco_invalid, 1);
                    }
                }
            }
        }
        std::uint64_t adopted_draco_candidates = 0;
        osgb_gltf_writer::CandidateHooks hooks;
        const osgb_gltf_writer::CandidateHooks* hooks_ptr = nullptr;
        if (build_stats) {
            hooks_ptr = &hooks;
            hooks.simplify =
                [build_stats](const osg::Geometry& geometry,
                              const NormalizedPrimitive& normalized,
                              const SimplificationParams& params) {
                    AddStat(build_stats->simplify_attempted, 1);
                    PrimitiveSimplificationResult result =
                        SimplifyPrimitiveCandidate(geometry, normalized, params);
                    const auto* positions = dynamic_cast<const osg::Vec3Array*>(
                        geometry.getVertexArray());
                    // Mirror the writer's adoption boundary so malformed hook
                    // output can never inflate the reported adopted count.
                    const bool valid = positions && !result.indices.empty() &&
                        result.indices.size() % 3 == 0 &&
                        std::all_of(result.indices.begin(), result.indices.end(),
                            [positions](std::uint32_t index) {
                                return index < positions->size();
                            });
                    if (result.decision == SimplificationDecision::Adopted && valid) {
                        AddStat(build_stats->simplify_adopted, 1);
                    }
                    return result;
                };
            hooks.compress =
                [build_stats, &adopted_draco_candidates](
                    const osg::Geometry& geometry,
                    const std::vector<std::uint32_t>& indices,
                    const DracoCompressionParams& params) {
                    AddStat(build_stats->draco_attempted, 1);
                    DracoPrimitiveResult result;
                    try {
                        result = CompressPrimitiveCandidate(
                            geometry, indices, params);
                    } catch (...) {
                        // The writer would convert this exception to a local
                        // EncodeFailed fallback. Do it inside the observing
                        // hook so the same final behavior is retained and the
                        // failure-reason counter cannot be skipped.
                        result.decision = DracoDecision::EncodeFailed;
                        AddStat(build_stats->draco_encode_failed, 1);
                        return result;
                    }
                    switch (result.decision) {
                    case DracoDecision::Adopted:
                        AddStat(adopted_draco_candidates, 1);
                        break;
                    case DracoDecision::Unsupported:
                        AddStat(build_stats->draco_unsupported, 1);
                        break;
                    case DracoDecision::Invalid:
                        AddStat(build_stats->draco_invalid, 1);
                        break;
                    case DracoDecision::EncodeFailed:
                        AddStat(build_stats->draco_encode_failed, 1);
                        break;
                    case DracoDecision::NoSizeBenefit:
                        AddStat(build_stats->draco_no_size_benefit, 1);
                        break;
                    }
                    return result;
                };
        }
        std::vector<GLenum> emitted_source_modes;
        emitted_source_modes.reserve(g->getNumPrimitiveSets());
        if (!osgb_gltf_writer::WriteGeometry(
                *g, osgState, writer_options,
                geometry_draco_compressed, hooks_ptr,
                &emitted_source_modes)) {
            return false;
        }
        const std::size_t primitive_end =
            model.meshes[0].primitives.size();
        const std::size_t emitted_count = primitive_end - primitive_begin;
        if (emitted_source_modes.size() != emitted_count) {
            return false;
        }
        if (build_stats) {
            AddStat(build_stats->primitives_total,
                    ToStatBytes(primitive_end - primitive_begin));
            std::uint64_t serialized_draco = 0;
            for (std::size_t index = primitive_begin; index < primitive_end; ++index) {
                const tinygltf::Primitive& primitive = model.meshes[0].primitives[index];
                if (primitive.extensions.count("KHR_draco_mesh_compression") != 0) {
                    AddStat(serialized_draco, 1);
                }
                const GLenum source_mode =
                    emitted_source_modes[index - primitive_begin];
                if (source_mode != GL_TRIANGLES &&
                    primitive.mode == TINYGLTF_MODE_TRIANGLES &&
                    (source_mode == GL_TRIANGLE_STRIP ||
                     source_mode == GL_TRIANGLE_FAN ||
                     source_mode == GL_QUADS ||
                     source_mode == GL_QUAD_STRIP)) {
                    AddStat(build_stats->topologies_converted, 1);
                }
            }
            AddStat(build_stats->draco_adopted, serialized_draco);
            if (adopted_draco_candidates > serialized_draco) {
                AddStat(build_stats->draco_invalid,
                        adopted_draco_candidates - serialized_draco);
            }
        }
        has_draco_mesh = has_draco_mesh || geometry_draco_compressed;
        const auto mapped_texture = loaded.texture_map.find(g);
        osg::Texture* texture = mapped_texture == loaded.texture_map.end()
                                    ? nullptr
                                    : mapped_texture->second;
        const int material_index =
            osgb_gltf_writer::ResolveTextureMaterialIndex(
                loaded.textures, texture);
        if (material_index >= 0 &&
            !osgb_gltf_writer::AssignMaterialToPrimitiveRange(
                model, 0, primitive_begin, primitive_end,
                material_index)) {
            return false;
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
        for (auto tex : loaded.textures)
        {
            unsigned buffer_start = buffer.data.size();

            const TextureCandidateSet* candidates = GetTextureCandidates(
                tex, enable_ktx2_candidates, texture_cache);
            if (!candidates) {
                // Silently inserting a white placeholder hides corrupt or
                // unsupported input and shifts texture/image indices.  Fail the
                // tile conversion instead so the caller can report the source.
                LOG_E("Failed to encode an OSGB texture");
                return false;
            }
            // Baseline always chooses the portable representation. Optimized
            // construction may choose the selected KTX2 candidate, but both
            // read the same cache entry created during the first build.
            const EncodedTexture& encoded = options.enable_texture_compress
                                                ? candidates->selected
                                                : candidates->standard;

            if (build_stats) {
                AddStat(build_stats->estimated_standard_texture_bytes,
                        candidates->estimated_standard_gpu_bytes);
                AddStat(build_stats->estimated_selected_texture_bytes,
                        options.enable_texture_compress
                            ? candidates->estimated_selected_gpu_bytes
                            : candidates->estimated_standard_gpu_bytes);
                const std::uint64_t encoded_bytes =
                    ToStatBytes(encoded.data.size());
                // Format counts describe only the representation serialized
                // into this complete candidate. Cached alternatives are not
                // counted, so tile-level fallback cannot double-count KTX2.
                if (encoded.mime_type == "image/jpeg") {
                    AddStat(build_stats->jpeg_count, 1);
                    AddStat(build_stats->jpeg_bytes, encoded_bytes);
                } else if (encoded.mime_type == "image/png") {
                    AddStat(build_stats->png_count, 1);
                    AddStat(build_stats->png_bytes, encoded_bytes);
                } else if (encoded.mime_type == "image/ktx2") {
                    AddStat(build_stats->ktx2_count, 1);
                    AddStat(build_stats->ktx2_bytes, encoded_bytes);
                }
            }

            buffer.data.insert(buffer.data.end(), encoded.data.begin(), encoded.data.end());

            tinygltf::Image image;
            image.mimeType = encoded.mime_type;
            image.bufferView = model.bufferViews.size();
            model.images.push_back(image);
            image_is_ktx2.push_back(encoded.mime_type == "image/ktx2");

            tinygltf::BufferView bfv;
            bfv.buffer = 0;
            bfv.byteOffset = buffer_start;
            // Padding belongs between buffer views, not inside the encoded
            // image's byteLength; image decoders must receive exact file bytes.
            bfv.byteLength = encoded.data.size();
            model.bufferViews.push_back(bfv);
            alignment_buffer(buffer.data);
        }
    }
    // node
    {
        tinygltf::Node node;
        node.mesh = 0;
        osgb_utils::ConfigureGltfRootNodeForZUpSource(
            node, options.write_y_up_root_transform);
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
    if (options.enable_unlit) {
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

    for (std::size_t i = 0; i < loaded.textures.size(); ++i)
    {
        tinygltf::Material mat = make_color_material_osgb(1.0, 1.0, 1.0);
        if (options.enable_unlit) {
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
        for (auto tex : loaded.textures)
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

    // Validation runs only after buffers, images, textures, materials and all
    // compression extensions are final. An optimized candidate that leaves a
    // dangling accessor/range is rejected before tinygltf serializes it; Task
    // 7 can then select the independently built baseline GLB/B3DM candidate.
    std::string validation_error;
    if (!gltf_validation::ValidateModel(model, validation_error)) {
        LOG_E("Invalid OSGB glTF model: %s", validation_error.c_str());
        return false;
    }

    std::ostringstream ss;
    bool res = gltf.WriteGltfSceneToStream(&model, ss, false, true);
    if (!res) {
        LOG_E("Failed to serialize glTF model");
        return false;
    }
    glb_buff = ss.str();
    if (!osgb_utils::IsValidGlb(glb_buff)) {
        LOG_E("Invalid GLB output (size=%zu)", glb_buff.size());
        return false;
    }
    return true;
}

// Standalone OSGB-to-GLB conversion still has one candidate, but it shares the
// same one-load builder used by the guarded B3DM path below.
bool osgb2glb_buf(std::string path, std::string& glb_buff,
                  MeshInfo& mesh_info, int node_type,
                  bool enable_texture_compress = false,
                  bool enable_meshopt = false,
                  bool enable_draco = false,
                  bool enable_unlit = true,
                  bool write_y_up_root_transform = false) {
    LoadedOsgTile loaded;
    if (!LoadOsgTile(path, node_type, loaded)) {
        return false;
    }
    TextureCandidateCache texture_cache;
    const GlbBuildOptions options{
        enable_texture_compress, enable_meshopt, enable_draco, enable_unlit,
        write_y_up_root_transform};
    return BuildGlbFromLoadedTile(
        loaded, glb_buff, mesh_info, options, enable_texture_compress,
        texture_cache);
}

bool osgb2b3dm_buf(std::string path, std::string& b3dm_buf,
                   TileBox& tile_box, int node_type,
                   CompressionStatsC& tile_stats,
                   bool enable_texture_compress = false,
                   bool enable_meshopt = false, bool enable_draco = false,
                   bool enable_unlit = true)
{
    b3dm_buf.clear();
    tile_stats = CompressionStatsC{};
    LoadedOsgTile loaded;
    // Cache lifetime is deliberately scoped to this tile. Its osg::Image keys
    // remain valid because loaded.root outlives both candidate builds.
    TextureCandidateCache texture_cache;
    const osgb_utils::B3dmBuildRequest request{
        enable_texture_compress, enable_meshopt, enable_draco, enable_unlit};
    const bool optimization_requested = enable_texture_compress ||
                                        enable_meshopt || enable_draco;
    CompressionStatsC baseline_stats{};
    CompressionStatsC optimized_stats{};
    std::size_t baseline_complete_size = 0;
    std::size_t optimized_complete_size = 0;
    std::size_t build_index = 0;

    const osgb_utils::B3dmLoadCallback load = [&]() {
        return LoadOsgTile(path, node_type, loaded);
    };
    const osgb_utils::B3dmGlbBuildCallback build_glb =
        [&](const osgb_utils::B3dmBuildRequest& candidate_options,
            bool enable_ktx2_candidates,
            std::string& glb,
            osgb_utils::B3dmBounds& bounds) {
            const bool baseline_build = build_index++ == 0;
            CompressionStatsC& candidate_stats = baseline_build
                ? baseline_stats : optimized_stats;
            const GlbBuildOptions internal_options{
                candidate_options.enable_texture_compress,
                candidate_options.enable_simplify,
                candidate_options.enable_draco,
                candidate_options.enable_unlit};
            MeshInfo mesh_info;
            if (!BuildGlbFromLoadedTile(
                    loaded, glb, mesh_info, internal_options,
                    enable_ktx2_candidates, texture_cache,
                    &candidate_stats) ||
                mesh_info.min.size() != 3 || mesh_info.max.size() != 3) {
                return false;
            }
            // Measure the exact aligned B3DM candidate, not GLB payload or an
            // asset estimate. BuildAndSelectB3dm independently wraps and
            // validates the same GLB before choosing the final bytes.
            std::string complete_b3dm;
            if (!osgb_utils::WrapGlbAsB3dm(glb, complete_b3dm)) return false;
            (baseline_build ? baseline_complete_size
                            : optimized_complete_size) = complete_b3dm.size();
            bounds.min = {mesh_info.min[0], mesh_info.min[1], mesh_info.min[2]};
            bounds.max = {mesh_info.max[0], mesh_info.max[1], mesh_info.max[2]};
            return true;
        };

    osgb_utils::B3dmSelectionResult selection;
    // Production uses the same tested orchestration seam: the load lambda owns
    // one scene and the build lambda captures one cache shared by both builds.
    if (!osgb_utils::BuildAndSelectB3dm(
            request, load, build_glb, selection)) {
        return false;
    }

    const CompressionCandidateChoiceC stats_choice =
        selection.choice == osgb_utils::B3dmCandidateChoice::Optimized
            ? CompressionCandidateChoiceC::Optimized
            : CompressionCandidateChoiceC::Baseline;
    // All final tile accounting passes through the pure seam exercised by the
    // utility regression target, including zero-byte optimized fallback.
    tile_stats = BuildFinalTileCompressionStats(
        baseline_stats, optimized_stats,
        ToStatBytes(baseline_complete_size),
        ToStatBytes(optimized_complete_size),
        optimization_requested, stats_choice);

    // Even when optimized bytes win, bounding volume comes exclusively from
    // the baseline MeshInfo captured before simplification/quantization.
    tile_box.min.assign(selection.bounds.min.begin(), selection.bounds.min.end());
    tile_box.max.assign(selection.bounds.max.begin(), selection.bounds.max.end());
    b3dm_buf = std::move(selection.bytes);
    return true;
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
                          CompressionStatsC& call_stats,
                          bool enable_texture_compress = false,
                          bool enable_meshopt = false,
                          bool enable_draco = false,
                          bool enable_unlit = true,
                          const char* tiles_version = "1.0") {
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
        const bool is_gltf = tiles_version && std::string(tiles_version) == "1.1";
        std::string tile_buf;
        CompressionStatsC tile_stats{};

        if (is_gltf) {
            // 1.1: output raw GLB, no B3DM wrapper
            MeshInfo mesh_info;
            if (!osgb2glb_buf(tree.file_name, tile_buf, mesh_info, tree.type,
                              enable_texture_compress, enable_meshopt,
                              enable_draco, enable_unlit, true) ||
                tile_buf.empty()) {
                LOG_W("GLB build failed for %s (degenerate tile, pruning)", tree.file_name.c_str());
                return TileJobResult::Pruned;
            }
            tree.bbox.min.assign(mesh_info.min.begin(), mesh_info.min.end());
            tree.bbox.max.assign(mesh_info.max.begin(), mesh_info.max.end());
            if (tile_stats.baseline_b3dm_bytes == 0) {
                tile_stats.baseline_b3dm_bytes = tile_buf.size();
                tile_stats.final_b3dm_bytes = tile_buf.size();
                tile_stats.tiles_total = 1;
            }
        } else {
            // 1.0: wrap GLB in B3DM
            if (!osgb2b3dm_buf(tree.file_name, tile_buf, tree.bbox, tree.type,
                               tile_stats,
                               enable_texture_compress, enable_meshopt,
                               enable_draco, enable_unlit) || tile_buf.empty()) {
                LOG_W("B3DM build failed for %s (degenerate tile, pruning)", tree.file_name.c_str());
                return TileJobResult::Pruned;
            }
        }

        tree.b3dm_name = osgb_utils::MakeStableTileName(
            tree.file_name, tree.type, local_sequence++, is_gltf);
        const std::filesystem::path out_file =
            std::filesystem::path(out_path) / tree.b3dm_name;
        const bool write_succeeded = write_file(
            out_file.string().c_str(), tile_buf.data(), tile_buf.size());
        MergeTileStatsAfterWrite(call_stats, tile_stats, write_succeeded);
        if (!write_succeeded) {
            LOG_E("Failed to write tile file: %s", out_file.string().c_str());
            tree.b3dm_name.clear();
            return TileJobResult::Failed;
        }
    }

    std::vector<osg_tree> retained_children;
    retained_children.reserve(tree.sub_nodes.size());
    for (auto& child : tree.sub_nodes) {
        const TileJobResult child_result = do_tile_job(
            child, out_path, max_lvl, local_sequence,
            call_stats,
            enable_texture_compress, enable_meshopt, enable_draco, enable_unlit,
            tiles_version);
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
                    double error_scale = 1.5,
                    CompressionStatsC* stats = nullptr,
                    const char* tiles_version = "1.0")
{
    CompressionStatsC local_stats{};
    CompressionStatsExportGuard export_stats(stats, local_stats);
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
            local_stats,
            enable_texture_compress, enable_meshopt, enable_draco, enable_unlit,
            tiles_version);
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

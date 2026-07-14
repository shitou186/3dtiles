#include <cstdio>
#include <cmath>
#include <cassert>
#include "coordinate_system.h"
#include "coordinate_transformer.h"

namespace coords {
namespace test {

constexpr double PI = 3.14159265358979323846;
constexpr double EPSILON = 1e-6;

void test_local_cartesian_creation() {
    printf("[Test] LocalCartesian creation...\n");

    auto cs = CoordinateSystem::LocalCartesian(UpAxis::Y_UP);
    assert(cs.Type() == CoordinateType::LocalCartesian);
    assert(cs.IsValid());
    assert(cs.GetUpAxis() == UpAxis::Y_UP);
    assert(cs.GetHandedness() == Handedness::RightHanded);
    assert(!cs.NeedsOGRTransform());
    assert(!cs.HasBuiltinGeoReference());

    auto cs_zup = CoordinateSystem::LocalCartesian(UpAxis::Z_UP);
    assert(cs_zup.GetUpAxis() == UpAxis::Z_UP);

    printf("[Test] LocalCartesian creation: PASSED\n");
}

void test_enu_creation() {
    printf("[Test] ENU creation...\n");

    auto cs = CoordinateSystem::ENU(117.0, 35.0, 0.0, -958.0, -993.0, 69.0);
    assert(cs.Type() == CoordinateType::ENU);
    assert(cs.IsValid());
    assert(!cs.NeedsOGRTransform());
    assert(cs.HasBuiltinGeoReference());

    auto geo_ref = cs.GetBuiltinGeoReference();
    assert(geo_ref.has_value());
    assert(std::abs(geo_ref->lon - 117.0) < EPSILON);
    assert(std::abs(geo_ref->lat - 35.0) < EPSILON);

    auto params = cs.GetENUParams();
    assert(params.has_value());
    assert(std::abs(params->offset_x - (-958.0)) < EPSILON);

    printf("[Test] ENU creation: PASSED\n");
}

void test_epsg_creation() {
    printf("[Test] EPSG creation...\n");

    auto cs = CoordinateSystem::EPSG(4326, 117.0, 35.0, 0.0);
    assert(cs.Type() == CoordinateType::EPSG);
    assert(cs.IsValid());
    assert(cs.NeedsOGRTransform());
    assert(!cs.HasBuiltinGeoReference());

    auto code = cs.GetEPSGCode();
    assert(code.has_value());
    assert(*code == 4326);

    auto [ox, oy, oz] = cs.GetSourceOrigin();
    assert(std::abs(ox - 117.0) < EPSILON);

    printf("[Test] EPSG creation: PASSED\n");
}

void test_coordinate_storage_modes() {
    printf("[Test] Coordinate storage modes...\n");

    // 未显式声明存储方式的调用点必须继续按“源 CRS 绝对坐标”处理，
    // 这样 Shapefile 等既有调用者不会因为 OSGB 的修复而静默改变语义。
    auto absolute = CoordinateSystem::EPSG(3857, 1000.0, 2000.0, 30.0);
    assert(absolute.GetStorage() == CoordinateStorage::Absolute);
    assert(!absolute.IsRelativeToOrigin());

    // OSGB 投影数据会在元数据入口显式选择相对原点模式；这里验证该信息
    // 能被 CoordinateSystem 保存并供 CoordinateTransformer 使用。
    auto relative = CoordinateSystem::EPSG(
        3857,
        1000.0,
        2000.0,
        30.0,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::RelativeToOrigin);
    assert(relative.GetStorage() == CoordinateStorage::RelativeToOrigin);
    assert(relative.IsRelativeToOrigin());

    printf("[Test] Coordinate storage modes: PASSED\n");
}

void test_geographic_osgb_local_vertices_stay_local() {
    printf("[Test] Geographic OSGB local vertices stay local...\n");

    // Real values from TAOYUAN-V2.1.  metadata.xml uses EPSG:4326 only to
    // geolocate SRSOrigin; the OSGB vertex itself is already a local metre
    // coordinate.  Interpreting this point as (lon, lat, height) previously
    // produced POSITION values in the millions of metres.
    constexpr double origin_lon = 121.30008672715195;
    constexpr double origin_lat = 24.99351645741518;
    const glm::dvec3 source_vertex{84.7766, 23.2691, 108.929};
    auto cs = CoordinateSystem::EPSG(
        4326,
        origin_lon,
        origin_lat,
        0.0,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::LocalENU);
    CoordinateTransformer transformer(
        cs, GeoReference::FromDegrees(origin_lon, origin_lat, 0.0));

    glm::dvec3 local;
    assert(transformer.TryToLocalENU(source_vertex, local));
    assert(glm::length(local - source_vertex) < 1e-6);
    assert(glm::length(local) < 1000.0);

    printf("[Test] Geographic OSGB local vertices stay local: PASSED\n");
}

void test_local_enu_to_wgs84_uses_enu_placement() {
    printf("[Test] Local ENU ToWGS84 uses ENU placement...\n");

    constexpr double origin_lon = 121.30008672715195;
    constexpr double origin_lat = 24.99351645741518;
    const glm::dvec3 local_point{84.7766, 23.2691, 108.929};
    auto cs = CoordinateSystem::EPSG(
        4326,
        origin_lon,
        origin_lat,
        0.0,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::LocalENU);
    CoordinateTransformer transformer(
        cs, GeoReference::FromDegrees(origin_lon, origin_lat, 0.0));

    glm::dvec3 geographic;
    assert(transformer.TryToWGS84(local_point, geographic));

    // LocalENU values are metres in the origins tangent plane. Converting
    // the returned longitude/latitude/height back to ECEF must reproduce
    // the root ENU-to-ECEF result, not treat metre values as degrees.
    const glm::dvec3 expected_ecef =
        transformer.GetEnuToEcefMatrix() * glm::dvec4(local_point, 1.0);
    const glm::dvec3 actual_ecef = CoordinateTransformer::CartographicToEcef(
        geographic.x, geographic.y, geographic.z);
    assert(glm::length(actual_ecef - expected_ecef) < 1e-3);

    printf("[Test] Local ENU ToWGS84 uses ENU placement: PASSED\n");
}

void test_wkt_creation() {
    printf("[Test] WKT creation...\n");

    std::string wkt = "GEOGCS[\"WGS 84\",DATUM[\"WGS_1984\",SPHEROID[\"WGS 84\",6378137,298.257223563]],PRIMEM[\"Greenwich\",0],UNIT[\"degree\",0.0174532925199433]]";
    auto cs = CoordinateSystem::WKT(wkt, 117.0, 35.0, 0.0);
    assert(cs.Type() == CoordinateType::WKT);
    assert(cs.IsValid());
    assert(cs.NeedsOGRTransform());

    auto wkt_str = cs.GetWKTString();
    assert(wkt_str.has_value());
    assert(wkt_str->find("WGS 84") != std::string::npos);

    printf("[Test] WKT creation: PASSED\n");
}

void test_vertical_datum() {
    printf("[Test] VerticalDatum...\n");

    auto cs = CoordinateSystem::EPSG(4545, 500000.0, 3000000.0, 0.0, VerticalDatum::Orthometric);
    assert(cs.GetVerticalDatum() == VerticalDatum::Orthometric);

    cs.SetVerticalDatum(VerticalDatum::Ellipsoidal);
    assert(cs.GetVerticalDatum() == VerticalDatum::Ellipsoidal);

    auto cs_enu = CoordinateSystem::ENU(117.0, 35.0, 0.0, 0, 0, 0);
    assert(cs_enu.GetVerticalDatum() == VerticalDatum::Ellipsoidal);

    printf("[Test] VerticalDatum: PASSED\n");
}

void test_axis_transform() {
    printf("[Test] Axis transform...\n");

    auto cs_zup = CoordinateSystem::LocalCartesian(UpAxis::Z_UP);
    CoordinateTransformer transformer(cs_zup);

    glm::dvec3 zup_point{1.0, 2.0, 3.0};  // x=1, y=2, z=3 (Z-Up)
    glm::dvec3 yup_point = transformer.ConvertUpAxis(zup_point, UpAxis::Y_UP);

    // Z-Up → Y-Up: (x, y, z) → (x, z, -y)
    assert(std::abs(yup_point.x - 1.0) < EPSILON);
    assert(std::abs(yup_point.y - 3.0) < EPSILON);  // z → y
    assert(std::abs(yup_point.z - (-2.0)) < EPSILON);  // -y → z

    printf("[Test] Axis transform: PASSED\n");
}

void test_cartographic_to_ecef() {
    printf("[Test] Cartographic to ECEF...\n");

    // 测试赤道上经度0度、纬度0度、高度0的点
    glm::dvec3 ecef = CoordinateTransformer::CartographicToEcef(0.0, 0.0, 0.0);

    // 赤道上，ECEF的X应该接近长半轴a
    constexpr double WGS84_A = 6378137.0;
    assert(std::abs(ecef.x - WGS84_A) < 1.0);  // X ≈ a
    assert(std::abs(ecef.y) < EPSILON);         // Y ≈ 0
    assert(std::abs(ecef.z) < EPSILON);         // Z ≈ 0

    printf("[Test] Cartographic to ECEF: PASSED\n");
}

void test_enu_to_ecef_matrix() {
    printf("[Test] ENU to ECEF matrix...\n");

    // 测试赤道上经度0度、纬度0度、高度0的ENU矩阵
    glm::dmat4 matrix = CoordinateTransformer::CalcEnuToEcefMatrix(0.0, 0.0, 0.0);

    // 检查平移部分（应该是赤道上点的ECEF坐标）
    constexpr double WGS84_A = 6378137.0;
    assert(std::abs(matrix[3].x - WGS84_A) < 1.0);  // X ≈ a

    // 检查旋转部分
    // 东(E)方向在赤道经度0处应该是Y方向
    assert(std::abs(matrix[0].x) < EPSILON);  // E_x ≈ 0
    assert(std::abs(matrix[0].y - 1.0) < EPSILON);  // E_y ≈ 1

    printf("[Test] ENU to ECEF matrix: PASSED\n");
}

void test_absolute_projected_origin_maps_to_local_zero() {
    printf("[Test] Absolute projected origin maps to local zero...\n");

    // EPSG:3857 中 (10°, 20°) 的已知投影坐标。Absolute 表示传给
    // ToLocalENU 的点已经包含完整投影坐标，不能再叠加 SRSOrigin。
    constexpr double origin_x = 1113194.9079327357;
    constexpr double origin_y = 2273030.9269876895;
    constexpr double origin_z = 100.0;
    auto cs = CoordinateSystem::EPSG(
        3857,
        origin_x,
        origin_y,
        origin_z,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::Absolute);
    auto geo_ref = GeoReference::FromDegrees(10.0, 20.0, origin_z);
    CoordinateTransformer transformer(cs, geo_ref);

    glm::dvec3 local = transformer.ToLocalENU({origin_x, origin_y, origin_z});
    assert(std::abs(local.x) < 0.01);
    assert(std::abs(local.y) < 0.01);
    assert(std::abs(local.z) < 0.01);

    printf("[Test] Absolute projected origin maps to local zero: PASSED\n");
}

void test_relative_projected_point_stays_local() {
    printf("[Test] Relative projected point stays local...\n");

    constexpr double origin_x = 1113194.9079327357;
    constexpr double origin_y = 2273030.9269876895;
    constexpr double origin_z = 100.0;
    auto cs = CoordinateSystem::EPSG(
        3857,
        origin_x,
        origin_y,
        origin_z,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::RelativeToOrigin);
    auto geo_ref = GeoReference::FromDegrees(10.0, 20.0, origin_z);
    CoordinateTransformer transformer(cs, geo_ref);

    auto absolute_cs = CoordinateSystem::EPSG(
        3857,
        origin_x,
        origin_y,
        origin_z,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::Absolute);
    CoordinateTransformer absolute_transformer(absolute_cs, geo_ref);

    // 相对输入必须先还原为源 CRS 绝对坐标，再转换到原点真实 ENU。
    // 结果仍是百米量级，但会正确包含投影尺度和网格北方向修正。
    const glm::dvec3 point{120.0, 80.0, 12.0};
    glm::dvec3 local = transformer.ToLocalENU(point);
    glm::dvec3 from_absolute = absolute_transformer.ToLocalENU(
        {origin_x + point.x, origin_y + point.y, origin_z + point.z});
    assert(glm::length(local - from_absolute) < 1e-6);
    assert(glm::length(local) < 1000.0);
    assert(glm::length(local - point) > 0.01);

    printf("[Test] Relative projected point stays local: PASSED\n");
}

void test_relative_to_wgs84_adds_source_origin() {
    printf("[Test] Relative ToWGS84 adds source origin...\n");

    constexpr double origin_x = 1113194.9079327357;
    constexpr double origin_y = 2273030.9269876895;
    constexpr double origin_z = 100.0;
    auto absolute_cs = CoordinateSystem::EPSG(
        3857,
        origin_x,
        origin_y,
        origin_z,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::Absolute);
    auto relative_cs = CoordinateSystem::EPSG(
        3857,
        origin_x,
        origin_y,
        origin_z,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::RelativeToOrigin);
    auto geo_ref = GeoReference::FromDegrees(10.0, 20.0, origin_z);
    CoordinateTransformer absolute_transformer(absolute_cs, geo_ref);
    CoordinateTransformer relative_transformer(relative_cs, geo_ref);

    const glm::dvec3 relative_point{120.0, 80.0, 12.0};
    const glm::dvec3 absolute_point{
        origin_x + relative_point.x,
        origin_y + relative_point.y,
        origin_z + relative_point.z};
    glm::dvec3 from_absolute = absolute_transformer.ToWGS84(absolute_point);
    glm::dvec3 from_relative = relative_transformer.ToWGS84(relative_point);

    assert(std::abs(from_absolute.x - from_relative.x) < 1e-9);
    assert(std::abs(from_absolute.y - from_relative.y) < 1e-9);
    assert(std::abs(from_absolute.z - from_relative.z) < 1e-6);

    printf("[Test] Relative ToWGS84 adds source origin: PASSED\n");
}

void test_root_transform_is_the_only_ecef_step() {
    printf("[Test] Root transform is the only ECEF step...\n");

    const glm::dvec3 local{120.0, 80.0, 12.0};
    glm::dmat4 root_transform = CoordinateTransformer::CalcEnuToEcefMatrix(10.0, 20.0, 100.0);
    glm::dvec3 ecef = root_transform * glm::dvec4(local, 1.0);

    assert(glm::length(local) < 1000.0);
    assert(glm::length(ecef) > 6000000.0);

    printf("[Test] Root transform is the only ECEF step: PASSED\n");
}

void test_invalid_projected_crs_reports_conversion_failure() {
    printf("[Test] Invalid projected CRS reports failure...\n");

    auto cs = CoordinateSystem::EPSG(
        -1,
        0.0,
        0.0,
        0.0,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::Absolute);
    CoordinateTransformer transformer(cs, GeoReference::FromDegrees(10.0, 20.0, 0.0));
    glm::dvec3 result;

    assert(!transformer.TryToLocalENU({1.0, 2.0, 3.0}, result));

    printf("[Test] Invalid projected CRS reports failure: PASSED\n");
}

void test_failed_origin_transform_invalidates_try_api() {
    printf("[Test] Failed origin transform invalidates Try API...\n");

    // A valid CRS can still reject an invalid source coordinate. Without an
    // explicit GeoReference, constructor failure must invalidate later Try calls.
    auto cs = CoordinateSystem::EPSG(
        32651,
        1e100,
        1e100,
        0.0,
        VerticalDatum::Ellipsoidal,
        CoordinateStorage::Absolute);
    CoordinateTransformer transformer(cs, GeoReference::FromDegrees(0.0, 0.0, 0.0));
    glm::dvec3 result;

    assert(!transformer.TryToWGS84({0.0, 0.0, 0.0}, result));
    assert(!transformer.TryToLocalENU({0.0, 0.0, 0.0}, result));

    printf("[Test] Failed origin transform invalidates Try API: PASSED\n");
}

void test_to_string() {
    printf("[Test] ToString...\n");

    auto cs_local = CoordinateSystem::LocalCartesian(UpAxis::Z_UP);
    std::string str = cs_local.ToString();
    assert(str.find("LocalCartesian") != std::string::npos);
    assert(str.find("Z_UP") != std::string::npos);

    auto cs_epsg = CoordinateSystem::EPSG(4326, 0, 0, 0);
    str = cs_epsg.ToString();
    assert(str.find("EPSG:4326") != std::string::npos);

    printf("[Test] ToString: PASSED\n");
}

void test_geo_reference() {
    printf("[Test] GeoReference...\n");

    auto geo_ref = GeoReference::FromDegrees(120.0, 30.0, 100.0, VerticalDatum::Ellipsoidal);
    assert(std::abs(geo_ref.lon - 120.0) < EPSILON);
    assert(std::abs(geo_ref.lat - 30.0) < EPSILON);
    assert(std::abs(geo_ref.height - 100.0) < EPSILON);
    assert(geo_ref.datum == VerticalDatum::Ellipsoidal);

    printf("[Test] GeoReference: PASSED\n");
}

void test_geoid_config() {
    printf("[Test] GeoidConfig...\n");

    auto disabled = GeoidConfig::Disabled();
    assert(!disabled.enabled);

    auto egm96 = GeoidConfig::EGM96("/path/to/geoid.pgm");
    assert(egm96.enabled);
    assert(egm96.model == GeoidHeight::GeoidModel::EGM96);

    auto egm2008 = GeoidConfig::EGM2008();
    assert(egm2008.enabled);
    assert(egm2008.model == GeoidHeight::GeoidModel::EGM2008);

    printf("[Test] GeoidConfig: PASSED\n");
}

int run_all_tests() {
    printf("========================================\n");
    printf("Coordinate System Unit Tests\n");
    printf("========================================\n\n");

    test_local_cartesian_creation();
    test_enu_creation();
    test_epsg_creation();
    test_coordinate_storage_modes();
    test_geographic_osgb_local_vertices_stay_local();
    test_failed_origin_transform_invalidates_try_api();
    test_local_enu_to_wgs84_uses_enu_placement();
    test_wkt_creation();
    test_vertical_datum();
    test_absolute_projected_origin_maps_to_local_zero();
    test_relative_projected_point_stays_local();
    test_relative_to_wgs84_adds_source_origin();
    test_root_transform_is_the_only_ecef_step();
    test_invalid_projected_crs_reports_conversion_failure();
    test_axis_transform();
    test_cartographic_to_ecef();
    test_enu_to_ecef_matrix();
    test_to_string();
    test_geo_reference();
    test_geoid_config();

    printf("\n========================================\n");
    printf("All tests PASSED!\n");
    printf("========================================\n");

    return 0;
}

int run_coordinate_storage_regression_tests() {
    printf("========================================\n");
    printf("Coordinate Storage Regression Tests\n");
    printf("========================================\n\n");

    // 保留聚焦入口，便于单独诊断坐标存储与定位行为；CTest 默认运行上方
    // 的完整测试集合，包括轴转换和无效 CRS 错误传播。
    test_coordinate_storage_modes();
    test_geographic_osgb_local_vertices_stay_local();
    test_failed_origin_transform_invalidates_try_api();
    test_local_enu_to_wgs84_uses_enu_placement();
    test_absolute_projected_origin_maps_to_local_zero();
    test_relative_projected_point_stays_local();
    test_relative_to_wgs84_adds_source_origin();
    test_root_transform_is_the_only_ecef_step();
    test_invalid_projected_crs_reports_conversion_failure();

    printf("\nAll coordinate storage regression tests PASSED!\n");
    return 0;
}

} // namespace test
} // namespace coords

int main(int argc, char** argv) {
    if (argc == 2 && std::string(argv[1]) == "--storage-regression") {
        return coords::test::run_coordinate_storage_regression_tests();
    }
    return coords::test::run_all_tests();
}

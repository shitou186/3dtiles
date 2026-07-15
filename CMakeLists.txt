CMAKE_MINIMUM_REQUIRED(VERSION 3.22)

PROJECT(3dtiles)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if (CMAKE_BUILD_TYPE STREQUAL "Debug")
    add_compile_definitions("DEBUG")
endif()

# vcpkg integration
if(DEFINED ENV{VCPKG_ROOT} AND NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "$ENV{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake" CACHE STRING "")
endif()

file(GLOB_RECURSE SOURCES src/*.cpp)
file(GLOB_RECURSE HEADERS src/*.h src/json.hpp)

# ufbx (single-file C library)
add_library(ufbx STATIC thirdparty/ufbx/ufbx.c)
target_include_directories(ufbx PUBLIC thirdparty/ufbx)
target_compile_features(ufbx PUBLIC c_std_99)
if(UNIX AND NOT APPLE)
    target_link_libraries(ufbx PUBLIC m)
endif()

add_library(_3dtile STATIC ${SOURCES})
target_include_directories(_3dtile PUBLIC src)
target_link_libraries(_3dtile PRIVATE ufbx)

find_package(spdlog CONFIG REQUIRED)
target_link_libraries(_3dtile PUBLIC spdlog::spdlog_header_only)

# fmt (needed by spdlog and project sources)
find_package(fmt CONFIG REQUIRED)
target_link_libraries(_3dtile PUBLIC fmt::fmt-header-only)

if(APPLE)
    # 在 macOS 或其他 Apple 系统下
    add_compile_options(-Wno-error=unguarded-availability-new)

    # macOS M1 specific settings
    if(${CMAKE_SYSTEM_PROCESSOR} STREQUAL "arm64")
        set(CMAKE_OSX_ARCHITECTURES "arm64")
        message(STATUS "Building for macOS M1 (arm64)")
    endif()

    # Set RPATH for macOS
    set(CMAKE_BUILD_WITH_INSTALL_RPATH TRUE)
    set(CMAKE_INSTALL_RPATH "@loader_path")
    set(CMAKE_INSTALL_RPATH_USE_LINK_PATH TRUE)

    # Explicitly link OpenThreads on arm64 to resolve undefined symbols
    find_package(OpenThreads REQUIRED)
    if(OpenThreads_FOUND)
        target_link_libraries(_3dtile PRIVATE ${OPENTHREADS_LIBRARY})
        target_include_directories(_3dtile PUBLIC ${OPENTHREADS_INCLUDE_DIR})
    endif()
endif()

if (WIN32)
    target_compile_definitions(_3dtile PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN)
    target_compile_options(_3dtile PRIVATE $<$<CXX_COMPILER_ID:MSVC>:/Zc:preprocessor>)
    target_precompile_headers(_3dtile PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src/osg_fix.h")
endif()

# Find packages using vcpkg
find_package(GDAL CONFIG REQUIRED)
if (GDAL_FOUND)
    message(STATUS "GDAL found: ${GDAL_VERSION}, include dirs: ${GDAL_INCLUDE_DIRS}, libraries: ${GDAL_LIBRARIES}")
    target_link_libraries(_3dtile PRIVATE GDAL::GDAL)
endif()

# Find OpenSceneGraph with all required components
set(osg_OPENGL_PROFILE GL3)
find_package(OpenSceneGraph REQUIRED COMPONENTS
    osg
    osgDB
    osgUtil
    OpenThreads
)

if (OpenSceneGraph_FOUND)
    message(STATUS "OpenSceneGraph include dirs: ${OSG_INCLUDE_DIR}, libraries: ${OSG_LIBRARIES}")
    target_link_libraries(_3dtile PRIVATE
        osg
        osgDB
        osgUtil
        OpenThreads
    )
    # On Linux/macOS, OSG plugins are static libraries that must be linked
    # On Windows, plugins may be dynamic and loaded at runtime
    if(UNIX)
        target_link_libraries(_3dtile PRIVATE osgdb_osg)
    endif()
    target_include_directories(_3dtile PUBLIC ${OSG_INCLUDE_DIR})
endif()

# basis-universal
find_package(basisu CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE basisu::basisu_encoder)

# zstd
find_package(zstd CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE zstd::libzstd)

# draco
find_package(draco CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE draco::draco)

# meshoptimizer
find_package(meshoptimizer CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE meshoptimizer::meshoptimizer)

# glm
find_package(glm CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE glm::glm-header-only)

# earcut.hpp
find_path(EARCUT_HPP_INCLUDE_DIRS "mapbox/earcut.hpp")
target_include_directories(_3dtile PRIVATE ${EARCUT_HPP_INCLUDE_DIRS})

# tinygltf
find_path(TINYGLTF_INCLUDE_DIRS "tiny_gltf.h")
target_include_directories(_3dtile PRIVATE ${TINYGLTF_INCLUDE_DIRS})

# stb
find_package(Stb REQUIRED)
target_include_directories(_3dtile PUBLIC ${Stb_INCLUDE_DIR})

# nlohmann_json(json.hpp)
find_package(nlohmann_json CONFIG REQUIRED)
target_link_libraries(_3dtile PUBLIC nlohmann_json::nlohmann_json)

# Eigen3
find_package(Eigen3 CONFIG REQUIRED)
target_link_libraries(_3dtile PUBLIC Eigen3::Eigen)

# sqlite3
find_package(unofficial-sqlite3 CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE unofficial::sqlite3::sqlite3)

# GeographicLib for geoid height calculation
find_package(GeographicLib CONFIG REQUIRED)
target_link_libraries(_3dtile PRIVATE ${GeographicLib_LIBRARIES})

# Coordinate-system regression tests are opt-in so Cargo's normal production
# build does not compile an extra executable. Enable with
# -DBUILD_COORDINATE_TESTS=ON when validating coordinate conversion changes.
option(BUILD_COORDINATE_TESTS "Build coordinate-system regression tests" OFF)
if(BUILD_COORDINATE_TESTS)
    enable_testing()
    # Build a focused executable instead of linking the full _3dtile archive.
    # The full archive pulls OSG plugin link names that Cargo resolves later in
    # its own link step, which would make this standalone CTest target fail
    # before any coordinate assertion can run.
    add_executable(test_coordinate_system
        tests/test_coordinate_system.cpp
        src/coordinate_system.cpp
        src/coordinate_transformer.cpp
        src/GeoidHeight.cpp
    )
    target_include_directories(test_coordinate_system PRIVATE src)
    target_link_libraries(test_coordinate_system PRIVATE
        GDAL::GDAL
        glm::glm-header-only
        ${GeographicLib_LIBRARIES}
    )

    # The existing test suite uses assert(). Keep assertions active even when
    # the surrounding project is configured as Release with NDEBUG enabled.
    if(MSVC)
        target_compile_options(test_coordinate_system PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_coordinate_system PRIVATE -UNDEBUG)
    endif()

    # Run the complete coordinate suite. The former axis-conversion failure was
    # caused by GLM column-major matrices being written in the opposite order
    # and is now covered by the same executable.
    add_test(
        NAME coordinate_system_regression
        COMMAND test_coordinate_system
    )
endif()

# Mesh-processor regression tests are also opt-in.  Keeping them separate from
# the coordinate tests makes it possible to validate texture/mesh changes
# without changing Cargo's normal production build graph.
option(BUILD_MESH_PROCESSOR_TESTS "Build mesh-processor regression tests" OFF)
if(BUILD_MESH_PROCESSOR_TESTS)
    enable_testing()
    find_package(OpenGL REQUIRED)
    # Compile only the unit under test. Linking the complete archive would pull
    # every importer into this focused test and make a one-file regression test
    # unnecessarily slow and sensitive to unrelated converter code.
    add_executable(test_mesh_processor
        tests/test_mesh_processor.cpp
        tests/stb_image_write_impl.cpp
        src/mesh_processor.cpp
    )
    target_include_directories(test_mesh_processor PRIVATE
        src
        ${OSG_INCLUDE_DIR}
        ${Stb_INCLUDE_DIR}
    )
    target_link_libraries(test_mesh_processor PRIVATE
        ${OSG_LIBRARIES}
        ${OPENTHREADS_LIBRARY}
        OpenGL::GL
        basisu::basisu_encoder
        draco::draco
        meshoptimizer::meshoptimizer
    )

    # Assertions are the test oracle in this focused executable.
    if(MSVC)
        target_compile_options(test_mesh_processor PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_mesh_processor PRIVATE -UNDEBUG)
    endif()

    add_test(NAME mesh_processor_regression COMMAND test_mesh_processor)

    # These utility tests intentionally avoid OSG/tinygltf so path naming and
    # binary-header rules can be checked quickly and deterministically.
    add_executable(test_osgb_conversion_utils
        tests/test_osgb_conversion_utils.cpp
        src/osgb_conversion_utils.cpp
    )
    target_include_directories(test_osgb_conversion_utils PRIVATE
        src
        ${TINYGLTF_INCLUDE_DIRS}
    )
    target_link_libraries(test_osgb_conversion_utils PRIVATE
        nlohmann_json::nlohmann_json
    )
    if(MSVC)
        target_compile_options(test_osgb_conversion_utils PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_osgb_conversion_utils PRIVATE -UNDEBUG)
    endif()
    add_test(NAME osgb_conversion_utils_regression COMMAND test_osgb_conversion_utils)

    # This target only inspects tinygltf objects; it must not define the
    # TINYGLTF_IMPLEMENTATION parser/serializer implementation.
    add_executable(test_gltf_validation
        tests/test_gltf_validation.cpp
        src/gltf_validation.cpp
    )
    target_include_directories(test_gltf_validation PRIVATE
        src
        ${TINYGLTF_INCLUDE_DIRS}
    )
    if(MSVC)
        target_compile_options(test_gltf_validation PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_gltf_validation PRIVATE -UNDEBUG)
    endif()
    add_test(NAME gltf_validation_regression COMMAND test_gltf_validation)

    # Compile the same narrow primitive writer used by osgb23dtile.cpp. This
    # target intentionally does not define TINYGLTF_IMPLEMENTATION or an STB
    # implementation, because it only builds and validates in-memory models.
    add_executable(test_osgb_gltf_writer
        tests/test_osgb_gltf_writer.cpp
        tests/stb_image_write_impl.cpp
        src/osgb_gltf_writer.cpp
        src/mesh_processor.cpp
        src/gltf_validation.cpp
    )
    target_include_directories(test_osgb_gltf_writer PRIVATE
        src
        ${OSG_INCLUDE_DIR}
        ${Stb_INCLUDE_DIR}
        ${TINYGLTF_INCLUDE_DIRS}
    )
    target_link_libraries(test_osgb_gltf_writer PRIVATE
        ${OSG_LIBRARIES}
        ${OPENTHREADS_LIBRARY}
        OpenGL::GL
        basisu::basisu_encoder
        draco::draco
        meshoptimizer::meshoptimizer
    )
    if(MSVC)
        target_compile_options(test_osgb_gltf_writer PRIVATE /UNDEBUG)
    else()
        target_compile_options(test_osgb_gltf_writer PRIVATE -UNDEBUG)
    endif()
    add_test(NAME osgb_gltf_writer_regression COMMAND test_osgb_gltf_writer)
endif()


install(TARGETS _3dtile DESTINATION lib)
install(TARGETS ufbx DESTINATION lib)

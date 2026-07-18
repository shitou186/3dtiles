# OSGB Local Coordinate Storage Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Keep OSGB tile bounds local while preserving correct absolute EPSG/WKT conversion semantics.

**Architecture:** Model coordinate storage independently from CRS type with an explicit `CoordinateStorage` enum. OSGB metadata initialization selects the storage mode, while `CoordinateTransformer` performs deterministic behavior based on that mode.

**Tech Stack:** C++20, GDAL/OGR, GLM, CMake/CTest.

## Global Constraints

- Preserve all unrelated user changes in the dirty working tree.
- EPSG/WKT factories default to `Absolute` for backward compatibility.
- Add detailed rationale comments to every changed coordinate decision point.
- Follow red-green-refactor: tests must fail for the expected reason before production edits.

---

### Task 1: Add failing coordinate-storage regression tests

**Files:**
- Modify: `tests/test_coordinate_system.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Consumes: existing `CoordinateSystem`, `CoordinateTransformer` APIs.
- Produces: executable `test_coordinate_system` and regression coverage for storage modes.

- [ ] Add tests for default absolute storage, explicit relative storage, absolute projected localization, relative localization, and relative-to-WGS84 origin addition.
- [ ] Add an opt-in CMake/CTest target for the existing coordinate test executable.
- [ ] Compile the tests and verify RED because `CoordinateStorage` and its accessors do not exist.

### Task 2: Model coordinate storage explicitly

**Files:**
- Modify: `src/coordinate_system.h`
- Modify: `src/coordinate_system.cpp`

**Interfaces:**
- Produces: `CoordinateStorage`, `GetStorage()`, `IsRelativeToOrigin()`, and optional EPSG/WKT factory arguments.

- [ ] Add `CoordinateStorage` with detailed semantic comments.
- [ ] Store the mode in `CoordinateSystem`; default it to `Absolute`.
- [ ] Extend EPSG/WKT factories without breaking existing callers.
- [ ] Compile and run the storage tests until they pass.

### Task 3: Restore transformer contracts

**Files:**
- Modify: `src/coordinate_transformer.cpp`
- Modify: `src/coordinate_transformer.h`

**Interfaces:**
- Consumes: `CoordinateSystem::IsRelativeToOrigin()`.
- Produces: correct `ToWGS84()` and `ToLocalENU()` behavior for both storage modes.

- [ ] Restore OGR conversion in `ToWGS84()`, adding source origin only for relative storage.
- [ ] Return local offsets in `ToLocalENU()` only for relative storage; use the full conversion for absolute storage.
- [ ] Remove unused `IsSourceGeographic()`.
- [ ] Run coordinate tests and verify GREEN.

### Task 4: Select storage mode at the OSGB boundary

**Files:**
- Modify: `src/tileset.cpp`

**Interfaces:**
- Consumes: OGR `IsGeographic()` and `CoordinateStorage`.
- Produces: geographic OSGB as `Absolute`, projected OSGB as `RelativeToOrigin`.

- [ ] Check CRS import results in `epsg_convert()` and `wkt_convert()`.
- [ ] Select the OSGB-specific storage mode with detailed rationale comments.
- [ ] Re-run coordinate tests and C++ syntax checks.

### Task 5: Regression verification

**Files:**
- Verify only; no planned production edits.

- [ ] Run the focused coordinate tests.
- [ ] Run syntax compilation for all changed C++ translation units.
- [ ] Run `git diff --check` on the coordinate-related files.
- [ ] Review the final diff for unrelated changes and document any environment-limited checks.

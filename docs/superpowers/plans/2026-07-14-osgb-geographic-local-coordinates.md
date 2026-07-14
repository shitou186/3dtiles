# OSGB Geographic Local Coordinates Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Preserve geographic OSGB vertices as local metre coordinates and apply ECEF placement only through the root tileset transform.

**Architecture:** Extend coordinate storage with `LocalENU`. The OSGB metadata adapter selects it for geographic EPSG/WKT while projected data retains `RelativeToOrigin` and generic callers retain `Absolute`.

**Tech Stack:** C++17, GDAL/OGR, GLM, OpenSceneGraph, CMake

## Global Constraints

- Preserve existing uncommitted changes.
- Add detailed comments to changed coordinate branches.
- Do not create a Git commit.

---

### Task 1: Add the real-data regression

**Files:**
- Modify: `tests/test_coordinate_system.cpp`

- [x] Add a test using Taoyuan origin `(121.30008672715195, 24.99351645741518, 0)` and local vertex `(84.7766, 23.2691, 108.929)`.
- [x] Require `TryToLocalENU` to preserve the local point within `1e-6` and keep it below one kilometre.
- [x] Build and run the coordinate target; verify RED because `LocalENU` is not implemented.

### Task 2: Implement LocalENU

**Files:**
- Modify: `src/coordinate_system.h`
- Modify: `src/coordinate_system.cpp`
- Modify: `src/coordinate_transformer.cpp`

- [x] Add `CoordinateStorage::LocalENU` and `IsLocalENU()` with explicit unit semantics.
- [x] Return the local point before the per-vertex OGR/ECEF path.
- [x] Run the coordinate test and verify GREEN.

### Task 3: Select LocalENU for geographic OSGB metadata

**Files:**
- Modify: `src/tileset.cpp`

- [x] Select `LocalENU` for geographic EPSG and WKT metadata.
- [x] Keep projected metadata on `RelativeToOrigin`.
- [x] Log all three storage modes and explain the OSGB-specific decision.

### Task 4: Verify the complete result

**Files:**
- Verify only

- [x] Build `_3dtile` and run all coordinate regressions.
- [x] Run `git diff --check`.
- [x] Convert `TAOYUAN-V2.1` to a fresh validation directory with `--skip-missing`.
- [x] Confirm local B3DM POSITION/bounds and ECEF-sized root translation.

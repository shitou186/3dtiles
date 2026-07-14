# OSGB Compression Size and Runtime Optimization Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Make OSGB simplification, Draco, and KTX2 adaptive so every final B3DM is no larger than the current-project baseline while preserving valid geometry, textures, coordinates, and tileset structure.

**Architecture:** Keep source OSG data immutable and build validated primitive and texture candidates in `mesh_processor`. Build baseline and optimized GLB/B3DM candidates from one loaded tile in `osgb23dtile`, validate both, and select the optimized bytes only when their complete B3DM size is not greater. Return per-worker counters through the existing Rust/C++ FFI and aggregate them once in Rust.

**Tech Stack:** C++20, Rust, OpenSceneGraph 3.6.5, tinygltf, meshoptimizer, Draco, Basis Universal/KTX2, stb_image_write, CMake/CTest, Cargo

## Global Constraints

- Implement only in `/home/shilei/study/3dtiles`; do not read from, call, modify, copy, or test against `/home/shilei/study/osgbTo3DTiles`.
- Start from the reviewed preflight baseline: `b54e605` contains the coordinate fix and `be2bb8f` contains conversion and asset-processing hardening.
- Preserve unrelated user changes. The user has explicitly authorized clear commits for this work, so commit only task-scoped files after each review checkpoint; do not push unless separately authorized.
- Keep the existing CLI flags and FFI Boolean meanings; do not add compression-quality CLI options in this phase.
- Keep JPEG quality `80`, KTX2 quality `128`, simplification ratio `0.5`, simplification error `0.01`, position quantization `14`, normal quantization `10`, and texture-coordinate quantization `12`.
- A final optimized B3DM may be selected only when it is structurally valid and `optimized_size <= baseline_size`.
- Preserve current coordinate conversion, bounding-volume placement, PagedLOD traversal, `--skip-missing`, and `error_scale` behavior.
- Compression failures are local fallbacks; invalid required source data and invalid baseline output remain hard conversion failures.
- Add detailed comments for strip winding, DrawArrays base indices, degenerate filtering, local Draco remapping, extension selection, and full-B3DM fallback decisions.

---

### Task 1: Normalize supported OSG surface primitives

**Files:**
- Modify: `src/mesh_processor.h`
- Modify: `src/mesh_processor.cpp`
- Modify: `tests/test_mesh_processor.cpp`

**Interfaces:**
- Produces: `PrimitiveConversionStatus ExtractTriangleIndices(const osg::PrimitiveSet*, std::size_t, NormalizedPrimitive&)`
- Consumed by: Tasks 2, 3, and 6

- [ ] **Step 1: Add failing topology tests**

Add test helpers that construct `DrawArrays` and all three `DrawElements` widths, then assert exact results:

```cpp
void triangle_strip_preserves_front_face_winding() {
    osg::ref_ptr<osg::DrawElementsUInt> strip =
        new osg::DrawElementsUInt(GL_TRIANGLE_STRIP);
    strip->push_back(0); strip->push_back(1);
    strip->push_back(2); strip->push_back(3);

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(strip, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 2, 1, 3}));
    assert(result.topology_changed);
}

void triangle_fan_uses_the_first_vertex_as_center() {
    osg::ref_ptr<osg::DrawElementsUInt> fan =
        new osg::DrawElementsUInt(GL_TRIANGLE_FAN);
    fan->push_back(0); fan->push_back(1);
    fan->push_back(2); fan->push_back(3);

    NormalizedPrimitive result;
    assert(ExtractTriangleIndices(fan, 4, result) ==
           PrimitiveConversionStatus::Converted);
    assert((result.indices == std::vector<std::uint32_t>{0, 1, 2, 0, 2, 3}));
}
```

Also cover:

- `GL_TRIANGLES` remains unchanged.
- `GL_QUADS` produces `{0,1,2,0,2,3}`.
- `GL_QUAD_STRIP` produces `{0,1,2,1,3,2}`.
- `DrawArrays(GL_TRIANGLE_STRIP, 5, 4)` produces global source indices `{5,6,7,7,6,8}`.
- `{0,1,2,2,2,3}` filters the degenerate strip triangles and records their count.
- An index equal to `vertex_count` returns `Invalid` with an empty output.
- `GL_LINES` returns `Unsupported` without changing source data.

- [ ] **Step 2: Build and prove RED**

Run:

```bash
cmake -S . -B /tmp/3dtiles-compression-tests \
  -DCMAKE_TOOLCHAIN_FILE=/home/shilei/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DBUILD_MESH_PROCESSOR_TESTS=ON
cmake --build /tmp/3dtiles-compression-tests --target test_mesh_processor -j2
```

Expected: compilation fails because `NormalizedPrimitive`, `PrimitiveConversionStatus`, and `ExtractTriangleIndices` do not exist.

- [ ] **Step 3: Add the public normalization contract**

Add to `mesh_processor.h`:

```cpp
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
```

Include `<cstdint>` and `<cstddef>` explicitly.

- [ ] **Step 4: Implement normalization with one shared source-index collector**

Replace the private triangles-only extractor with one implementation that:

1. Collects source indices from all supported DrawElements types.
2. Generates `first + offset` for DrawArrays.
3. Checks every source index before topology conversion.
4. Emits triangles through a helper that skips `(a == b || b == c || a == c)`.
5. Alternates strip winding using even `{i,i+1,i+2}` and odd `{i+1,i,i+2}`.
6. Returns `Invalid` for overflow, incomplete required groups, or an empty result.

Do not silently ignore trailing QUADS or odd QUAD_STRIP input; classify it as `Invalid` so the writer can retain the original primitive.

- [ ] **Step 5: Run GREEN and all focused tests**

Run:

```bash
cmake --build /tmp/3dtiles-compression-tests --target test_mesh_processor -j2
ctest --test-dir /tmp/3dtiles-compression-tests \
  --output-on-failure -R mesh_processor_regression
```

Expected: `mesh_processor_regression` passes.

- [ ] **Step 6: Review checkpoint**

Review only the three Task 1 files. Confirm exact strip winding, no source mutation, and detailed comments. After approval, commit only the Task 1 files; do not push.

---

### Task 2: Build per-primitive simplification candidates without mutating Geometry

**Files:**
- Modify: `src/mesh_processor.h`
- Modify: `src/mesh_processor.cpp`
- Modify: `tests/test_mesh_processor.cpp`

**Interfaces:**
- Consumes: `NormalizedPrimitive` from Task 1
- Produces: `PrimitiveSimplificationResult SimplifyPrimitiveCandidate(...)`
- Preserves: legacy `simplify_mesh_geometry(...)` for FBX/SHP callers

- [ ] **Step 1: Add failing independent-fallback tests**

Add:

```cpp
void primitive_simplification_does_not_modify_source_geometry() {
    osg::ref_ptr<osg::Geometry> geometry = make_grid_geometry();
    osg::PrimitiveSet* original = geometry->getPrimitiveSet(0);
    const std::size_t original_count = original->getNumIndices();

    NormalizedPrimitive normalized;
    assert(ExtractTriangleIndices(original,
           geometry->getVertexArray()->getNumElements(), normalized) !=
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
```

Add a second test with one valid grid primitive and one invalid/out-of-range primitive. Call the candidate function separately and require the valid one to be `Adopted` while the invalid one is `Invalid`; neither source primitive changes.

- [ ] **Step 2: Prove RED**

Run the Task 1 build command. Expected: compilation fails on the new result type and function.

- [ ] **Step 3: Add exact simplification result types**

Add:

```cpp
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

PrimitiveSimplificationResult SimplifyPrimitiveCandidate(
    const osg::Geometry& geometry,
    const NormalizedPrimitive& primitive,
    const SimplificationParams& params);
```

- [ ] **Step 4: Implement the candidate path**

Reuse `optimize_and_simplify_mesh`, but pass copies of the vertex/index working data. Return:

- `Disabled` when the flag is off.
- `Invalid` for mismatched/non-finite attributes or invalid indices.
- `Failed` when meshoptimizer returns an unusable result.
- `Unchanged` when the output equals the normalized input or does not reduce index count.
- `Adopted` only for a non-empty, in-range triangle list with fewer indices.

Keep `simplify_mesh_geometry` as a compatibility wrapper for existing FBX/SHP code. The OSGB writer added in Task 6 must call `SimplifyPrimitiveCandidate`, not the mutating wrapper.

- [ ] **Step 5: Run GREEN**

Run the focused mesh test and require all existing transactional simplification tests to remain green.

- [ ] **Step 6: Review checkpoint**

Confirm that a failure in one primitive cannot suppress a successful candidate for another primitive. After approval, commit only the Task 2 files; do not push.

---

### Task 3: Encode independent Draco candidates with local vertex remapping

**Files:**
- Modify: `src/mesh_processor.h`
- Modify: `src/mesh_processor.cpp`
- Modify: `tests/test_mesh_processor.cpp`

**Interfaces:**
- Consumes: final global triangle indices from Task 2
- Produces: `DracoPrimitiveResult CompressPrimitiveCandidate(...)`
- Preserves: `compress_mesh_geometry(...)` as a single-primitive compatibility wrapper

- [ ] **Step 1: Add failing remap and independence tests**

Create a Geometry with six vertices and two primitives referencing `{0,1,2}` and `{3,4,5}`. Require:

```cpp
DracoPrimitiveResult first = CompressPrimitiveCandidate(
    *geometry, {0, 1, 2}, DracoCompressionParams{});
DracoPrimitiveResult second = CompressPrimitiveCandidate(
    *geometry, {3, 4, 5}, DracoCompressionParams{});

assert(first.decision == DracoDecision::Adopted);
assert(second.decision == DracoDecision::Adopted);
assert(first.point_count == 3 && second.point_count == 3);
assert((first.source_vertex_indices == std::vector<std::uint32_t>{0,1,2}));
assert((second.source_vertex_indices == std::vector<std::uint32_t>{3,4,5}));
assert(!first.data.empty() && !second.data.empty());
assert(DracoCompressionParams{}.position_quantization_bits == 14);
```

Also test invalid indices, mismatched normal/UV arrays, a degenerate input, and a tiny candidate whose Draco payload is not smaller than its local raw payload.

- [ ] **Step 2: Prove RED**

Build `test_mesh_processor`; expect missing Draco candidate interfaces.

- [ ] **Step 3: Add candidate types**

```cpp
enum class DracoDecision {
    Adopted,
    Unsupported,
    Invalid,
    EncodeFailed,
    NoSizeBenefit,
};

struct DracoPrimitiveResult {
    DracoDecision decision = DracoDecision::Invalid;
    std::vector<unsigned char> data;
    std::vector<std::uint32_t> source_vertex_indices;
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
```

- [ ] **Step 4: Implement stable first-use remapping**

Build `source_vertex_indices` in first-use order and a global-to-local map. Copy POSITION and only correctly sized per-vertex NORMAL/TEXCOORD_0 arrays. Remap every triangle to local indices before constructing Draco faces. Compute min/max from referenced positions only.

Calculate the local raw payload using the smallest legal glTF index component plus copied attribute bytes. Return `NoSizeBenefit` when `data.size() >= raw_payload_bytes`; the complete B3DM guard in Task 7 remains authoritative for JSON/alignment overhead.

The encoder must set quantization from `DracoCompressionParams`, including 14 position bits. Add detailed comments explaining why one result cannot be reused by another glTF primitive.

- [ ] **Step 5: Keep legacy callers working**

Implement the existing `compress_mesh_geometry` as a wrapper that accepts exactly one normalized surface primitive, calls `CompressPrimitiveCandidate`, and translates the result into its legacy output arguments. Do not change FBX/SHP call sites in this task.

- [ ] **Step 6: Run GREEN and leak-sensitive repetition**

Run the focused test normally, then run it 20 times:

```bash
for run in $(seq 1 20); do
  /tmp/3dtiles-compression-tests/test_mesh_processor >/dev/null || exit 1
done
```

Expected: all runs exit zero without growing retained candidate state.

- [ ] **Step 7: Review checkpoint**

Confirm independent data, attribute IDs, 14-bit positions, and local raw-size comparison. After approval, commit only the Task 3 files; do not push.

---

### Task 4: Select JPEG/PNG or KTX2 from actual encoded sizes

**Files:**
- Modify: `src/mesh_processor.h`
- Modify: `src/mesh_processor.cpp`
- Modify: `tests/test_mesh_processor.cpp`

**Interfaces:**
- Produces: `TextureCandidateSet BuildTextureCandidates(osg::Texture*, bool)`
- Preserves: `process_texture(...)` as a compatibility wrapper

- [ ] **Step 1: Add failing deterministic selector tests**

Add a pure selection test with fabricated bytes so it does not depend on Basis compression ratios:

```cpp
void texture_selection_never_selects_a_larger_ktx2() {
    EncodedTexture standard{{1,2,3,4}, "image/jpeg", false};
    EncodedTexture larger_ktx2{{1,2,3,4,5}, "image/ktx2", true};
    EncodedTexture equal_ktx2{{1,2,3,4}, "image/ktx2", true};

    assert(SelectTextureCandidate(standard, larger_ktx2).mime_type ==
           "image/jpeg");
    assert(SelectTextureCandidate(standard, equal_ktx2).mime_type ==
           "image/ktx2");
}
```

Extend real image tests to require:

- RGBA standard candidate remains PNG.
- RGB standard candidate remains JPEG quality 80.
- `max(width,height) == 255` requests no mipmaps.
- `max(width,height) == 256` requests mipmaps.
- A failed/empty KTX2 preserves the standard candidate and MIME.

- [ ] **Step 2: Prove RED**

Build `test_mesh_processor`; expect missing candidate types and selector.

- [ ] **Step 3: Add exact texture contracts**

```cpp
struct EncodedTexture {
    std::vector<unsigned char> data;
    std::string mime_type;
    bool has_mipmaps = false;
};

struct TextureCandidateSet {
    EncodedTexture standard;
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
```

Change `compress_to_ktx2` to accept `bool generate_mipmaps` explicitly.

- [ ] **Step 4: Implement encode-once pixel preparation and adaptive selection**

Factor current RGB/RGBA packing into one validated path. Encode the standard candidate first. When enabled, encode KTX2 with quality 128 and `generate_mipmaps = max(width,height) >= 256`; select it only when valid and no larger than standard.

Retain the process-wide Basis mutex and `cFlagThreaded`. Do not hold the mutex while encoding JPEG/PNG or updating statistics. Validate the 12-byte KTX2 signature before selection.

Estimated standard GPU bytes are `width * height * 4` plus one third when mipmaps exist. Mark KTX2 memory as an estimate; do not use the estimate in size selection.

- [ ] **Step 5: Preserve compatibility**

Make `process_texture` call `BuildTextureCandidates` and return `selected`. Existing FBX/SHP behavior remains callable, while OSGB Task 6 consumes both cached candidates.

- [ ] **Step 6: Run GREEN including concurrency**

Run `mesh_processor_regression` and keep the existing concurrent KTX2 test enabled.

- [ ] **Step 7: Review checkpoint**

Confirm alpha preservation, exact byte comparison, the 256-pixel mip threshold, and MIME-driven selection. After approval, commit only the Task 4 files; do not push.

---

### Task 5: Add glTF/B3DM structural validation and pure candidate selection

**Files:**
- Create: `src/gltf_validation.h`
- Create: `src/gltf_validation.cpp`
- Create: `tests/test_gltf_validation.cpp`
- Modify: `src/osgb_conversion_utils.h`
- Modify: `src/osgb_conversion_utils.cpp`
- Modify: `tests/test_osgb_conversion_utils.cpp`
- Modify: `CMakeLists.txt`

**Interfaces:**
- Produces: `gltf_validation::ValidateModel`, `WrapGlbAsB3dm`, `IsValidB3dm`, `ChooseB3dmCandidate`
- Consumed by: Tasks 6 and 7

- [ ] **Step 1: Add failing byte-level B3DM tests**

Extend utility tests with a minimal valid 24-byte GLB: a 12-byte GLB header followed by an 8-byte JSON chunk header and the padded JSON payload `{}  `. The JSON chunk length is 4 and its little-endian chunk type is `0x4E4F534A` (`JSON`). Build it explicitly and assert:

```cpp
std::string glb;
AppendLe32(glb, 0x46546C67u);  // glTF magic
AppendLe32(glb, 2u);           // GLB version
AppendLe32(glb, 24u);          // Complete GLB byte length
AppendLe32(glb, 4u);           // Padded JSON chunk byte length
AppendLe32(glb, 0x4E4F534Au);  // JSON chunk type
glb.append("{}  ");
assert(glb.size() == 24);
std::string b3dm;
assert(osgb_utils::WrapGlbAsB3dm(glb, b3dm));
assert(osgb_utils::IsValidB3dm(b3dm));
assert(osgb_utils::ChooseB3dmCandidate(b3dm, b3dm) ==
       osgb_utils::B3dmCandidateChoice::Optimized);
```

Corrupt B3DM magic, declared length, feature-table length, GLB offset, embedded GLB magic, and embedded GLB length one at a time. Also corrupt the required first chunk type away from `JSON`, set its declared chunk length to an invalid padded length, and use an overflowing or oversized JSON/BIN chunk length whose computed end falls outside the embedded GLB range. Require `IsValidB3dm` to reject each case using checked range arithmetic. Require an invalid baseline to return `InvalidBaseline`, an invalid/larger optimized candidate to return `Baseline`, and a valid equal/smaller candidate to return `Optimized`.

- [ ] **Step 2: Add failing model-reference tests**

Create a minimal `tinygltf::Model` and test invalid buffer indices, bufferView byte ranges, accessor bufferViews, primitive accessor indices, Draco bufferView references, and BasisU source indices. The valid model must pass with an empty error string.

- [ ] **Step 3: Prove RED**

Build the two utility test targets; expect missing interfaces.

- [ ] **Step 4: Implement byte-level utilities**

Add:

```cpp
enum class B3dmCandidateChoice { InvalidBaseline, Baseline, Optimized };

bool WrapGlbAsB3dm(std::string_view glb, std::string& output) noexcept;
bool IsValidB3dm(std::string_view buffer) noexcept;
B3dmCandidateChoice ChooseB3dmCandidate(
    std::string_view baseline,
    std::string_view optimized) noexcept;
```

Use explicit little-endian reads/writes and checked subtraction before every range calculation. `ChooseB3dmCandidate` must validate the baseline first, then choose optimized only when valid and `optimized.size() <= baseline.size()`.

- [ ] **Step 5: Implement in-memory tinygltf validation**

Add:

```cpp
namespace gltf_validation {
bool ValidateModel(const tinygltf::Model& model, std::string& error);
}
```

Validate buffers, bufferViews, accessors, mesh primitive indices/attributes, image bufferViews, texture sources, and the two compression extensions. Return the first precise path such as `meshes[0].primitives[1].extensions.KHR_draco_mesh_compression.bufferView` in `error`.

- [ ] **Step 6: Register and run focused tests**

Add `test_gltf_validation` under `BUILD_MESH_PROCESSOR_TESTS`; include tinygltf headers but do not define `TINYGLTF_IMPLEMENTATION` in this target because validation only inspects model objects.

Run:

```bash
cmake --build /tmp/3dtiles-compression-tests \
  --target test_osgb_conversion_utils test_gltf_validation -j2
ctest --test-dir /tmp/3dtiles-compression-tests --output-on-failure \
  -R 'osgb_conversion_utils_regression|gltf_validation_regression'
```

- [ ] **Step 7: Review checkpoint**

Confirm all byte ranges are overflow-safe and no external validator/project is required. After approval, commit only the Task 5 files; do not push.

---

### Task 6: Integrate per-primitive candidates into the OSGB glTF writer

**Files:**
- Modify: `src/osgb23dtile.cpp`
- Modify: `tests/test_mesh_processor.cpp`

**Interfaces:**
- Consumes: Tasks 1-5 interfaces
- Produces internally: one independent `PreparedPrimitive` and optional `DracoPrimitiveResult` per glTF primitive

- [ ] **Step 1: Add a mixed-primitive serialization regression**

Add a focused writer helper test seam that accepts an OSG Geometry and returns a `tinygltf::Model` without loading a file. Build one Geometry containing a Triangle Strip and Triangle Fan, enable simplification and Draco, and require:

- Two glTF primitives remain in the same order.
- Each compressed primitive has a different Draco bufferView.
- Each primitive's extension attribute IDs match its own result.
- No shared `DracoState` is reused.
- If one primitive is invalid, only it follows the original uncompressed path.

Keep this seam in the current project; do not introduce an external fixture.

- [ ] **Step 2: Prove RED**

Build the new regression target or the extended focused target. Expected: current whole-Geometry Draco path rejects multiple primitives.

- [ ] **Step 3: Replace whole-Geometry optimization in `write_osgGeometry`**

For each `osg::PrimitiveSet`:

1. Call `ExtractTriangleIndices`.
2. If surface normalization succeeds, optionally call `SimplifyPrimitiveCandidate`.
3. Use simplified global indices only when decision is `Adopted`.
4. Optionally call `CompressPrimitiveCandidate` for that one index vector.
5. Pass the original primitive, selected triangle indices, and that primitive's Draco result to the writer.

Do not call `simplify_mesh_geometry(g, ...)` or `compress_mesh_geometry(g, ...)` from the OSGB path after this change.

- [ ] **Step 4: Make primitive serialization state local**

Replace the shared `DracoState` with a local state constructed inside the primitive loop. Append a Draco bufferView only for `DracoDecision::Adopted`. Build placeholder accessors from `point_count`, `position_min/max`, and that result's attributes.

When no Draco result is selected:

- Write simplified/normalized indices with glTF mode `TRIANGLES` if simplification was adopted.
- Otherwise preserve the original primitive mode and original DrawArrays/DrawElements behavior.

Track `has_draco_mesh` as an OR of actually serialized primitive extensions.

- [ ] **Step 5: Validate the model before serialization**

Call `gltf_validation::ValidateModel(model, error)` after all buffers, images, textures, and extensions are complete and before `WriteGltfSceneToStream`. A validation failure makes the optimized GLB candidate invalid; the baseline path remains available in Task 7.

- [ ] **Step 6: Run focused tests and full C++ build**

Run all `/tmp/3dtiles-compression-tests` tests, then:

```bash
VCPKG_ROOT=/home/shilei/vcpkg cargo build
```

Expected: all tests and the complete `_3dtile` debug build pass.

- [ ] **Step 7: Review checkpoint**

Inspect every primitive loop and extension declaration. Confirm local fallback and no duplicate/shared Draco state. After approval, commit only the Task 6 files; do not push.

---

### Task 7: Reuse one loaded tile, cache texture candidates, and enforce complete-B3DM size

**Files:**
- Modify: `src/osgb23dtile.cpp`
- Modify: `src/osgb_conversion_utils.h`
- Modify: `src/osgb_conversion_utils.cpp`
- Modify: `tests/test_osgb_conversion_utils.cpp`

**Interfaces:**
- Produces internally: `LoadedOsgTile`, `GlbBuildOptions`, and `TextureCandidateCache`
- Uses: `ChooseB3dmCandidate` from Task 5

- [ ] **Step 1: Add a failing exact-size selection integration test**

Build a deterministic baseline B3DM and two optimized candidates: one byte smaller and one byte larger while remaining structurally valid. Require the smaller candidate to be emitted byte-for-byte and the larger candidate to emit the baseline byte-for-byte. Also assert the chosen tile box is always the baseline MeshInfo box.

- [ ] **Step 2: Prove RED**

Run the focused integration test. Expected: the current code creates only one GLB/B3DM and has no complete-candidate guard.

- [ ] **Step 3: Split loading from GLB construction**

Introduce internal types in `osgb23dtile.cpp`:

```cpp
struct GlbBuildOptions {
    bool enable_texture_compress = false;
    bool enable_simplify = false;
    bool enable_draco = false;
    bool enable_unlit = true;
};

struct LoadedOsgTile {
    osg::ref_ptr<osg::Node> root;
    std::vector<osg::Geometry*> geometries;
    std::vector<osg::Texture*> textures;
    std::map<osg::Geometry*, osg::Texture*> texture_map;
};

using TextureCandidateCache =
    std::unordered_map<const osg::Image*, TextureCandidateSet>;
```

`LoadOsgTile` performs `readNodeFiles`, `InfoVisitor`, and `SmoothingVisitor` exactly once. `BuildGlbFromLoadedTile` treats the loaded arrays as immutable and accepts build options plus a per-tile texture cache.

- [ ] **Step 4: Cache standard and selected texture bytes**

Key the cache by `osg::Image*`, whose lifetime is owned by `LoadedOsgTile::root`. The first request calls `BuildTextureCandidates`; baseline construction always uses `.standard`, and optimized construction uses `.selected` only when the texture flag is on. Never hold cached references after the tile function returns.

- [ ] **Step 5: Build and select complete candidates**

Refactor `osgb2b3dm_buf`:

1. Load once.
2. Build the baseline GLB with all three optimization flags false.
3. Wrap and validate the baseline B3DM.
4. If no optimization flag is enabled, return baseline immediately.
5. Build the optimized GLB using the requested flags and the same loaded tile/cache.
6. Wrap and validate optimized B3DM.
7. Call `ChooseB3dmCandidate` and move only the chosen string into `b3dm_buf`.
8. Always assign `tile_box` from baseline MeshInfo.

If the optimized build fails, treat it as a recoverable candidate failure and return the valid baseline. If baseline build/validation fails, return false.

- [ ] **Step 6: Run tests and complete build**

Run all focused tests and `VCPKG_ROOT=/home/shilei/vcpkg cargo build`.

- [ ] **Step 7: Review checkpoint**

Confirm no temporary B3DM files, no second OSGB read, cache lifetime is per tile, and the final comparison is on complete aligned B3DM bytes. After approval, commit only the Task 7 files; do not push.

---

### Task 8: Aggregate compression statistics through the existing Rust/C++ FFI

**Files:**
- Create: `src/compression_stats.h`
- Modify: `src/osgb23dtile.cpp`
- Modify: `src/osgb.rs`
- Modify: `tests/test_osgb_conversion_utils.cpp`

**Interfaces:**
- Produces: matching C++ `CompressionStatsC` and Rust `CompressionStats` layouts
- Changes internally: appends one output pointer to `osgb23dtile_path`; CLI remains unchanged

- [ ] **Step 1: Add failing merge/layout tests**

Define a C-compatible all-`uint64_t` record with these fields, in this exact order:

```text
baseline_b3dm_bytes, final_b3dm_bytes, peak_candidate_bytes,
tiles_total, tiles_optimized, tiles_baseline_fallback,
primitives_total, topologies_converted,
simplify_attempted, simplify_adopted,
draco_attempted, draco_adopted, draco_unsupported,
draco_invalid, draco_encode_failed, draco_no_size_benefit,
jpeg_count, jpeg_bytes, png_count, png_bytes,
ktx2_count, ktx2_bytes,
estimated_standard_texture_bytes, estimated_selected_texture_bytes
```

Add a C++ merge test checking sums for every additive field and max behavior for `peak_candidate_bytes`. Add a Rust unit test that checks `size_of::<CompressionStats>() == 24 * size_of::<u64>()` and merge semantics.

- [ ] **Step 2: Prove RED**

Run the C++ utility target and `cargo test osgb::tests::compression_stats`; expect missing types.

- [ ] **Step 3: Implement the C-compatible record**

In C++ use a standard-layout struct with zero defaults plus `MergeFrom`. Add `static_assert(std::is_standard_layout_v<CompressionStatsC>)` and `static_assert(sizeof(CompressionStatsC) == 24 * sizeof(std::uint64_t))`.

In Rust use:

```rust
#[repr(C)]
#[derive(Clone, Copy, Debug, Default)]
struct CompressionStats {
    // Fields appear in exactly the C++ order above.
}
```

Implement `merge_from` using checked/saturating addition for byte/count totals and `max` for the peak.

- [ ] **Step 4: Collect stats without shared mutable C++ state**

Create one local stats record per `osgb23dtile_path` call and pass it down `do_tile_job`. Update it only from that worker. Fill the caller-provided output record before every C FFI return, including error returns, using an RAII export guard so exceptions cannot skip the copy.

Count only final selected JPEG/PNG/KTX2 bytes in format totals. Track candidate attempts and reasons separately. Set `peak_candidate_bytes` to the maximum `baseline.size() + optimized.size()` observed for a tile.

- [ ] **Step 5: Aggregate once in Rust**

Append `stats: *mut CompressionStats` to the Rust FFI declaration and C++ function. Each Rayon worker passes a local zeroed record inside `TileResult`. The receiver loop merges records on its single thread. Measure whole-batch elapsed time with `std::time::Instant` and log one final summary after all worker results have been received.

The summary must include bytes and percentages, primitive/Draco/simplification counts, texture formats, fallback tile count, peak candidate bytes, elapsed time, and texture memory fields labeled `estimated`.

- [ ] **Step 6: Run C++, Rust, and build verification**

Run:

```bash
ctest --test-dir /tmp/3dtiles-compression-tests --output-on-failure
VCPKG_ROOT=/home/shilei/vcpkg cargo test compression_stats
VCPKG_ROOT=/home/shilei/vcpkg cargo build
```

Expected: tests and complete build pass, with no C/Rust layout warnings.

- [ ] **Step 7: Review checkpoint**

Confirm no process-global stats, no data race across Rayon workers, and no CLI change. After approval, commit only the Task 8 files; do not push.

---

### Task 9: Complete regression and TAOYUAN-V2.1 acceptance

**Files:**
- Modify: `README_3DTILES.MD`
- Verify only: all implementation and test files from Tasks 1-8

**Interfaces:**
- Consumes: completed adaptive pipeline
- Produces: reproducible current-project-only validation evidence

- [ ] **Step 1: Document the adaptive semantics**

Update the three CLI flag descriptions to state:

- Unsupported or failed primitive optimization falls back locally.
- KTX2 is selected only when its encoded bytes are no larger than JPEG/PNG.
- Final optimized B3DM falls back to the current-project baseline when larger or invalid.
- Conversion may take longer and use up to two B3DM candidates of peak memory per tile.

- [ ] **Step 2: Run all focused tests from a fresh build directory**

Run:

```bash
cmake -S . -B /tmp/3dtiles-compression-tests-final \
  -DCMAKE_TOOLCHAIN_FILE=/home/shilei/vcpkg/scripts/buildsystems/vcpkg.cmake \
  -DBUILD_COORDINATE_TESTS=ON \
  -DBUILD_MESH_PROCESSOR_TESTS=ON
cmake --build /tmp/3dtiles-compression-tests-final -j2
ctest --test-dir /tmp/3dtiles-compression-tests-final --output-on-failure
VCPKG_ROOT=/home/shilei/vcpkg cargo test
VCPKG_ROOT=/home/shilei/vcpkg cargo build
git diff --check
```

Expected: all tests/builds pass and `git diff --check` prints no errors.

- [ ] **Step 3: Ensure fresh acceptance destinations**

Run:

```bash
test ! -e /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline
test ! -e /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized
```

Expected: both commands exit zero. If either path exists, stop and choose a new explicit suffix; do not delete an existing output without user approval.

- [ ] **Step 4: Generate the current-project baseline**

Run:

```bash
./target/debug/_3dtile \
  -f osgb \
  -i /home/shilei/source-data/osgb/TAOYUAN-V2.1 \
  -o /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline \
  --skip-missing
```

Expected: exit zero, with missing PagedLOD files explicitly skipped.

- [ ] **Step 5: Generate the optimized output**

Run:

```bash
./target/debug/_3dtile \
  -f osgb \
  -i /home/shilei/source-data/osgb/TAOYUAN-V2.1 \
  -o /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized \
  --enable-draco \
  --enable-texture-compress \
  --enable-simplify \
  --skip-missing
```

Expected: exit zero and one aggregate compression summary.

- [ ] **Step 6: Compare counts and total bytes**

Run for each output:

```bash
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline \
  -type f -name '*.b3dm' -printf '%s\n' | awk '{sum += $1} END {print NR, sum}'
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized \
  -type f -name '*.b3dm' -printf '%s\n' | awk '{sum += $1} END {print NR, sum}'
du -sb \
  /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline \
  /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized
```

Expected: equal B3DM counts; optimized B3DM total and optimized directory total are not greater.

- [ ] **Step 7: Check every matching B3DM and tileset structure**

Run:

```bash
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline \
  -type f -name '*.b3dm' -printf '%P\\t%s\\n' | sort > /tmp/taoyuan-baseline-b3dm.tsv
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized \
  -type f -name '*.b3dm' -printf '%P\\t%s\\n' | sort > /tmp/taoyuan-optimized-b3dm.tsv
cut -f1 /tmp/taoyuan-baseline-b3dm.tsv > /tmp/taoyuan-baseline-names.txt
cut -f1 /tmp/taoyuan-optimized-b3dm.tsv > /tmp/taoyuan-optimized-names.txt
cmp /tmp/taoyuan-baseline-names.txt /tmp/taoyuan-optimized-names.txt
awk -F '\\t' '
  NR == FNR { baseline[$1] = $2; next }
  $2 > baseline[$1] { print "larger:", $1, baseline[$1], $2; failed = 1 }
  END { exit failed }
' /tmp/taoyuan-baseline-b3dm.tsv /tmp/taoyuan-optimized-b3dm.tsv
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline \
  -type f -name 'tileset.json' -printf '%P\\n' | sort > /tmp/taoyuan-baseline-tilesets.txt
find /home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized \
  -type f -name 'tileset.json' -printf '%P\\n' | sort > /tmp/taoyuan-optimized-tilesets.txt
cmp /tmp/taoyuan-baseline-tilesets.txt /tmp/taoyuan-optimized-tilesets.txt
while IFS= read -r relative; do
  cmp \
    "/home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-baseline/$relative" \
    "/home/shilei/source-data/3dtiles/TAOYUAN-V2.1-validation-20260714-optimized/$relative" \
    || exit 1
done < /tmp/taoyuan-baseline-tilesets.txt
```

Expected: no per-file size violation and byte-identical current-project tileset JSON, proving equal content URIs, hierarchy, transforms, geometric errors, and bounding volumes.

- [ ] **Step 8: Perform visual and structural smoke checks**

Open the optimized tileset with the repository's existing 3D Tiles viewer and inspect near/far LODs, seams, textures with and without alpha, and tiles that logged local fallbacks. Confirm no broken model, missing texture, visible new crack, invalid GLB/B3DM, or extension error.

- [ ] **Step 9: Final review checkpoint**

Summarize test commands, byte totals, compression adoption/fallback counts, elapsed time, and peak candidate memory. List any remaining limitation explicitly. After approval, commit only the Task 9 documentation change; do not push.

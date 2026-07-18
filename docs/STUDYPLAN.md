# 3DTiles 代码库学习路线图 ✅ 已完成

> 目标：系统性理解这个 Rust + C++ 混合栈 3D Tiles 转换工具的完整架构和数据流
> 背景：Rust 和 C++/OSG 都不太熟，纯学习/研究目的
> 策略：主干优先，从 OSGB 管线全流程入手，逐层深入各子系统
> 状态：全部 17 个学习任务已完成

---

## 总体架构概览（先看全貌）

### 核心文件清单

| 层级         | 文件             | 职责                                              |
| ------------ | ---------------- | ------------------------------------------------- |
| **入口**     | `src/main.rs`    | CLI 解析、metadata.xml 读取、坐标初始化、格式分发 |
| **FFI 边界** | `src/common.rs`  | Rust→C 字符串转换                                 |
| **FFI 边界** | `src/fun_c.rs`   | 双向 FFI：geoid 函数声明 + write_file/mkdirs 导出 |
| **FFI 边界** | `src/extern.h`   | C++ 侧 FFI 声明、日志宏、共享结构体               |
| **构建**     | `build.rs`       | Cargo 构建脚本，调用 CMake 编译 C++ 静态库        |
| **构建**     | `CMakeLists.txt` | C++ 静态库 `_3dtile` + 测试目标                   |

### Rust/C++ 分工原则

```
Rust 负责：CLI、并行（rayon）、文件 I/O、tileset JSON 组装
C++ 负责：OSG 场景图读取、几何处理、glTF 序列化、坐标转换
FFI 方向：
  - Rust → C++：osgb23dtile_path()、transform_c()、坐标初始化函数
  - C++ → Rust：write_file()、mkdirs()（Rust 实现，C++ 调用）
```

### 学习任务 T0：理解构建系统和 FFI 边界

**关键文件**：

- `build.rs:1-200` — 看 Linux 分支如何调用 CMake、链接哪些库
- `CMakeLists.txt:1-100` — 看静态库的源文件列表和 vcpkg 集成
- `src/extern.h:1-100` — 看 C++ 导出了哪些函数给 Rust
- `src/fun_c.rs:1-80` — 看 Rust 导出了哪些函数给 C++
- `src/common.rs:1-30` — 看唯一的 Rust→C 字符串辅助函数

**要回答的问题**：

1. build.rs 如何根据平台选择编译策略？
2. C++ 静态库链接了哪些第三方库（vcpkg）？
3. FFI 边界用什么类型传递数据（C 字符串、repr(C) 结构体、malloc 缓冲区）？
4. C++ 异常如何不跨过 FFI 边界？

---

## 第一阶段：OSGB 管线全流程（主干）

这是整个项目最核心、最复杂的数据流。理解它就理解了 80% 的架构。

### 学习任务 T1：CLI 入口和元数据解析

**关键文件**：`src/main.rs`
**关键函数**：

- `main()` — 设置 OSG/GDAL/PROJ 环境变量，构建 clap CLI
- `convert_osgb()` — OSGB 转换入口，读 metadata.xml，初始化坐标系
- `ModelMetadata` — serde 结构体，解析 SRS 和 SRSOrigin

**数据流**：

```
CLI 参数 --input/--output/--format/--config
    → 读取 <input>/metadata.xml
    → 解析 SRS（坐标系标识）和 SRSOrigin（原点偏移）
    → 根据 SRS 类型调用 enu_init() / epsg_convert() / wkt_convert()
    → 调用 osgb::osgb_batch_convert()
```

**要回答的问题**：

1. metadata.xml 的 SRS 字段有哪几种取值？分别对应什么坐标系？
2. SRSOrigin 的 x,y,z 偏移如何影响后续坐标转换？
3. `--config` JSON 文件支持哪些参数？

### 学习任务 T2：Rust 并行调度

**关键文件**：`src/osgb.rs`
**关键函数**：

- `osgb_batch_convert()` — 扫描 tile 目录，rayon 并行处理
- `TileResult` — 每个 tile 的输出（JSON、包围盒、压缩统计）
- `CompressionStats` / `CompressionStatsAccumulator` — 统计聚合

**数据流**：

```
扫描 <input>/Data/ 下的 Tile_XX/ 目录
    → rayon::par_iter() 并行处理每个 tile
    → 每个 worker 调用 FFI: osgb23dtile_path()
    → 通过 mpsc channel 返回 TileResult
    → 排序、计算根包围盒、组装根 tileset.json
    → 写入所有 tileset.json 文件
```

**要回答的问题**：

1. rayon 并行粒度是什么？一个 tile 一个 worker？
2. CompressionStats 的 24 个字段分别跟踪什么？
3. 根 tileset.json 的 transform 矩阵如何计算？

### 学习任务 T3：C++ 核心 — OSGB 场景图遍历

**关键文件**：`src/osgb23dtile.cpp`
**关键类/函数**：

- `InfoVisitor`（继承 osg::NodeVisitor）— 遍历 OSGB 场景图
  - `apply(osg::Geometry&)` — 收集几何体到 geometry_array
  - `apply(osg::PagedLOD&)` — 收集子节点文件名
- `osg_tree` — 递归树节点（包围盒、几何误差、子节点）
- `get_all_tree()` — 递归读取 OSGB 文件构建完整树
- `LoadOsgTile()` — 加载单个 OSGB 文件，运行 InfoVisitor

**数据流**：

```
OSGB 文件 → OSG readNodeFiles
    → InfoVisitor 遍历场景图
    → 收集 PagedLOD 几何体 + 纹理
    → 可选：CoordinateTransformer 坐标纠正（8 点仿射变换）
    → 构建 osg_tree 层级结构
```

**要回答的问题**：

1. InfoVisitor 如何区分 PagedLOD 几何体和其他几何体？
2. 坐标纠正的 8 点仿射变换是什么原理？为什么用 Eigen SVD？
3. SmoothingVisitor 做了什么？

### 学习任务 T4：C++ 核心 — GLB 构建

**关键文件**：`src/osgb23dtile.cpp`（BuildGlbFromLoadedTile 函数）、`src/osgb_gltf_writer.cpp`
**关键函数**：

- `BuildGlbFromLoadedTile()` — 构建完整 tinygltf Model
- `osgb_gltf_writer::WriteGeometry()` — 将 OSG Geometry 转为 glTF primitive
- `BuildTextureCandidates()` — 纹理候选构建
- `gltf_validation::ValidateModel()` — 模型校验

**数据流**：

```
LoadedOsgTile（几何体 + 纹理）
    → 遍历每个 Geometry:
        → WriteGeometry():
            → ExtractTriangleIndices()（strip/fan/quads → triangles）
            → 可选：SimplifyPrimitiveCandidate()
            → 可选：CompressPrimitiveCandidate()
            → TryAddDracoPrimitive() 或 AddBaselineAttributes()
    → 遍历每个 Texture:
        → BuildTextureCandidates()（PNG/JPEG + 可选 KTX2）
        → SelectTextureCandidate()
    → 构建 materials、nodes、scenes、extensions
    → ValidateModel()
    → tinygltf 序列化为 GLB
```

**要回答的问题**：

1. tinygltf 的 Model 结构和 glTF 2.0 规范的对应关系是什么？
2. KHR_draco_mesh_compression 扩展如何在 glTF 中声明？
3. 为什么 primitive 级别需要事务性回滚？

### 学习任务 T5：C++ 核心 — B3DM 打包和候选选择

**关键文件**：`src/osgb_conversion_utils.cpp`
**关键函数**：

- `BuildAndSelectB3dm()` — 编排 baseline + optimized 双候选
- `BuildB3dmFromGlb()` — GLB 包装为 B3DM（28 字节头 + feature JSON + GLB）
- `ChooseB3dmCandidate()` — baseline 必须有效，optimized 有效且更小才胜出
- `SelectCompleteB3dm()` — 选择最终候选

**数据流**：

```
LoadOsgTile()（只读一次）
    → Build baseline GLB（所有优化关闭）
    → WrapGlbAsB3dm() → baseline B3DM
    → Build optimized GLB（开启 draco/simplify/ktx2）
    → WrapGlbAsB3dm() → optimized B3DM
    → SelectCompleteB3dm():
        baseline 必须有效
        optimized 有效 && size <= baseline → 选 optimized
        否则 → 选 baseline
    → BuildFinalTileCompressionStats()
```

**要回答的问题**：

1. B3DM 的二进制格式是什么？28 字节头包含哪些字段？
2. 为什么 baseline 必须有效但 optimized 可以失败？
3. 选择策略为什么是 `<=` 而不是 `<`？

### 学习任务 T6：C++ 核心 — Tile 树构建和 tileset JSON

**关键文件**：`src/osgb23dtile.cpp`（do_tile_job、extend_tile_box、calc_geometric_error、encode_tile_json）
**关键函数**：

- `do_tile_job()` — 深度优先遍历 osg_tree，逐节点转换 B3DM
- `extend_tile_box()` — 自底向上传播子节点包围盒
- `calc_geometric_error()` — 深度优先计算几何误差
- `encode_tile_json()` — 生成 per-tile tileset JSON

**数据流**：

```
osg_tree（深度优先遍历）
    → 对每个节点:
        → LoadOsgTile() 加载 OSGB
        → osgb2b3dm_buf() → BuildAndSelectB3dm()
        → write_file()（FFI 回调 Rust）
        → 递归处理子节点
    → extend_tile_box()（子包围盒合并到父）
    → calc_geometric_error()（叶节点 = max(extent)/2，父 = max(子) * error_scale）
    → encode_tile_json()（boundingVolume.box + geometricError + content.uri）
```

**要回答的问题**：

1. geometric_error 的计算公式和 error_scale 参数的关系？
2. tileset.json 的 boundingVolume.box 是什么格式（center + half-axes）？
3. max_lvl 参数如何控制树的深度？

---

## 第二阶段：压缩优化子系统

### 学习任务 T7：拓扑归一化

**关键文件**：`src/mesh_processor.cpp`（ExtractTriangleIndices）、`src/mesh_processor.h`
**关键概念**：

- `NormalizedPrimitive` — 归一化后的三角形索引流
- 支持的输入拓扑：GL_TRIANGLES、GL_TRIANGLE_STRIP、GL_TRIANGLE_FAN、GL_QUADS、GL_QUAD_STRIP、DrawArrays
- 退化三角形过滤、strip 旋向校正

**要回答的问题**：

1. Triangle Strip 的旋向如何确定？为什么需要校正？
2. DrawArrays 模式如何转换为索引三角形？
3. 退化三角形的判断标准是什么？

### 学习任务 T8：Meshoptimizer 简化

**关键文件**：`src/mesh_processor.cpp`（SimplifyPrimitiveCandidate、optimize_and_simplify_mesh）
**关键概念**：

- `SimplificationParams` — target_error=0.01, target_ratio=0.5
- `SimplificationDecision` — Adopted/Unchanged/Invalid/Failed
- 使用 `meshopt_simplifyWithAttributes()`（属性感知简化）
- 只操作副本，不修改源 OSG Geometry

**要回答的问题**：

1. target_error 和 target_ratio 如何共同控制简化程度？
2. 为什么选择 meshopt_simplifyWithAttributes 而不是 meshopt_simplify？
3. 简化结果的采纳条件是什么（严格少于原始且不同）？

### 学习任务 T9：Draco 压缩

**关键文件**：`src/mesh_processor.cpp`（CompressPrimitiveCandidate）、`src/osgb_gltf_writer.cpp`（TryAddDracoPrimitive）
**关键概念**：

- `DracoCompressionParams` — position 14bit, normal 10bit, texcoord 12bit
- `DracoDecision` — Adopted/Unsupported/Invalid/EncodeFailed/NoSizeBenefit
- 局部顶点重映射（global_to_local）
- 编码后与原始大小比较，只在更小时采纳
- TryAddDracoPrimitive 的事务性回滚机制

**要回答的问题**：

1. 为什么需要 global_to_local 顶点重映射？
2. Draco 编码器的 speed options (5,5) 代表什么？
3. 事务性回滚具体回滚了哪些 tinygltf 对象？

### 学习任务 T10：KTX2 纹理压缩

**关键文件**：`src/mesh_processor.cpp`（BuildTextureCandidates、compress_to_ktx2、SelectTextureCandidate）
**关键概念**：

- Basis Universal ETC1S 格式，quality 128
- Mipmap 生成条件：max(width, height) >= 256
- 进程级 mutex（g_basisu_mutex）序列化编码
- 标准候选（PNG/JPEG）vs KTX2 候选，字节级比较选择
- 纹理缓存（TextureCandidateCache）跨 baseline/optimized 共享

**要回答的问题**：

1. ETC1S 和 UASTC 格式有什么区别？为什么选择 ETC1S？
2. 为什么 Basis Universal 需要进程级 mutex？
3. BGR/BGRA 格式如何归一化为 RGB/RGBA？

### 学习任务 T11：压缩统计和汇总

**关键文件**：`src/compression_stats.h`、`src/osgb.rs`（CompressionStats 部分）
**关键概念**：

- C++ `CompressionStatsC`（24 个 uint64_t，static_assert 标准布局）
- Rust `CompressionStats`（repr(C)，字段顺序完全对应）
- `CompressionStatsExportGuard`（RAII，异常安全导出）
- `BuildFinalTileCompressionStats()`（合并 baseline/optimized 统计）
- 饱和算术（SaturatingAdd）防止溢出

**要回答的问题**：

1. 24 个统计字段分别跟踪什么指标？
2. baseline 被选中时，optimized 的统计是否保留？
3. 为什么需要饱和算术？

---

## 第三阶段：坐标系统

### 学习任务 T12：坐标系抽象

**关键文件**：`src/coordinate_system.cpp/.h`
**关键概念**：

- `CoordinateType` — LocalCartesian / ENU / EPSG / WKT
- `CoordinateStorage` — Absolute / RelativeToOrigin / LocalENU
- `GeoReference` — lon, lat, height, datum
- `UpAxis` — Y_UP(glTF) / Z_UP(OSGB)

**要回答的问题**：

1. RelativeToOrigin 存储模式是什么意思？
2. 为什么 glTF 用 Y-up 而 OSGB 用 Z-up？
3. LocalCartesian 和 ENU 的区别是什么？

### 学习任务 T13：坐标转换引擎

**关键文件**：`src/coordinate_transformer.cpp/.h`
**关键概念**：

- `CoordinateTransformer` — 线程安全（mutex 保护 OGR 调用）
- `TryToLocalENU()` — 源坐标 → 本地 ENU
- `TryToWGS84()` — 源坐标 → WGS84
- `CalcEnuToEcefMatrix()` — ENU→ECEF 4x4 矩阵
- `ApplyGeoidCorrection()` — 大地水准面高度校正

**数据流**：

```
EPSG/WKT 源坐标
    → 恢复 RelativeToOrigin（加回原点偏移）
    → OGR 坐标转换（源 CRS → WGS84）
    → 大地水准面校正（正高 → 椭球高）
    → WGS84 → ECEF
    → ECEF → 本地 ENU
```

**要回答的问题**：

1. OGR 坐标转换为什么需要 mutex 保护？
2. Bowring 方法（ECEF→大地坐标）的精度如何？
3. EGM96 和 EGM2008 大地水准面模型有什么区别？

### 学习任务 T14：OSGB 坐标纠正

**关键文件**：`src/osgb23dtile.cpp`（InfoVisitor::apply(Geometry&)）
**关键概念**：

- 8 控制点仿射变换（包围盒 8 角）
- 通过 TryToLocalENU 变换每个控制点
- 最小二乘法求解仿射矩阵（Eigen SVD）
- 对所有顶点应用变换

**要回答的问题**：

1. 为什么不直接对每个顶点做坐标转换，而用仿射近似？
2. 什么情况下这个近似会不够精确？
3. 为什么需要 8 个控制点（6 自由度仿射只需要 6 个）？

---

## 第四阶段：FBX 管线

### 学习任务 T15：FBX 加载和场景图构建

**关键文件**：`src/fbx.cpp/.h`
**关键概念**：

- `FBXLoader` — 使用 ufbx 库加载 FBX
- 三级去重：materialCache（指针）、materialHashCache（内容哈希）、geometryHashCache（几何哈希）
- `MeshPool` — 收集所有唯一网格的实例信息
- 纹理处理：嵌入式纹理（stb_image from memory）+ 文件纹理

**要回答的问题**：

1. ufbx 库和 Autodesk FBX SDK 有什么区别？
2. 三级去重如何处理同一网格的不同材质实例？
3. FBX 的 PBR 材质模型如何映射到 glTF？

### 学习任务 T16：FBX 分块和 tileset 生成

**关键文件**：`src/FBXPipeline.cpp/.h`
**关键概念**：

- `FBXPipeline` — 八叉树分块引擎
- 离群点检测（>10km 或 >20x 平均距离）
- 八叉树递归分割（maxDepth / maxItemsPerLeaf）
- B3DM（合并实例）vs I3DM（实例化渲染）
- LOD 链生成（lodRatios 默认 [1.0, 0.5, 0.25]）

**要回答的问题**：

1. 什么情况下用 I3DM 而不是 B3DM？
2. 八叉树的分割策略如何平衡 tile 大小和数量？
3. LOD 链的 geometric error 如何计算？

---

## 第五阶段：Shapefile 管线

### 学习任务 T17：Shapefile 转换

**关键文件**：`src/shp23dtile.cpp`、`src/shape.rs`
**关键概念**：

- GDAL/OGR 读取 Shapefile
- 四叉树分块（不是八叉树，因为 2D 数据）
- 2D 多边形 → 3D 建筑（earcut 三角化 + 挤出）
- 属性存储（SQLite via attribute_storage）
- 层级 tileset 合并（build_hierarchical_tilesets）

**要回答的问题**：

1. earcut 三角化算法的原理是什么？
2. 高度字段如何从 Shapefile 属性中获取？
3. 层级 tileset 合并的策略是什么（最多 4 层深度）？

---

## 学习顺序和时间估计

```
T0  构建系统和 FFI 边界        （1-2 小时）
T1  CLI 入口和元数据解析        （1 小时）
T2  Rust 并行调度               （1 小时）
T3  OSGB 场景图遍历             （2-3 小时）
T4  GLB 构建                    （2-3 小时）
T5  B3DM 打包和候选选择         （1-2 小时）
T6  Tile 树和 tileset JSON      （1-2 小时）
---
T7  拓扑归一化                  （1 小时）
T8  Meshoptimizer 简化          （1-2 小时）
T9  Draco 压缩                  （1-2 小时）
T10 KTX2 纹理压缩               （1 小时）
T11 压缩统计                    （0.5 小时）
---
T12 坐标系抽象                  （1 小时）
T13 坐标转换引擎                （2 小时）
T14 OSGB 坐标纠正               （1 小时）
---
T15 FBX 加载                    （2 小时）
T16 FBX 分块                    （1-2 小时）
---
T17 Shapefile 转换              （1-2 小时）
```

总计约 20-30 小时的深度阅读时间。

---

---

## T15-T17 详细讲解：FBX 和 Shapefile 管线

### T15: FBX 加载和场景图构建（fbx.h/fbx.cpp）

**FBXLoader 类**：

使用 **ufbx** 库（单文件 C 库，vendored in thirdparty/ufbx/）加载 FBX 文件。

**三级去重系统**：

```
Level 1: materialCache（指针级）
  key = ufbx_material* 指针
  → 同一 FBX 文件中相同材质指针共享一个 osg::StateSet

Level 2: materialHashCache（内容级）
  key = 材质内容哈希
  → 不同 FBX 文件中相同属性的材质共享一个 osg::StateSet

Level 3: geometryHashCache（几何级）
  key = 几何内容哈希（顶点 + 索引）
  → 相同几何体共享一个 osg::Geometry
```

**MeshPool — 实例收集**：

```cpp
struct MeshKey {
    string geomHash;  // 几何内容哈希
    string matHash;   // 材质哈希
};

struct MeshInstanceInfo {
    MeshKey key;
    osg::ref_ptr<osg::Geometry> geometry;  // 唯一几何体
    vector<osg::Matrixd> transforms;       // 所有实例的变换矩阵
    vector<string> nodeNames;              // 所有实例的节点名
    vector<unordered_map<string, string>> nodeAttrs;  // 节点属性
};
```

**加载流程**：

```
FBXLoader::load()
  → ufbx_load_file()（Y-up, meters）
  → loadNode() 递归遍历：
    → 创建 osg::Group / osg::MatrixTransform
    → 遇到 mesh → processMesh()
      → 检查 meshCache（ufbx_mesh 指针 → CachedPart 列表）
      → 如果缓存命中：直接复用
      → 如果缓存未命中：
        → ufbx_generate_indices() 去重顶点
        → 三角化面
        → 按材质分割为多个 osg::Geometry
        → 计算几何哈希和材质哈希
        → 检查 geometryHashCache 和 materialHashCache
        → 缓存结果
      → 收集到 meshPool
    → 处理 DisplayLayer 隐藏/冻结节点
```

**纹理处理**：

- 嵌入式纹理：stb_image 从内存解码
- 文件纹理：stb_image 从磁盘读取，失败回退到 OSG
- 支持：diffuse、normal、emission、roughness、metalness、AO

### T16: FBX 分块和 tileset 生成（FBXPipeline.h/FBXPipeline.cpp）

**PipelineSettings**：

```cpp
struct PipelineSettings {
    int maxDepth = 5;           // 八叉树最大深度
    int maxItemsPerTile = 1000; // 每个 tile 最大实例数
    bool enableSimplify/Draco/TextureCompress/LOD/Unlit;
    vector<float> lodRatios = {1.0, 0.5, 0.25};  // LOD 链
    double longitude/latitude/height;  // 原点
    double geScale = 0.5;       // 几何误差缩放
    bool splitAverageByCount = false;  // 分块策略
};
```

**FBXPipeline::run() 流程**：

```
1. FBXLoader::load() 加载 FBX
2. 如果 simplify（无 LOD）：全局简化所有网格
3. 如果 LOD：生成 LOD 链（build_lod_levels）
4. 离群点检测：
   - 计算所有实例中心的质心和距离统计
   - 过滤 >10km 或 >20x 平均距离的实例
5. 八叉树构建（buildOctree）：
   - 递归分割包围盒为 8 个子节点
   - 按实例中心点分配到子节点
   - 停止条件：depth >= maxDepth 或 items <= maxItemsPerTile
6. Tile 生成（processNode）：
   - 遍历八叉树
   - 叶节点 → createB3DM() 或 createI3DM()
   - 非叶节点 → 递归处理子节点
7. writeTilesetJson() 生成 tileset.json
```

**B3DM vs I3DM**：

```
B3DM — Batched 3D Model
  → 合并多个实例的几何体到一个 mesh
  → 适合：不同几何体的混合

I3DM — Instanced 3D Model
  → 一个几何体 + 多个变换矩阵
  → 适合：同一几何体的大量实例（如树木、路灯）
```

**LOD 配置**：

```
lodRatios = [1.0, 0.5, 0.25]
  → LOD0: 100% 三角形（最精细）
  → LOD1: 50% 三角形
  → LOD2: 25% 三角形（最粗糙）
每个 LOD 级别有独立的 B3DM 文件
```

### T17: Shapefile 转换（shp23dtile.cpp/shape.h/shape.rs）

**ShapeConversionParams**：

```cpp
struct ShapeConversionParams {
    const char *input_path;      // 输入 Shapefile
    const char *output_path;     // 输出目录
    const char *height_field;    // 高度字段名
    int layer_id = 0;            // 图层索引
    bool enable_lod;             // 是否启用 LOD
    DracoCompressionParams draco_compression_params;
    SimplificationParams simplify_params;
};
```

**转换流程**（shp23dtile.cpp）：

```
shp23dtile(params)
  → GDALOpenEx() 打开 Shapefile
  → 创建 AttributeStorage（SQLite）存储属性
  → 检查坐标系是否 WGS84，否则创建 OGR 转换
  → 四叉树构建：
    - 遍历所有 Feature
    - 按 BBox 插入四叉树
    - 分割阈值：box width < metric（0.01 度 ≈ 1km）
  → 对每个四叉树叶节点：
    - 遍历节点内的 Feature
    - 对每个多边形/多多边形：
      → convert_polygon()：
        - 获取高度字段值
        - 2D 多边形 → 3D 建筑（earcut 三角化 + 挤出）
        - 墙壁：顶点对（底部 + 顶部）
        - 屋顶/地面：earcut 三角化
        - 坐标投影到本地米（longti_to_meter/lati_to_meter）
    - 收集所有属性到 properties map
  → make_b3dm() 序列化为 B3DM
  → 如果 LOD：build_lod_tree_for_meshes() 创建多级 B3DM
  → build_hierarchical_tilesets() 合并为层级 tileset
```

**earcut 三角化**：
earcut 是一个快速的 2D 多边形三角化库（mapbox/earcut.hpp）。将 2D 多边形轮廓分解为三角形列表，用于生成屋顶和地面几何体。

**层级 tileset 合并**：

```
build_hierarchical_tilesets()
  → 将叶节点 tile 合并为父/子层级
  → 最多 4 层深度
  → 每层包含多个子 tileset.json
```

**Rust 侧后处理**（shape.rs）：

```
shape_batch_convert()
  → 调用 C++ shp23dtile()
  → 如果 C++ 没有生成层级 tileset：
    → Rust 遍历所有生成的 tile JSON
    → 计算包围盒
    → 组装平坦的根 tileset.json
```

---

## T12-T14 详细讲解：坐标系统

### T12: 坐标系抽象（coordinate_system.h）

**CoordinateType 枚举**：

```
LocalCartesian — 本地笛卡尔（FBX、单个 OSGB，无地理参考）
ENU            — 东-北-天局部坐标系（倾斜摄影，自带地理参考）
EPSG           — EPSG 编码定义的坐标系（如 EPSG:4326、EPSG:32650）
WKT            — WKT 字符串定义的坐标系（任意坐标系）
```

**CoordinateStorage 枚举**（关键！）：

```
Absolute         — 顶点是源 CRS 中的完整坐标，如 (500120, 3000080, 62)
RelativeToOrigin — 顶点是相对 SRSOrigin 的偏移，如 (120, 80, 12)
LocalENU         — 顶点已经是本地 ENU 坐标（米），不能再做 CRS 转换
```

这个维度必须与 CoordinateType 分开：EPSG/WKT 只描述"坐标用什么参考系"，不能说明顶点值是否已包含 SRSOrigin。

**UpAxis 枚举**：

```
Y_UP — Y 轴向上（FBX、glTF）
Z_UP — Z 轴向上（OSGB）
```

**VerticalDatum 枚举**：

```
Ellipsoidal — 椭球高（无需校正）
Orthometric — 正高（需要 Geoid 校正转椭球高）
Unknown     — 根据坐标系推断
```

**GeoReference 结构体**：

```cpp
struct GeoReference {
    double lon;           // 经度（度）
    double lat;           // 纬度（度）
    double height;        // 高度（米，椭球高）
    VerticalDatum datum;  // 高程基准
};
```

**ENUParams 结构体**：

```cpp
struct ENUParams {
    double origin_lon, origin_lat, origin_height;  // ENU 原点（度、度、米）
    double offset_x, offset_y, offset_z;           // SRSOrigin 偏移（米）
};
```

**CoordinateSystem 类**：

- 值类型，可安全复制
- 工厂方法：`LocalCartesian()`, `ENU()`, `EPSG()`, `WKT()`
- 查询方法：`NeedsOGRTransform()`, `HasBuiltinGeoReference()`, `GetStorage()`

### T13: 坐标转换引擎（coordinate_transformer.h）

**CoordinateTransformer 类**：

- 实例类型（非全局），每个实例维护独立的转换状态
- **线程安全**：OGR 调用用 mutex 保护（Rayon 并行时共享同一个 transformer）
- 禁止拷贝，允许移动

**三种构造模式**：

```
模式 1: CoordinateTransformer(cs)
  → 无地理转换，仅轴方向转换（OSGB→GLTF 场景）

模式 2: CoordinateTransformer(cs, geo_ref)
  → 带地理参考转换（3D Tiles 场景）

模式 3: CoordinateTransformer(cs, geo_ref, geoid_config)
  → 带地理参考 + Geoid 高度校正
```

**转换链（EPSG/WKT 源坐标 → 本地 ENU）**：

```
源坐标（RelativeToOrigin 模式）
  → 恢复 Absolute（加回 SRSOrigin）
  → OGR 坐标转换（源 CRS → WGS84）
  → Geoid 校正（正高 → 椭球高，如果启用）
  → WGS84 → ECEF（CartographicToEcef）
  → ECEF → 本地 ENU（用 ECEF→ENU 矩阵）
```

**ENU 源坐标 → 本地 ENU**：

```
ENU 坐标（米）
  → 加上 SRSOrigin 偏移
  → ENU → ECEF（用 ENU→ECEF 矩阵）
  → ECEF → 本地 ENU（用 ECEF→ENU 矩阵）
```

**关键静态方法**：

```cpp
// 计算 ENU→ECEF 4x4 矩阵（基于 WGS84 椭球）
static glm::dmat4 CalcEnuToEcefMatrix(double lon_deg, double lat_deg, double height);

// 经纬度高度 → ECEF
static glm::dvec3 CartographicToEcef(double lon_deg, double lat_deg, double height);

// 轴方向转换矩阵（Z_UP ↔ Y_UP）
static glm::dmat4 GetAxisTransformMatrix(UpAxis from, UpAxis to);
```

**ECEF ↔ 大地坐标转换**：

- `CartographicToEcef()`：经纬度 → ECEF（标准公式）
- `EcefToCartographic()`：ECEF → 经纬度（Bowring 方法，精度 ~1mm）

### T14: OSGB 坐标纠正（osgb23dtile.cpp InfoVisitor）

**何时触发**：

```cpp
coords::CoordinateTransformer* transformer = GetGlobalTransformer();
bool needs_transform = transformer && transformer->HasGeoReference();
```

只有 EPSG/WKT 源数据才需要坐标纠正。ENU 源数据的顶点已经是本地坐标，不需要逐顶点纠正。

**8 点仿射变换流程**：

```
1. 计算几何体包围盒 AABB（8 角点）
2. 对每个角点调用 TryToLocalENU() → 校正后的点
3. 构建线性方程组：
   A(8x4) * X(4x4) = B(8x4)
   A = [原始点 | 1]
   B = [校正点 | 1]
4. Eigen BDCSVD 求解 X = A⁻¹ * B（最小二乘）
5. 对所有顶点：v' = X * v
```

**为什么用仿射近似而不是逐顶点转换？**

- OSG 顶点可能有几万个，逐顶点做 OGR 转换太慢（OGR 有 mutex）
- 8 点仿射只需 8 次 OGR 转换 + 矩阵乘法
- 对于小范围（单个 tile），仿射近似误差可忽略

**为什么用 8 个控制点而不是 6 个？**

- 6 自由度仿射（3 平移 + 3 旋转）理论上只需 6 个点
- 8 个点提供冗余，用最小二乘法求解更鲁棒
- 如果有 1-2 个控制点坐标转换失败，仍能得到合理结果

---

## T7-T11 详细讲解：压缩优化子系统

### T7: 拓扑归一化

**函数**：`ExtractTriangleIndices()`（mesh_processor.h:119）

将各种 OSG primitive 拓扑统一转换为 GL_TRIANGLES 索引流：

```
输入拓扑 → 输出
GL_TRIANGLES → 直接复制索引
GL_TRIANGLE_STRIP → 展开为三角形（奇数/偶数旋向校正）
GL_TRIANGLE_FAN → 展开为三角形（中心点 + 边缘对）
GL_QUADS → 每 4 个顶点 → 2 个三角形
GL_QUAD_STRIP → 类似 strip 但每段 4 个顶点
DrawArrays → 生成隐式索引（0,1,2, 3,4,5, ...）
```

**关键设计**：

- 只读操作，不修改源 OSG Geometry
- 过滤退化三角形（面积为 0 的三角形）
- 返回 `PrimitiveConversionStatus`：Unchanged/Converted/Unsupported/Invalid
- 输出 `NormalizedPrimitive`：indices + topology_changed + removed_degenerate_triangles

### T8: Meshoptimizer 简化

**函数**：`SimplifyPrimitiveCandidate()`（mesh_processor.h:142）

```
SimplifyPrimitiveCandidate(geometry, normalized_primitive, params)
  → 复制顶点位置、法线、UV 到本地工作数组（不修改源数据）
  → 调用 meshopt_simplifyWithAttributes()：
    - 保留法线和 UV（attribute-aware）
    - target_error = 0.01（1% 误差）
    - target_ratio = 0.5（保留 50% 三角形）
  → 检查结果：
    - 索引数 >= 原始 → Unchanged
    - 索引数 < 原始 且不同 → Adopted
    - 无效输入 → Invalid
    - 简化失败 → Failed
```

**为什么用 meshopt_simplifyWithAttributes 而不是 meshopt_simplify？**
因为属性感知简化会考虑法线和 UV 的变化，避免在纹理接缝处产生 artifacts。

**参数**：

```cpp
SimplificationParams {
    target_error = 0.01f;      // 1% 最大误差
    target_ratio = 0.5f;       // 保留 50% 三角形
    preserve_texture_coords = true;
    preserve_normals = true;
};
```

### T9: Draco 压缩

**函数**：`CompressPrimitiveCandidate()`（mesh_processor.h:97）

```
CompressPrimitiveCandidate(geometry, global_triangle_indices, params)
  → 属性验证（POSITION/NORMAL/TEXCOORD_0 数量匹配、有限值检查）
  → 构建 global_to_local 顶点映射（首次使用顺序）
  → 将全局索引转换为局部索引
  → 创建 draco::Mesh，添加面和属性
  → Draco 编码：
    - speed_options(5, 5)（平衡速度/质量）
    - position: 14-bit 量化
    - normal: 10-bit 量化
    - texcoord: 12-bit 量化
  → 大小比较：
    - 计算原始负载大小（最小合法 glTF 索引组件 + 属性字节）
    - encoded_bytes < raw_payload_bytes → Adopted
    - 否则 → NoSizeBenefit
```

**DracoDecision 枚举**：

```
Adopted        — 编码成功且更小
Unsupported    — 不支持的拓扑（非三角形）
Invalid        — 输入数据无效（NaN/Inf、数量不匹配）
EncodeFailed   — 编码器内部错误
NoSizeBenefit  — 编码成功但不比原始小
```

**为什么需要 global_to_local 顶点重映射？**
Draco 要求每个 mesh 的顶点从 0 开始连续编号。但 glTF 中多个 primitive 可能共享同一个 buffer 的顶点（全局编号）。所以需要把全局索引映射为局部索引。

**量化位数选择**：

- position 14-bit（不是默认的 11-bit）：11-bit 在大网格上产生可见裂缝
- normal 10-bit：法线精度要求较低
- texcoord 12-bit：UV 需要较高精度避免纹理错位

### T10: KTX2 纹理压缩

**函数**：`BuildTextureCandidates()`（mesh_processor.h:177）

```
BuildTextureCandidates(texture, enable_ktx2, output)
  → 获取 osg::Image
  → 验证格式（GL_RGB/GL_RGBA/GL_BGR/GL_BGRA, GL_UNSIGNED_BYTE）
  → 归一化像素数据：
    - 处理 BGR→RGB、行填充
    - 生成 RGB 和 RGBA 两个缓冲区
  → 标准候选：
    - RGBA/BGRA → PNG（保留 alpha）
    - RGB/BGR → JPEG（quality 80）
  → KTX2 候选（如果 enable_ktx2）：
    - compress_to_ktx2(rgba_data, width, height, mipmaps)
    - Basis Universal ETC1S 格式，quality 128
    - Mipmap 条件：max(width, height) >= 256
  → SelectTextureCandidate(standard, ktx2)：
    - KTX2 有效 且 <= standard → 选 KTX2
    - 否则 → 选 standard
  → 估算 GPU 内存：width*height*4 + 1/3（mipmaps）
```

**进程级 mutex**（g_basisu_mutex）：
Basis Universal 的 `basis_compress()` 不是线程安全的。用全局 mutex 序列化所有 KTX2 编码调用。在 mutex 内部可以用 `cFlagThreaded` 控制单次编码的 worker 线程数。

**Mipmap 策略**：

```
max(width, height) >= 256 → 生成 mipmap
max(width, height) < 256 → 不生成（小纹理的 mipmap 开销大于收益）
```

### T11: 压缩统计

**C++ 侧**（compression_stats.h）：

```cpp
struct CompressionStatsC {  // 24 个 uint64_t，192 字节
    uint64_t baseline_b3dm_bytes;
    uint64_t final_b3dm_bytes;
    uint64_t peak_candidate_bytes;
    uint64_t tiles_total, tiles_optimized, tiles_baseline_fallback;
    uint64_t primitives_total, topologies_converted;
    uint64_t simplify_attempted, simplify_adopted;
    uint64_t draco_attempted, draco_adopted, draco_unsupported, draco_invalid, draco_encode_failed, draco_no_size_benefit;
    uint64_t jpeg_count, jpeg_bytes, png_count, png_bytes, ktx2_count, ktx2_bytes;
    uint64_t estimated_standard_texture_bytes, estimated_selected_texture_bytes;
};
```

**Rust 侧**（osgb.rs）：

```rust
#[repr(C)]  // 字段顺序必须与 C++ 完全一致
struct CompressionStats { /* 同上 24 个 u64 */ }
```

**RAII 导出守卫**（compression_stats.h）：

```cpp
class CompressionStatsExportGuard {
    CompressionStatsC* output_;
    CompressionStatsC local_;
public:
    ~CompressionStatsExportGuard() {
        if (output_) *output_ = local_;  // 即使异常也导出
    }
};
```

**BuildFinalTileCompressionStats()**：
合并 baseline 和 optimized 统计，根据最终选择决定哪些字节计入 final。

---

## T4+T5 详细讲解：GLB 构建和 B3DM 打包

### 1. osgb_gltf_writer — glTF Primitive 写入器

**核心函数**：`WriteGeometry()`（osgb_gltf_writer.cpp）

对每个 OSG Geometry 的每个 PrimitiveSet：

```
WriteGeometry(geometry, state, options, has_draco, hooks, emitted_source_modes)
  → 对每个 PrimitiveSet:
    → HasPrimitiveContent() 检查是否有可渲染内容
    → ExtractTriangleIndices() 拓扑归一化
      [GL_TRIANGLE_STRIP/FAN/QUADS/QUAD_STRIP/DrawArrays → GL_TRIANGLES]
    → 如果 enable_simplification:
      → SimplifyPrimitiveCandidate()（通过 hooks 或直接调用）
      → Adopted? 用简化后的索引
      → else? 用归一化后的索引
    → 如果 enable_draco:
      → CompressPrimitiveCandidate()（通过 hooks 或直接调用）
      → Adopted? TryAddDracoPrimitive()（事务性）
      → else? 回退到 baseline 属性
    → 如果 Draco 未采纳:
      → AddBaselineAttributes()（POSITION, NORMAL, TEXCOORD_0）
    → Emit primitive 到 model.meshes[0].primitives
```

**关键数据结构**：

```cpp
struct BuildState {
    tinygltf::Buffer* buffer;  // 所有数据写入这个 buffer
    tinygltf::Model* model;    // glTF 模型
    osg::Vec3f point_max;      // 包围盒最大值
    osg::Vec3f point_min;      // 包围盒最小值
};

struct CandidateHooks {
    function<PrimitiveSimplificationResult(Geometry, NormalizedPrimitive, Params)> simplify;
    function<DracoPrimitiveResult(Geometry, indices, Params)> compress;
};
```

**事务性回滚**（TryAddDracoPrimitive）：

```
快照 buffer.size, model.bufferViews.size, model.accessors.size, model.meshes[0].primitives.size
  → 尝试添加 Draco primitive
  → 如果任何步骤失败:
    → 回滚到快照大小（resize + truncate）
    → 回退到 baseline attributes
```

### 2. osgb_conversion_utils — B3DM 格式和候选选择

**B3DM 二进制格式**：

```
┌──────────────────────────┐
│ Header (28 bytes)        │
│  magic: "b3dm" (4B)      │
│  version: 1 (4B)         │
│  total_length (4B)       │
│  feature_json_len (4B)   │
│  feature_bin_len (4B)    │
│  batch_json_len (4B)     │
│  batch_bin_len (4B)      │
├──────────────────────────┤
│ Feature Table JSON       │
│  {"BATCH_LENGTH":0}      │
│  (padded to 8-byte)      │
├──────────────────────────┤
│ GLB payload              │
│  (8-byte aligned)        │
└──────────────────────────┘
```

**BuildB3dmFromGlb()**（行 244-271）：

1. PadGlbTo8Bytes() — GLB 填充到 8 字节对齐
2. 创建 feature_json = `{"BATCH_LENGTH":0}`，填充到 8 字节对齐
3. 组装 28 字节头 + feature_json + GLB
4. 写入头部字段

**PadGlbTo8Bytes()**（行 112-168）：

- 如果最后一个 chunk 是 JSON chunk → 在 JSON 末尾追加空格（语义无害）
- 如果最后一个 chunk 是 BIN chunk → 追加 PADD 自定义 chunk（8 字节头 + 4 字节负载）

**IsValidB3dm()**（行 288-324）：
验证 magic="b3dm"、version=1、declared_length 匹配、table lengths 有效、GLB offset 8 字节对齐、嵌入的 GLB 通过 IsStrictGlbContainer。

**IsStrictGlbContainer()**（行 170-239）：
比 IsValidGlb 更严格：

- 第一个 chunk 必须是 JSON（且可解析为 JSON 对象）
- 不能有重复的 BIN chunk
- JSON chunk 不能包含 NUL 字节

### 3. BuildAndSelectB3dm — 双候选编排

这是整个双候选策略的核心编排函数（行 380-447）：

```
BuildAndSelectB3dm(request, load, build_glb, output)
  → load() 加载一次（调用方保证只读一次 OSGB）
  → baseline_options = {simplify=false, draco=false, texture_compress=false, unlit=request.unlit}
  → build_glb(baseline_options, enable_ktx2=false, ...) → baseline_glb
  → WrapGlbAsB3dm(baseline_glb) → baseline_b3dm
  → 如果没有请求任何优化:
    → 直接返回 baseline
  → build_glb(request, enable_ktx2=request.texture_compress, ...) → optimized_glb
  → WrapGlbAsB3dm(optimized_glb) → optimized_b3dm（失败则为空）
  → SelectCompleteB3dm(baseline_b3dm, optimized_b3dm, baseline_bounds, output)
```

**ChooseB3dmCandidate()**（行 326-338）：

```
baseline 无效 → InvalidBaseline（致命错误）
optimized 无效 或 optimized.size > baseline.size → Baseline
optimized 有效 且 optimized.size <= baseline.size → Optimized
```

注意是 `<=` 不是 `<`：大小相等时也选 optimized（因为它可能有更好的压缩特性）。

**SelectCompleteB3dm()**（行 340-363）：

```
choice = ChooseB3dmCandidate(baseline, optimized)
如果 InvalidBaseline → 返回 false
否则:
  bounds = baseline_bounds（永远用 baseline 的包围盒！）
  choice == Optimized → bytes = optimized
  choice == Baseline → bytes = baseline
```

**关键设计**：包围盒永远来自 baseline。因为 optimized 可能做了简化/量化，顶点位置有微小变化。tileset 的空间索引必须基于原始几何体。

### 4. B3DM vs GLB 的区别

```
GLB = glTF 2.0 二进制格式
  = Header(12B) + [JSON chunk] + [BIN chunk] + ...

B3DM = 3D Tiles Batched 3D Model
  = Header(28B) + Feature Table + Batch Table + GLB
```

B3DM 是 GLB 的"包装"，加了 Feature/Batch Table（本项目只用 `{"BATCH_LENGTH":0}`）。

### 5. glTF 扩展声明

在 BuildGlbFromLoadedTile 中（行 932-951）：

```cpp
// 始终声明（如果启用）
if (options.enable_unlit) {
    model.extensionsRequired.push_back("KHR_materials_unlit");
    model.extensionsUsed.push_back("KHR_materials_unlit");
}
// 仅当至少一个图像实际是 KTX2 时声明
if (has_ktx2_images) {
    model.extensionsRequired.push_back("KHR_texture_basisu");
    model.extensionsUsed.push_back("KHR_texture_basisu");
}
// 仅当至少一个 primitive 使用了 Draco 时声明
if (has_draco_mesh) {
    model.extensionsRequired.push_back("KHR_draco_mesh_compression");
    model.extensionsUsed.push_back("KHR_draco_mesh_compression");
}
```

**关键**：扩展只在实际使用时声明。如果 KTX2 压缩失败回退到 PNG，不会声明 KHR_texture_basisu。

### 6. T4+T5 关键问题解答

**Q1: B3DM 的二进制格式是什么？28 字节头包含哪些字段？**
A: 见上方格式图。28 字节头：magic(4) + version(4) + total_length(4) + feature_json_len(4) + feature_bin_len(4) + batch_json_len(4) + batch_bin_len(4)。本项目 feature_json = `{"BATCH_LENGTH":0}`，batch 表为空。

**Q2: 为什么 baseline 必须有效但 optimized 可以失败？**
A: baseline 是"保底"方案。如果 optimized 的 Draco 编码失败、简化产生退化三角形、或 KTX2 压缩异常，都不影响最终输出 — 回退到 baseline 即可。但如果 baseline 也失败了，说明源数据有问题，整个 tile 转换失败。

**Q3: 选择策略为什么是 <= 而不是 <？**
A: 大小相等时选 optimized，因为 optimized 可能有更好的运行时特性（如 Draco 减少 GPU 传输量，KTX2 减少 GPU 解码时间），即使文件大小相同。

---

## T3 详细讲解：C++ 核心 — OSGB 场景图遍历

### 1. 文件总览（osgb23dtile.cpp，1447 行）

这是整个项目最核心的文件。它包含：

- **InfoVisitor** — OSG 场景图遍历器，收集几何体/纹理，做坐标纠正
- **osg_tree** — 递归树节点数据结构
- **get_all_tree()** — 递归读取 OSGB 文件构建完整树
- **LoadOsgTile()** — 加载单个 OSGB 文件
- **BuildGlbFromLoadedTile()** — 构建 GLB（glTF 二进制）
- **osgb2b3dm_buf()** — 双候选 B3DM 构建
- **do_tile_job()** — 深度优先遍历树，逐节点转换
- **extend_tile_box()** / **calc_geometric_error()** — 树属性计算
- **encode_tile_json()** — tileset JSON 生成
- **osgb23dtile_path()** — FFI 入口点

### 2. InfoVisitor — 场景图遍历器

继承 `osg::NodeVisitor`，用 `TRAVERSE_ALL_CHILDREN` 模式遍历 OSGB 场景图。

**apply(osg::Geometry&)（行 157-267）**— 遇到几何体时：

```
1. 跳过空几何体（无顶点或无 primitive set）
2. 根据当前遍历模式分类：
   - is_pagedlod=true → geometry_array（PagedLOD 几何体）
   - is_pagedlod=false → other_geometry_array（非 PagedLOD 几何体）
3. 如果有坐标转换器（CoordinateTransformer）：
   a. 计算包围盒 AABB（8 角点）
   b. 对每个角点调用 TryToLocalENU() 转换到本地 ENU
   c. 用 Eigen BDCSVD 求解 8 点仿射变换矩阵
   d. 对所有顶点应用变换
4. 收集纹理（从 StateSet 的 TEXTURE 属性）
```

**8 点仿射变换详解**（行 198-255）：

```
原始 8 角点 → TryToLocalENU → 校正后 8 角点

构建线性方程组：A * X = B
  A: 8x4 矩阵（原始点 + 1）
  B: 8x4 矩阵（校正点 + 1）
  X: 4x4 仿射矩阵

用 Eigen BDCSVD 求解 X = A⁻¹ * B（最小二乘）
然后对每个顶点：v' = X * v
```

**为什么用仿射近似？** 因为 OSG 顶点可能有几万个，逐顶点做 OGR 坐标转换太慢。8 点仿射只需做 8 次 OGR 转换，然后用矩阵乘法处理所有顶点。

**apply(osg::PagedLOD&)（行 269-301）**— 遇到 PagedLOD 节点时：

```
1. 遍历所有子文件名（从 i=1 开始，i=0 是当前层级）
2. 检查文件是否存在：
   - 存在 → 加入 sub_node_names
   - 不存在且 skip_missing → 跳过
   - 不存在且非 skip_missing → 记录到 missing_sub_node_names
3. 设置 is_pagedlod = true，继续遍历子节点
4. 遍历完恢复 is_pagedlod = false
```

### 3. osg_tree — 递归树节点

```cpp
struct osg_tree {
    TileBox bbox;                    // 包围盒（min/max）
    double geometricError;           // 几何误差
    std::string file_name;           // 源 OSGB 文件路径
    std::string b3dm_name;           // 输出 B3DM 文件名
    std::vector<osg_tree> sub_nodes; // 子节点
    int type;                        // 0=group, 1=PagedLOD, 2=Other
};
```

- **type=0 (Group)**：纯分组节点，无内容，只有子节点
- **type=1 (PagedLOD)**：有内容的 PagedLOD 节点，可能有子节点
- **type=2 (Other)**：非 PagedLOD 的几何体（如装饰物）

### 4. get_all_tree() — 树构建

```
get_all_tree(file_name, skip_missing, root_tile)
  → osgDB::readNodeFiles() 加载 OSGB
  → InfoVisitor 遍历场景图
    → 收集 geometry_array, texture_array, sub_node_names
    → 可选：坐标纠正
  → 检查坐标转换是否失败
  → 检查是否有缺失的子文件
  → 递归处理每个子文件：
    get_all_tree(sub_node_name, skip_missing, child_tree)
    → 如果子树是 Group（type=0），提升其子节点到当前层
    → 否则直接加入 sub_nodes
  → 如果同时有 PagedLOD 和 Other 几何体：
    → 创建 Group 节点（type=0）作为父节点
    → PagedLOD 几何体作为子节点 1
    → Other 几何体作为子节点 2（type=2）
```

### 5. LoadOsgTile() — 单 tile 加载

```
LoadOsgTile(path, node_type, output)
  → osgDB::readNodeFiles() 加载
  → InfoVisitor 遍历（loadAllType = node_type==-1）
  → 坐标转换失败检查
  → 如果 node_type==2 或 geometry_array 为空：
    → 用 other_geometry_array 替代
  → SmoothingVisitor 平滑法线
  → 返回 LoadedOsgTile{root, geometries, textures, texture_map}
```

**关键**：SmoothingVisitor 只运行一次，结果被 baseline 和 optimized 两个候选共享。

### 6. BuildGlbFromLoadedTile() — GLB 构建

这是最复杂的函数（行 644-1022）。核心流程：

```
BuildGlbFromLoadedTile(loaded, glb_buff, mesh_info, options, ...)
  → 创建 tinygltf::Model + Buffer
  → 遍历每个 Geometry：
    → 遍历每个 PrimitiveSet：
      → 预处理：检查 Draco 不支持/无效的拓扑
      → 设置 CandidateHooks（统计钩子）：
        hooks.simplify = [统计简化尝试/采纳]
        hooks.compress = [统计 Draco 尝试/采纳/失败原因]
      → 调用 osgb_gltf_writer::WriteGeometry()
        → ExtractTriangleIndices()（拓扑归一化）
        → SimplifyPrimitiveCandidate()（可选）
        → CompressPrimitiveCandidate()（可选）
        → TryAddDracoPrimitive() 或 AddBaselineAttributes()
    → 统计拓扑转换和 Draco 采纳数
    → 分配材质到 primitive 范围
  → 遍历每个 Texture：
    → GetTextureCandidates()（缓存的纹理候选）
    → baseline 用 standard，optimized 用 selected
    → 统计 JPEG/PNG/KTX2 字节
  → 构建 nodes, scenes, samplers
  → 声明 extensions（KHR_materials_unlit, KHR_texture_basisu, KHR_draco_mesh_compression）
  → 构建 materials（PBR + unlit）
  → HasValidTexturedPrimitiveBindings() 校验
  → gltf_validation::ValidateModel() 校验
  → tinygltf 序列化为 GLB
  → IsValidGlb() 校验
```

### 7. osgb2b3dm_buf() — 双候选 B3DM

```
osgb2b3dm_buf(path, b3dm_buf, tile_box, tile_stats, ...)
  → LoadOsgTile() 加载一次
  → 创建 TextureCandidateCache（生命周期 = 单个 tile）
  → 定义 load lambda = LoadOsgTile
  → 定义 build_glb lambda：
    → 第一次调用（baseline）：BuildGlbFromLoadedTile(所有优化关闭)
    → 第二次调用（optimized）：BuildGlbFromLoadedTile(请求的优化)
    → 每次都 WrapGlbAsB3dm 测量精确 B3DM 大小
  → osgb_utils::BuildAndSelectB3dm(request, load, build_glb, selection)
    → 调用 load() 一次
    → 调用 build_glb(baseline) → baseline B3DM
    → 调用 build_glb(optimized) → optimized B3DM
    → SelectCompleteB3dm()：baseline 必须有效，optimized 有效且 <= baseline
  → BuildFinalTileCompressionStats() 合并统计
  → 返回选中的 B3DM 字节 + 包围盒
```

### 8. do_tile_job() — 深度优先 tile 处理

```
do_tile_job(tree, out_path, max_lvl, local_sequence, call_stats, ...)
  → 如果 file_name 为空 → Failed
  → 如果层级 > max_lvl → Pruned
  → 如果 type > 0（有内容）：
    → osgb2b3dm_buf() 构建 B3DM
    → MakeStableB3dmName() 生成确定性文件名
    → write_file() 写入（FFI 回调 Rust）
    → MergeTileStatsAfterWrite() 合并统计（只在写入成功时）
  → 递归处理子节点：
    → do_tile_job(child, ...)
    → Failed → 返回 Failed
    → Success → 加入 retained_children
    → Pruned → 不加入（被裁剪）
  → 更新 tree.sub_nodes = retained_children
  → 如果 type==0 且无子节点 → Pruned
  → 返回 Success
```

**关键设计**：

- Pruned 的节点不进入最终树（被裁剪）
- Failed 会导致整个 tile 转换失败
- 确定性文件名：`MakeStableB3dmName(file_name, type, sequence)`

### 9. extend_tile_box() 和 calc_geometric_error()

**extend_tile_box()**（行 1245-1253）— 自底向上传播包围盒：

```
对每个节点：
  → 递归处理子节点
  → 合并子节点包围盒到当前节点（取 min/max）
```

**calc_geometric_error()**（行 1288-1304）— 深度优先计算几何误差：

```
叶节点：geometricError = max(extent_x, extent_y, extent_z) / 2
父节点：geometricError = max(子节点 geometricError) * error_scale
```

### 10. encode_tile_json() — tileset JSON 生成

递归生成 JSON：

```json
{
    "geometricError": <值>,
    "refine": "REPLACE",
    "boundingVolume": { "box": [cx,cy,cz, hx,0,0, 0,hy,0, 0,0,hz] },
    "content": { "uri": "./tile_xxx.b3dm" },  // 仅 type > 0
    "children": [...]  // 仅非空时
}
```

URI 使用 RFC 3986 percent-encoding 处理特殊字符。

### 11. osgb23dtile_path() — FFI 入口点

```
osgb23dtile_path(in_path, out_path, box, len, x, y, max_lvl, ..., stats)
  → try-catch 包裹所有逻辑（防止 C++ 异常跨过 FFI）
  → CompressionStatsExportGuard RAII（异常时也导出统计）
  → 校验参数和 error_scale
  → get_all_tree() 构建树
  → do_tile_job() 深度优先转换
  → extend_tile_box() 合并包围盒
  → calc_geometric_error() 计算几何误差
  → encode_tile_json() 生成 JSON
  → malloc 分配 JSON 缓冲区，返回给 Rust
  → 复制包围盒到 box 参数
```

### 12. T3 关键问题解答

**Q1: InfoVisitor 如何区分 PagedLOD 几何体和其他几何体？**
A: 通过 `is_pagedlod` 标志。进入 `apply(PagedLOD&)` 时设为 true，退出时恢复 false。在此期间遍历到的 Geometry 被分到 `geometry_array`，否则分到 `other_geometry_array`。

**Q2: 8 点仿射变换是什么原理？为什么用 Eigen SVD？**
A: 用包围盒 8 角点作为控制点，对每个控制点做 `TryToLocalENU()` 坐标转换得到校正后的点。然后求解 `A * X = B` 的最小二乘解，其中 A 是原始点矩阵，B 是校正点矩阵。Eigen BDCSVD 是数值稳定的 SVD 分解，适合求解病态线性方程组。用 8 个点（而非 6 个）提供冗余，使解更鲁棒。

**Q3: 为什么需要 SmoothingVisitor？**
A: OSGB 文件可能没有法线数据，或者法线数据不完整。`osgUtil::SmoothingVisitor` 会根据几何体的面法线计算顶点法线。它只在 `LoadOsgTile` 中运行一次，结果被 baseline 和 optimized 两个候选共享。

---

## T2 详细讲解：Rust 并行调度

### 1. osgb_batch_convert 总览

`osgb_batch_convert()`（行 201-490）是 OSGB 管线的 Rust 侧核心。它做三件事：

1. **扫描并行**：扫描 tile 目录，rayon 并行调用 C++ FFI
2. **统计聚合**：收集所有 worker 的压缩统计
3. **tileset 组装**：合并结果，生成根 tileset.json

### 2. 数据结构

```rust
#[repr(C)]  // 必须与 C++ CompressionStatsC 字段顺序完全一致
struct CompressionStats {
    baseline_b3dm_bytes: u64,      // 原始 B3DM 总字节
    final_b3dm_bytes: u64,         // 最终 B3DM 总字节（可能更小）
    peak_candidate_bytes: u64,     // 峰值候选字节（baseline+optimized）
    tiles_total: u64,              // 总 tile 数
    tiles_optimized: u64,          // 优化成功的 tile 数
    tiles_baseline_fallback: u64,  // 回退到 baseline 的 tile 数
    primitives_total: u64,         // 总 primitive 数
    topologies_converted: u64,     // 拓扑转换数（strip→triangles 等）
    simplify_attempted/adopted: u64,  // 简化尝试/采纳
    draco_attempted/adopted/unsupported/invalid/encode_failed/no_size_benefit: u64,
    jpeg/png/ktx2_count/bytes: u64,   // 纹理统计
    estimated_standard/selected_texture_bytes: u64,
}

struct TileResult {
    json: String,           // per-tile tileset JSON
    path: String,           // 输出目录路径
    box_v: Vec<f64>,        // 包围盒 [min_x,min_y,min_z,max_x,max_y,max_z]
    stats: CompressionStats,// 压缩统计
    error: Option<String>,  // 错误信息（如果有）
}

struct OsgbInfo {
    in_dir: String,                              // 输入 OSGB 文件路径
    out_dir: String,                             // 输出目录路径
    sender: mpsc::Sender<TileResult>,            // 结果发送通道
}
```

### 3. 并行调度流程

```
扫描 <input>/Data/ 下的 Tile_XX/ 目录
    → 对每个目录：
        检查 Tile_XX/Tile_XX.osgb 文件是否存在
        如果存在：创建 OsgbInfo（in_dir, out_dir, sender.clone()）
        如果缺失且 skip_missing：跳过
        如果缺失且非 skip_missing：报错

创建 mpsc channel（sender, receiver）
    → osgb_dir_pair.into_par_iter().map(|info| {
        // 每个 worker 独立执行：
        let mut stats = CompressionStats::default();
        let mut root_box = vec![0f64; 6];
        let in_ptr = str_to_vec_c(&info.in_dir);   // Rust &str → C 字符串
        let out_ptr = str_to_vec_c(&info.out_dir);

        // FFI 调用 C++ 核心函数
        let out_ptr = osgb23dtile_path(
            in_ptr.as_ptr(), out_ptr.as_ptr(),
            root_box.as_mut_ptr(), &mut json_len,
            rad_x, rad_y, max_lvl,
            enable_texture_compress, enable_meshopt, enable_draco,
            enable_unlit, skip_missing, error_scale,
            &mut stats as *mut CompressionStats,
        );

        // 处理返回值：
        // null → 转换失败
        // 非 null 但 json_len <= 0 → FFI 协议违规
        // 非 null 且 json_len > 0 → 复制 JSON，free C 内存

        info.sender.send(TileResult { ... }).unwrap();
    }).count();  // .count() 强制消费迭代器，触发并行执行
```

### 4. 关键设计决策

**为什么用 mpsc channel 而不是 rayon 的 collect？**
因为 worker 内部需要 `unsafe` 调用 FFI，而 rayon 的 `collect` 要求 Result 类型。用 channel 可以让每个 worker 独立发送结果，不阻塞其他 worker。

**为什么 .count() 触发执行？**
rayon 的 `into_par_iter().map()` 是惰性的。`.count()` 是一个消费者操作，强制所有 worker 执行。这里不需要 count 的返回值，只是用它来触发并行执行。

**为什么排序？**（行 380）

```rust
tile_array.sort_by(|left, right| left.path.cmp(&right.path));
```

rayon worker 完成顺序不确定。排序保证根 tileset.json 的 children 数组顺序一致，使输出可复现。

**饱和算术**（行 50-53）：

```rust
macro_rules! merge {
    ($field:ident) => {
        self.$field = self.$field.saturating_add(other.$field);
    };
}
```

`saturating_add` 在溢出时返回 `u64::MAX` 而不是 panic。处理超大模型时防止统计溢出。

**peak_candidate_bytes 用 max 而不是 sum**（行 57-58）：

```rust
self.peak_candidate_bytes = self.peak_candidate_bytes.max(other.peak_candidate_bytes);
```

峰值是单个 tile 的最大候选字节，不是总和。

### 5. 错误处理策略

```
for _ in 0..task_count {
    let t = receiver.recv()?;
    stats_accumulator.observe(t.stats, &t.error);  // 所有 worker 都观察（包括失败的）
    if t.error.is_none() && !t.json.is_empty() {
        tile_array.push(t);  // 只有成功的才加入 tileset 组装
    }
}
log_compression_summary(&stats_accumulator.stats, ...);
if let Some(message) = stats_accumulator.first_error {
    return Err(message.into());  // 任何一个 worker 失败都终止
}
if tile_array.is_empty() {
    return Err("no OSGB tiles were converted".into());
}
```

关键点：

- 失败的 worker 的统计也会被合并（因为 C++ RAII guard 在异常时也导出了统计）
- 但只要有第一个错误，整个批处理就返回错误
- 空批处理也是错误

### 6. tileset.json 组装

**根 tileset.json 结构**：

```json
{
    "asset": { "version": "1.0", "gltfUpAxis": "Z" },
    "geometricError": <所有子 tile 的最大 geometricError>,
    "root": {
        "transform": <16 元素 4x4 矩阵，ENU→ECEF>,
        "boundingVolume": { "box": <12 元素 OBB> },
        "geometricError": <同上>,
        "refine": "REPLACE",
        "children": [
            {
                "boundingVolume": { "box": <子 tile OBB> },
                "geometricError": <子 tile 几何误差>,
                "content": { "uri": "Data/Tile_XX/tileset.json" }
            },
            ...
        ]
    }
}
```

**包围盒转换**（行 501-520，`box_to_tileset_box`）：

```
输入：[min_x, min_y, min_z, max_x, max_y, max_z]（AABB）
输出：[cx, cy, cz, hx, 0, 0, 0, hy, 0, 0, 0, hz]（OBB：center + half-axes）
  cx = (min_x + max_x) / 2
  hx = |max_x - min_x| / 2
  （y, z 同理）
```

**高度计算优先级**（行 408-416）：

```
origin_height（geoid 校正后） > enu_offset.z > region_offset - root_box.max_z > 0
```

**transform 矩阵**：

- 有 enu_offset → `transform_c_with_enu_offset(lon, lat, height, enu_x, enu_y, enu_z)`
- 无 enu_offset → `transform_c(lon, lat, height)`
- 两者都返回 16 个 f64 的 4x4 矩阵（ENU→ECEF）

### 7. T2 关键问题解答

**Q1: rayon 并行粒度是什么？**
A: 一个 tile（Tile_XX 目录）一个 worker。每个 tile 独立调用一次 `osgb23dtile_path` FFI。如果输入有 100 个 tile，就创建 100 个并行任务。

**Q2: CompressionStats 的 24 个字段分别跟踪什么？**
A: 分 5 组：

1. **B3DM 字节**（3 个）：baseline 总字节、final 总字节、峰值候选字节
2. **Tile 计数**（3 个）：总数、优化成功数、baseline 回退数
3. **Primitive 统计**（9 个）：总数、拓扑转换、简化尝试/采纳、Draco 尝试/采纳/不支持/无效/编码失败/无收益
4. **纹理统计**（6 个）：JPEG/PNG/KTX2 的数量和字节
5. **纹理内存估算**（2 个）：标准纹理内存、选中纹理内存

**Q3: 根 tileset.json 的 transform 矩阵如何计算？**
A: 通过 FFI 调用 C++ 的 `transform_c` 或 `transform_c_with_enu_offset`，输入是 WGS84 经纬度和高度，输出是 ENU→ECEF 的 4x4 列主序矩阵。有 ENU 偏移时使用带偏移的版本。

---

## T1 详细讲解：CLI 入口和 metadata.xml 解析

### 1. 程序启动流程

```
main() [main.rs:176]
  → setup_osg_environment()           // 设置 OSG/GDAL/PROJ 环境变量
  → env_logger 初始化                  // 日志格式：LEVEL: 时间 - 消息
  → clap CLI 解析                      // 定义所有参数
  → validate_osgb_options()            // 校验 OSGB 专用参数不被其他格式误用
  → 提取所有 CLI 参数到局部变量
  → 初始化 geoid（如果指定）           // FFI: init_geoid()
  → resolve_existing_input()           // 校验输入路径存在，转为绝对路径
  → match format 分发到具体转换函数
```

### 2. CLI 参数全览

| 参数                        | 短写 | 必填 | 说明                                              |
| --------------------------- | ---- | ---- | ------------------------------------------------- |
| `--input`                   | `-i` | 是   | 输入文件/目录                                     |
| `--output`                  | `-o` | 是   | 输出目录                                          |
| `--format`                  | `-f` | 是   | osgb/shape/gltf/b3dm/fbx                          |
| `--config`                  | `-c` | 否   | JSON 配置（center、offset、max_lvl、error_scale） |
| `--height`                  |      | 否   | Shapefile 高度字段名                              |
| `--verbose`                 | `-v` | 否   | 详细输出                                          |
| `--enable-draco`            |      | 否   | 启用 Draco 几何压缩                               |
| `--enable-simplify`         |      | 否   | 启用 meshoptimizer 简化                           |
| `--enable-texture-compress` |      | 否   | 启用 KTX2 纹理压缩                                |
| `--enable-lod`              |      | 否   | 启用 LOD（Shapefile/FBX）                         |
| `--enable-unlit`            |      | 否   | 启用 KHR_materials_unlit                          |
| `--lon/--lat/--alt`         |      | 否   | FBX 原点坐标                                      |
| `--geoid`                   |      | 否   | 大地水准面模型（none/egm84/egm96/egm2008）        |
| `--geoid-path`              |      | 否   | 大地水准面数据路径                                |
| `--skip-missing`            |      | 否   | OSGB 专用：跳过缺失的 PagedLOD 子文件             |
| `--error-scale`             |      | 否   | OSGB 专用：父节点几何误差缩放因子                 |

### 3. metadata.xml 解析（核心！）

metadata.xml 是 OSGB 数据集自带的元数据文件，描述了坐标系信息。`convert_osgb()` 函数（行 626-894）的核心逻辑就是解析它。

**metadata.xml 示例**：

```xml
<ModelMetadata version="1.0">
    <SRS>ENU:116.3,39.9</SRS>
    <SRSOrigin>1000,2000,0</SRSOrigin>
</ModelMetadata>
```

**SRS 字段三种格式**：

```
格式 1: "ENU:经度,纬度"
  → 本地东-北-天坐标系
  → 调用 enu_init(lon, lat, origin_offset) 初始化

格式 2: "EPSG:代码"
  → 如 EPSG:4326（WGS84）、EPSG:32650（UTM 50N）
  → 调用 epsg_convert(epsg_code, origin_point) 转换原点到 WGS84

格式 3: WKT 字符串（不含冒号或冒号前不是 ENU/EPSG）
  → 如 PROJCS["...", GEOGCS["...", ...]]
  → 调用 wkt_convert(wkt_string, origin_point) 转换
```

**SRSOrigin 字段**：`"x,y"` 或 `"x,y,z"` 格式，表示坐标原点偏移（米）。

### 4. 坐标初始化的三种路径

```
SRS = "ENU:116.3,39.9"
  → 解析出 center_x=116.3, center_y=39.9
  → 解析 SRSOrigin 为 offset_x, offset_y, offset_z
  → FFI: enu_init(center_x, center_y, [offset_x, offset_y, offset_z])
  → 设置 enu_offset = Some((offset_x, offset_y, offset_z))
  → 获取 geoid 校正后的原点高度

SRS = "EPSG:32650"
  → 解析出 epsg_code = 32650
  → 解析 SRSOrigin 为 [x, y, z]
  → FFI: epsg_convert(32650, [x, y, z])
  → 输出 center_x, center_y（WGS84 经纬度）
  → 获取 geoid 校正后的原点高度

SRS = "PROJCS[...]"（WKT）
  → 解析 SRSOrigin 为 [x, y, z]
  → FFI: wkt_convert(wkt_string, [x, y, z])
  → 输出 center_x, center_y（WGS84 经纬度）
  → 获取 geoid 校正后的原点高度
```

### 5. --config JSON 合并

```json
{
  "x": 116.3,
  "y": 39.9,
  "offset": 0,
  "max_lvl": 20,
  "pbr": false,
  "error_scale": 1.5
}
```

合并优先级（行 860-875）：

1. metadata.xml 解析出的值作为基础
2. `--config` JSON 中的 `x`/`y` 覆盖 center_x/center_y
3. `offset` 设置 trans_region（tileset 高度偏移）
4. `max_lvl` 控制最大递归深度
5. `error_scale`：CLI > config > 默认值 1.5

### 6. 转换分发

```
match format {
    "osgb"  → convert_osgb()      // 最复杂，见上方
    "shape" → convert_shapefile() // 需要 --height 参数
    "gltf"  → convert_gltf()      // 单文件 OSGB/OBJ/FBX → GLB
    "b3dm"  → convert_b3dm()      // 单文件 B3DM → GLB（提取嵌入的 GLB）
    "fbx"   → convert_fbx_cmd()   // FBX → 3D Tiles
}
```

注意：OSGB 格式默认开启 `enable_unlit=true`（行 433），其他格式不默认开启。

### 7. 关键设计决策

**error_scale 的三级优先级**（行 87-104）：

```rust
fn resolve_error_scale(cli_value, config) -> Result<f64, String> {
    let config_value = config.get("error_scale").map(|v| v.as_f64());  // 先校验 config 类型
    let value = cli_value.or(config_value).unwrap_or(1.5);             // CLI > config > 默认
    validate_error_scale(value)?;  // 必须 >= 1.0 且有限
    Ok(value)
}
```

即使 CLI 值覆盖了 config，config 的类型错误也会被检测到。这是防御性编程。

**OSGB 参数隔离**（行 130-174）：
`--skip-missing` 和 `--error-scale` 是 OSGB 专用的。`validate_osgb_options()` 在非 OSGB 格式下使用这些参数会报错，而不是静默忽略。

**geoid 初始化时机**（行 401-410）：
在坐标初始化之前就完成。因为后续的 `enu_init`/`epsg_convert` 可能需要 geoid 校正高度。

### 8. T1 关键问题解答

**Q1: metadata.xml 的 SRS 字段有哪几种取值？**
A: 三种：

- `ENU:经度,纬度` — 本地 ENU 坐标系
- `EPSG:代码` — 如 EPSG:4326、EPSG:32650
- WKT 字符串 — 完整的坐标系定义（PROJCS/GEOGCS）

**Q2: SRSOrigin 的 x,y,z 偏移如何影响后续坐标转换？**
A: 在 ENU 模式下，SRSOrigin 是 OSGB 顶点的本地坐标原点（米）。后续 `enu_init` 会用这个偏移建立 GeoTransform，用于将本地顶点坐标转换为地理坐标。在 EPSG/WKT 模式下，SRSOrigin 是投影坐标系中的原点坐标。

**Q3: --config JSON 文件支持哪些参数？**
A: `x`（经度）、`y`（纬度）、`offset`（高度偏移）、`max_lvl`（最大深度）、`pbr`（PBR 材质）、`error_scale`（几何误差缩放因子）。其中 `x`/`y` 覆盖 metadata.xml 的 center，`error_scale` 优先级低于 CLI 但高于默认值。

---

## T0 详细讲解：构建系统和 FFI 边界

### 1. 构建系统总览

这个项目用 **Cargo（Rust）+ CMake（C++）** 混合构建。核心思路：

```
cargo build
    → 触发 build.rs（Rust 构建脚本）
        → 调用 cmake::Config 编译 C++ 源码为静态库 _3dtile.a
        → 发出 cargo:rustc-link-lib 指令，告诉链接器链接哪些库
    → Rust 编译器编译 src/*.rs
    → 链接器把 Rust 代码 + _3dtile.a + 所有第三方库链接成一个可执行文件
```

**关键文件关系**：

- `Cargo.toml` — Rust 依赖（clap、rayon、serde、libc）
- `build.rs` — Cargo 构建脚本，调用 CMake，声明链接指令
- `CMakeLists.txt` — C++ 构建配置，编译 src/\*.cpp 为静态库
- `vcpkg.json` — C++ 依赖清单（vcpkg 包管理器）

### 2. build.rs 详解

**入口**（`build.rs:719-731`）：

```rust
fn main() {
    match env::var("TARGET") {
        Ok(val) => match val.as_str() {
            "x86_64-unknown-linux-gnu" => build_linux_unknown(),
            "x86_64-pc-windows-msvc" => build_win_msvc(),
            "aarch64-apple-darwin" => build_macos(),
            "x86_64-apple-darwin" => build_macos_x86_64(),
            &_ => {}
        },
        _ => {}
    }
}
```

根据目标平台分发到 4 个构建函数。每个函数做同样的事，只是链接的库名和路径不同。

**以 Linux 为例**（`build.rs:174-311`），核心步骤：

1. **调用 CMake**（行 186-200）：

   ```rust
   let mut config = Config::new(".");
   config.define("CMAKE_TOOLCHAIN_FILE", "{VCPKG_ROOT}/scripts/buildsystems/vcpkg.cmake")
         .define("CMAKE_C_COMPILER", "/usr/bin/gcc")
         .define("CMAKE_CXX_COMPILER", "/usr/bin/g++");
   let dst = config.build();  // 编译 C++ 为静态库
   ```

2. **声明链接搜索路径**（行 203-224）：

   ```rust
   println!("cargo:rustc-link-search=native={}/lib", dst.display());
   println!("cargo:rustc-link-search=native={}/vcpkg_installed/x64-linux/lib", ...);
   ```

3. **声明链接库**（行 227-302），按依赖顺序：
   - 系统库：`stdc++`, `z`
   - 项目静态库：`_3dtile`, `ufbx`
   - OSG：`osg`, `osgDB`, `osgUtil`, `osgdb_jpeg/png/osg/...`（插件也是静态链接）
   - OpenThreads
   - GDAL 生态：`gdal`, `geos_c`, `proj`, `sqlite3`, `curl`, ...
   - 压缩库：`basisu_encoder`, `meshoptimizer`, `zstd`, `draco`
   - 图像库：`jpeg`, `png`, `tiff`, `webp`, `geotiff`, ...
   - GeographicLib（大地水准面）

4. **复制运行时数据**（行 304-310）：
   - GDAL 数据文件（坐标系定义等）
   - PROJ 数据文件（投影参数等）
   - OSG 插件（OSGB/JPEG/PNG 格式读取器）

### 3. CMakeLists.txt 详解

**静态库目标**（行 28-30）：

```cmake
file(GLOB_RECURSE SOURCES src/*.cpp)  # 自动收集所有 .cpp
add_library(_3dtile STATIC ${SOURCES})  # 编译为静态库
```

**第三方库依赖**（行 68-146），全部通过 vcpkg 的 `find_package`：
| 库 | 用途 |
|---|---|
| GDAL | 坐标转换（OGR）、Shapefile 读取 |
| OpenSceneGraph | OSGB 场景图加载 |
| basisu | KTX2 纹理压缩 |
| draco | 几何压缩 |
| meshoptimizer | 网格简化 |
| glm | 数学库（矩阵、向量） |
| Eigen3 | SVD 分解（坐标纠正） |
| tinygltf | glTF/GLB 序列化 |
| stb | 图像编解码 |
| nlohmann_json | JSON 生成 |
| GeographicLib | 大地水准面高度 |
| sqlite3 | Shapefile 属性存储 |

**测试目标**（行 148-293），opt-in 编译：

- `test_coordinate_system` — 坐标系回归测试
- `test_mesh_processor` — 网格处理测试
- `test_osgb_conversion_utils` — 工具函数测试
- `test_gltf_validation` — glTF 校验测试
- `test_osgb_gltf_writer` — glTF 写入测试

### 4. FFI 边界详解

**双向 FFI 设计**：

```
Rust → C++（通过 extern "C" 声明）
  main.rs/osgb.rs 声明:
    extern "C" { fn osgb23dtile_path(...) }    // 核心转换
    extern "C" { fn transform_c(...) }          // 坐标变换
    extern "C" { fn epsg_convert(...) }         // 坐标初始化
    extern "C" { fn init_geoid(...) }           // 大地水准面

C++ → Rust（通过 #[no_mangle] 导出）
  fun_c.rs 导出:
    write_file(filename, buf, buf_len) → bool   // 文件写入
    mkdirs(path) → bool                         // 创建目录
```

**FFI 类型约定**：

| Rust 类型             | C 类型                                   | 说明                       |
| --------------------- | ---------------------------------------- | -------------------------- |
| `*const libc::c_char` | `const char*`                            | C 字符串（NUL 结尾）       |
| `*const u8` + `u32`   | `const char* buf, unsigned long buf_len` | 缓冲区 + 长度              |
| `bool`                | `bool`                                   | 布尔值                     |
| `f64`                 | `double`                                 | 双精度浮点                 |
| `#[repr(C)] struct`   | `struct`                                 | 结构体（字段顺序必须一致） |

**字符串转换**（`common.rs:1-5`）：

```rust
pub fn str_to_vec_c(str: &str) -> Vec<u8> {
    let mut buf = str.as_bytes().to_vec();
    buf.push(0x00);  // 追加 NUL 终止符
    buf
}
```

Rust 的 `&str` 不以 NUL 结尾，但 C 语言需要。这个函数做转换。

**write_file 的安全边界**（`fun_c.rs:1-38`）：

```rust
#[no_mangle]
pub extern "C" fn write_file(file_name: *const libc::c_char, buf: *const u8, buf_len: u32) -> bool {
    unsafe {
        // 1. C 字符串 → Rust &str（可能失败：非 UTF-8）
        if let Ok(file_name) = ffi::CStr::from_ptr(file_name).to_str() {
            // 2. 自动创建父目录
            if let Some(parent) = path.parent() {
                fs::create_dir_all(parent);
            }
            // 3. 写入文件
            let arr = slice::from_raw_parts(buf, buf_len as usize);
            f.write_all(arr);
        }
    }
}
```

**为什么 C++ 回调 Rust 写文件？** 因为 Rust 的文件系统 API 更安全（自动创建目录、错误处理），而 C++ 侧只负责计算，不负责 I/O。

### 5. vcpkg 依赖清单

`vcpkg.json` 声明了 15 个直接依赖：

```
basisu, draco, earcut-hpp, eigen3, fmt, gdal（含 geos/gif/jpeg/png/...）,
geographiclib, glm, meshoptimizer, nlohmann-json, osg, spdlog, sqlite3, stb, tinygltf
```

GDAL 是最大的依赖，带了一堆传递依赖（geos、proj、curl、sqlite3 等）。

### 6. T0 关键问题解答

**Q1: build.rs 如何根据平台选择编译策略？**
A: 通过 `env::var("TARGET")` 获取目标三元组，match 到 4 个构建函数。每个函数的差异在于：

- 编译器选择（gcc vs clang vs MSVC）
- vcpkg 安装目录（x64-linux vs x64-windows vs arm64-osx）
- 系统库名（stdc++ vs c++、framework 链接）
- OSG 插件链接方式（Linux/macOS 静态，Windows 动态）

**Q2: C++ 静态库链接了哪些第三方库？**
A: 见上面 CMakeLists.txt 详解的表格。核心是 OSG + GDAL + Draco + meshoptimizer + Basis Universal + tinygltf。

**Q3: FFI 边界用什么类型传递数据？**
A: 三种模式：

1. **C 字符串**：`*const c_char`，用 `CStr::from_ptr` 转换
2. **缓冲区 + 长度**：`*const u8` + `u32`，用 `slice::from_raw_parts` 转换
3. **repr(C) 结构体**：如 `CompressionStats`（24 个 u64），C++ 和 Rust 侧字段顺序必须完全一致

**Q4: C++ 异常如何不跨过 FFI 边界？**
A: 在 C++ 侧的 FFI 入口函数（如 `osgb23dtile_path`）内部用 try-catch 捕获所有异常，返回错误码或空指针。Rust 侧检查返回值。另外 `CompressionStatsExportGuard` 用 RAII 确保即使异常也能导出统计。

---

## 推荐学习方法

对每个任务：

1. **先读 .h 文件** — 理解接口和数据结构
2. **再读关键函数实现** — 跟踪数据流
3. **画数据流图** — 用 ASCII 图理清调用关系
4. **回答问题** — 每个任务末尾的问题是检验理解的标尺
5. **看测试** — `tests/` 目录下的测试用例是最好的使用示例

---

## 验证方式

完成学习后，你应该能够：

1. 画出 OSGB → 3D Tiles 的完整数据流图（从 CLI 到输出文件）
2. 解释双候选选择策略为什么能保证输出不会比 baseline 更大
3. 说明坐标纠正的 8 点仿射变换原理
4. 描述 Draco/KTX2/simplify 的逐 primitive 事务性机制
5. 比较 OSGB/FBX/SHP 三条管线的分块策略差异

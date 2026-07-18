# 3D Tiles Converter 项目结构文档

## 项目概述

3D Tiles Converter 是一个高效的 3D 地理空间数据转换工具集，支持将多种 3D 格式（OSGB、Shapefile、FBX 等）转换为 3D Tiles 格式，用于 Web 端三维可视化。

## 技术栈

- **混合架构**: Rust + C++
  - Rust: CLI 处理、数据序列化、流程控制
  - C++: 高性能 3D 数据处理、格式转换
- **构建系统**: Cargo (Rust) + CMake (C++)
- **依赖管理**: vcpkg (C++ 依赖) + Cargo (Rust 依赖)

## 目录结构

```
3dtiles/
├── .cargo/                    # Cargo 配置
├── .devcontainer/             # Dev Container 配置
├── .github/                   # GitHub Actions 配置
│   └── workflows/             # CI/CD 工作流
│       ├── build.yml          # 通用构建流程
│       ├── linux.yml          # Linux 构建
│       ├── macOS-arm64.yml    # macOS ARM64 构建
│       ├── macOS-intel.yml    # macOS Intel 构建
│       ├── release.yml        # 发布流程
│       └── windows.yml        # Windows 构建
├── .vscode/                   # VSCode 配置
│   ├── settings.json          # 编辑器设置
│   ├── c_cpp_properties.json  # C/C++ 配置
│   ├── launch.json            # 调试配置
│   └── tasks.json             # 任务配置
├── data/                      # 测试数据
│   └── test/
│       └── test.osgb          # 测试用 OSGB 文件
├── docs/                      # 文档
│   └── coordinate_system_refactor.md
├── geoids/                    # 大地水准面数据
│   └── geoids/
│       ├── egm96-5.pgm        # EGM96 大地水准面模型
│       ├── egm96-5.pgm.aux.xml
│       └── egm96-5.wld
├── src/                       # 源代码目录
│   ├── main.rs                # Rust 入口，CLI 解析
│   ├── common.rs              # 公共工具函数
│   ├── fbx.rs                 # FBX 格式转换 Rust 接口
│   ├── osgb.rs                # OSGB 格式转换 Rust 接口
│   ├── shape.rs               # Shapefile 格式转换 Rust 接口
│   ├── fun_c.rs               # C++ FFI 函数声明
│   ├── fbx.cpp                # FBX 格式转换 C++ 实现
│   ├── fbx.h                  # FBX 头文件
│   ├── FBXPipeline.cpp        # FBX 处理管道
│   ├── FBXPipeline.h
│   ├── osgb23dtile.cpp        # OSGB 转 3D Tiles C++ 实现
│   ├── shp23dtile.cpp         # Shapefile 转 3D Tiles C++ 实现
│   ├── tileset.cpp            # Tileset 生成
│   ├── mesh_processor.cpp     # 网格处理
│   ├── mesh_processor.h
│   ├── coordinate_system.cpp  # 坐标系处理
│   ├── coordinate_system.h
│   ├── coordinate_transformer.cpp  # 坐标转换器
│   ├── coordinate_transformer.h
│   ├── GeoidHeight.cpp        # 大地水准面高度计算
│   ├── GeoidHeight.h
│   ├── attribute_storage.cpp  # 属性存储
│   ├── attribute_storage.h
│   ├── lod_pipeline.cpp       # LOD 处理管道
│   ├── lod_pipeline.h
│   ├── dxt_img.cpp            # DXT 纹理处理
│   ├── dxt_img.h
│   ├── extern.h               # 外部依赖头文件
│   ├── osg_fix.h              # OSG 兼容性修复
│   └── shape.h                # Shape 定义
├── tests/                     # 测试目录
│   ├── test_coordinate_system.cpp  # 坐标系单元测试
│   └── e2e/                   # 端到端测试
│       └── 3dtiles-viewer/    # 3D Tiles 查看器 (Vue.js)
│           ├── src/
│           │   ├── App.vue    # 主应用组件
│           │   ├── main.ts    # 入口文件
│           │   ├── components/
│           │   │   ├── 3d-viewer/
│           │   │   │   └── Viewer3D.vue
│           │   │   └── controls/
│           │   │       ├── FeatureInfo.vue
│           │   │       ├── InspectorPanel.vue
│           │   │       └── ViewerToolbar.vue
│           │   ├── composables/
│           │   │   ├── useCamera.ts
│           │   │   ├── useFeaturePicking.ts
│           │   │   ├── usePerformance.ts
│           │   │   ├── useTileset.ts
│           │   │   └── useViewer3D.ts
│           │   ├── config/
│           │   │   └── tilesets.config.ts
│           │   └── types/
│           │       ├── global.d.ts
│           │       ├── index.ts
│           │       ├── inspector.d.ts
│           │       ├── tileset.d.ts
│           │       └── viewer3d.d.ts
│           ├── package.json
│           ├── vite.config.ts
│           └── tsconfig.json
├── thirdparty/                # 第三方库
│   ├── base64/                # Base64 编解码
│   └── ufbx/                  # FBX 文件解析库
├── vs/                        # Visual Studio 项目文件
│   ├── vs.sln
│   └── vs/
├── index.html                 # 简单的 3D Tiles 预览页面
├── CMakeLists.txt             # CMake 构建配置
├── Cargo.toml                 # Rust 项目配置
├── build.rs                   # Cargo 构建脚本
├── vcpkg.json                 # vcpkg 依赖配置
├── vcpkg-configuration.json   # vcpkg 版本配置
├── Dockerfile                 # Docker 构建文件
├── build-dockerfile.sh        # Docker 构建脚本
└── matrix.xlsx                # 转换矩阵参考
```

## 核心模块关系

### 1. Rust 层 (CLI + 流程控制)

```
main.rs (入口)
    ├── osgb.rs (OSGB 转换接口)
    ├── shape.rs (Shapefile 转换接口)
    ├── fbx.rs (FBX 转换接口)
    └── fun_c.rs (C++ FFI 声明)
```

### 2. C++ 层 (高性能处理)

```
核心转换模块:
├── osgb23dtile.cpp      # OSGB -> 3D Tiles
├── shp23dtile.cpp       # Shapefile -> 3D Tiles
├── fbx.cpp              # FBX -> glTF
└── tileset.cpp          # Tileset JSON 生成

网格处理:
├── mesh_processor.cpp   # 网格优化/简化
├── lod_pipeline.cpp     # LOD 生成
└── dxt_img.cpp          # 纹理压缩

坐标系处理:
├── coordinate_system.cpp      # 坐标系定义
├── coordinate_transformer.cpp # 坐标转换
└── GeoidHeight.cpp            # 大地水准面计算

属性处理:
└── attribute_storage.cpp # 属性数据存储
```

### 3. 数据流

```
输入格式                    处理流程                    输出格式
─────────                  ─────────                  ─────────
OSGB ──────────┐
               ├─→ osgb23dtile.cpp ─→ mesh_processor ─→ 3D Tiles
Shapefile ─────┤
               ├─→ shp23dtile.cpp ─→ mesh_optimizer ─→ 3D Tiles
FBX ───────────┤
               └─→ fbx.cpp ─→ FBXPipeline ─→ glTF/GLB
```

## 主要功能模块

### 1. OSGB 转 3D Tiles

- **入口**: `src/osgb.rs` -> `src/osgb23dtile.cpp`
- **功能**: 倾斜摄影数据转换
- **优化**: 支持网格简化、Draco 压缩、KTX2 纹理压缩

### 2. Shapefile 转 3D Tiles

- **入口**: `src/shape.rs` -> `src/shp23dtile.cpp`
- **功能**: 矢量面数据转换为 3D 建筑
- **优化**: 支持 LOD、网格简化、Draco 压缩

### 3. FBX 转 glTF/GLB

- **入口**: `src/fbx.rs` -> `src/fbx.cpp`
- **功能**: FBX 模型转换
- **特性**: 支持 PBR 材质、地理定位

### 4. 坐标系转换

- **模块**: `coordinate_system.cpp`, `coordinate_transformer.cpp`
- **功能**: 多种坐标系支持 (WGS84、CGCS2000 等)

### 5. 大地水准面计算

- **模块**: `GeoidHeight.cpp`
- **功能**: 正高与椭球高转换 (EGM84/EGM96/EGM2008)

## 依赖关系

### C++ 依赖 (vcpkg)

- **OpenSceneGraph**: OSGB 文件读取
- **GDAL**: 地理数据处理
- **Draco**: 网格压缩
- **meshoptimizer**: 网格优化
- **basisu**: KTX2 纹理压缩
- **nlohmann-json**: JSON 处理
- **Eigen3**: 矩阵运算
- **GeographicLib**: 大地水准面计算

### Rust 依赖

- **clap**: 命令行参数解析
- **serde/serde_json**: JSON 序列化
- **rayon**: 并行处理
- **log/env_logger**: 日志

## 构建与运行

### 1. 环境准备

```bash
# 安装 Rust
curl --proto '=https' --tlsv1.2 -sSf https://sh.rustup.rs | sh

# 安装 vcpkg
git clone https://github.com/Microsoft/vcpkg.git
cd vcpkg && ./bootstrap-vcpkg.sh
export VCPKG_ROOT=$(pwd)

# 安装系统依赖 (Linux)
sudo apt-get install -y build-essential libgl1-mesa-dev libglu1-mesa-dev
```

### 2. 编译

```bash
cargo build --release
```

### 3. 使用

```bash
# OSGB 转 3D Tiles
./target/release/_3dtile -f osgb -i /path/to/osgb -o /path/to/output

# Shapefile 转 3D Tiles
./target/release/_3dtile -f shape -i /path/to/data.shp -o /path/to/output --height height_field

# FBX 转 glTF
./target/release/_3dtile -f fbx -i /path/to/model.fbx -o /path/to/output
```

## 调试

### VSCode 调试

1. 安装 C/C++ 和 CodeLLDB 扩展
2. 使用 `.vscode/launch.json` 中的调试配置
3. 按 F5 启动调试

### 命令行调试

```bash
# Debug 构建
cargo build

# 运行测试
cargo test
```

## 测试

### 单元测试

```bash
# 运行 C++ 测试
cd build && ctest
```

### 端到端测试

```bash
cd tests/e2e/3dtiles-viewer
npm install
npm run dev
```

## 相关资源

- [3D Tiles 规范](https://github.com/CesiumGS/3d-tiles)
- [glTF 规范](https://github.com/KhronosGroup/glTF)
- [OpenSceneGraph](http://www.openscenegraph.org/)

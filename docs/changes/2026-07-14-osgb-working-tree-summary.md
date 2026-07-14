# OSGB 当前工作树变更说明

日期：2026-07-14
适用仓库：`3dtiles`
状态：记录已经审查并提交的既有修复；下一阶段压缩优化尚未实现。

## 1. 整理范围与提交原则

既有代码改动已经按实际依赖关系整理为两个经过审查的提交：第一个提交只处理坐标与定位；第二个提交集中处理 OSGB 转换可靠性、网格与纹理稳定性，以及这些行为对应的测试和构建接入。第二组改动共享 `src/osgb23dtile.cpp`、`CMakeLists.txt` 和同一套端到端错误传播边界，因此作为一个完整管线提交保留，而不是再按最初建议机械拆分。

本说明仅描述当前项目内部实现。其他 OSGB 转换项目不属于本项目的代码依赖、运行依赖或验收依据。真实数据验收应由本项目分别生成基准结果和优化结果后自行比较。

## 2. 坐标 LocalENU 修复

### 问题

地理坐标系 OSGB 数据中的顶点实际是以数据原点为基准的局部米制坐标。如果将这些顶点误当作绝对经纬度或直接转换成 ECEF，生成的包围体会落在数百万米尺度，并可能造成瓦片偏移、重叠或显示异常。

### 已完成改动

- 将坐标参考系类型与顶点存储语义分离，明确区分 `Absolute`、`RelativeToOrigin` 和 `LocalENU`。
- 地理 OSGB 使用 `LocalENU`：模型顶点保持局部米制数值，由根节点 transform 完成唯一一次地球定位。
- 投影坐标数据继续按 `RelativeToOrigin` 处理：先恢复源坐标系绝对坐标，再转换为本地 ENU。
- 为 OGR 坐标转换增加可失败接口和线程保护，转换失败时显式返回错误，避免把未经转换的坐标当作合法结果继续写出。
- 修正 GLM 列主序下轴转换矩阵的方向问题。
- 增加地理 LocalENU、投影绝对/相对存储、无效 CRS、根 transform 和真实局部点等回归覆盖。

### 主要文件

- `src/coordinate_system.cpp`
- `src/coordinate_system.h`
- `src/coordinate_transformer.cpp`
- `src/coordinate_transformer.h`
- `src/tileset.cpp`
- `tests/test_coordinate_system.cpp`
- `docs/superpowers/plans/2026-07-14-osgb-geographic-local-coordinates.md`
- `docs/superpowers/specs/2026-07-14-osgb-geographic-local-coordinates-design.md`

### 实际提交

`b54e605 fix(osgb): keep geographic vertices in local ENU`

该提交记录了坐标存储语义独立于 CRS、地理 OSGB 顶点保持局部 ENU、投影转换失败显式传播，以及坐标回归测试的补充。

## 3. OSGB CLI、FFI、PagedLOD、B3DM 与 URI 可靠性

### 已完成改动

- 新增 `--skip-missing`：缺失 PagedLOD 文件时可按用户开关跳过；未启用时仍明确失败，不静默产生不完整结果。
- 新增 `--error-scale`：允许配置父子瓦片几何误差缩放，并在 CLI 和 FFI 边界验证参数。
- 完成 Rust CLI、Rust/C++ FFI 与 C++ 转换入口之间的参数传递。
- 加强 worker、FFI、UTF-8、JSON 和文件路径错误的传播，使转换失败能够返回明确的非成功状态。
- 根 children 使用确定性顺序，子 tileset URI 改为相对路径并进行 URI 编码，避免输出目录变化后路径失效。
- 移除根 `geometricError` 额外的 `2.0` 倍乘数，统一由配置的 error scale 控制父级误差。
- 使用稳定的 B3DM 命名策略，降低并发输出时发生名称冲突的风险。
- 显式按小端写入 B3DM 头字段，检查 GLB/B3DM 长度和返回状态，并简化不必要的 batch table 内容。

### 主要文件

- `src/main.rs`
- `src/osgb.rs`
- `src/osgb_utils.rs`
- `src/osgb23dtile.cpp`
- `src/osgb_conversion_utils.cpp`
- `src/osgb_conversion_utils.h`
- `tests/test_osgb_conversion_utils.cpp`

### 实际提交边界

本节与第 4、5 节共同收录在：

`be2bb8f fix(osgb): harden conversion and asset processing`

该提交新增并校验缺失文件和几何误差参数、传播转换失败、生成确定性的相对子 tileset URI、稳定 B3DM 命名并验证容器长度。`--skip-missing` 只负责缺失 PagedLOD，不应被描述为忽略数据损坏或压缩错误。

## 4. Mesh、Draco 与 KTX2 稳定性

### 已完成改动

- 将 Draco position quantization 从 11 位提高到 14 位，并同步 Shape 侧 FFI 默认值，以降低位置量化造成模型破碎的风险。
- Basis Universal 编码增加进程内互斥，校验编码返回指针和输出内容；KTX2 编码失败时回退到 PNG/JPEG。
- 修复纹理行步长处理，正确读取带 padding 的 RGB/RGBA 数据；有透明通道的数据保留 alpha，写出的 MIME 与实际字节格式一致。
- 网格简化目前只接受经过验证的三角列表，并以事务方式更新：结果无效或处理失败时保留原始几何。
- Draco 当前只处理单个有效的 triangle primitive；不符合约束或编码失败时回退到未压缩几何。
- 只有压缩真正成功并被写入时，才声明 `KHR_draco_mesh_compression` 或 `KHR_texture_basisu` 扩展。
- 增加 KTX2 并发、纹理 stride/alpha、简化事务性和 Draco 边界条件测试。

### 主要文件

- `src/mesh_processor.cpp`
- `src/mesh_processor.h`
- `src/osgb23dtile.cpp`
- `src/shape.rs`
- `tests/stb_image_write_impl.cpp`
- `tests/test_mesh_processor.cpp`

这些改动与第 3、5 节共同收录在 `be2bb8f`。提交信息只表述为提高编码、回退和数据校验的稳定性。当前实现尚不能保证启用 Draco、KTX2 或简化后完整输出一定更小，因此不得写成“已解决压缩后体积增大”。

## 5. 测试与构建接入

### 已完成改动

- CMake 增加可选的坐标回归测试目标。
- CMake 增加 mesh processor 回归测试目标。
- CMake 接入 OSGB conversion utility 测试。
- 新增坐标、纹理、网格简化、Draco 和 OSGB utility 的单元/回归测试源文件。
- `Cargo.lock` 可用于固定应用型二进制 crate 的依赖解析结果，但应先检查依赖变化，并与功能修复分开审查或单独提交。

### 当前测试选项边界

`test_osgb_conversion_utils` 当前与 mesh processor 回归测试一同由 `BUILD_MESH_PROCESSOR_TESTS` 开启。这是 `be2bb8f` 已审查并验证的现状，不是尚未完成的提交前置条件；如果以后需要单独运行 utility 测试，可再用独立 CMake option 拆分。

### 建议验证

至少执行 `git diff --check`、Rust 测试、Rust/C++ 构建，以及三类 CTest 回归。真实 OSGB 验收还应检查：坐标与包围体、瓦片数量、子 URI、缺失文件行为、纹理和 Draco 解码、失败时的退出状态与输出总字节数。

## 6. 下一阶段压缩优化：设计已确认，代码尚未实现

下列内容属于已经确认的下一阶段方案边界，不属于本轮既有代码成果：

- 将 Triangle Strip、Triangle Fan、Quad 等拓扑安全地标准化为三角列表。
- 由“整份 geometry 的单一限制”改为逐 primitive 简化、逐 primitive Draco 和局部失败回退。
- 同时生成 JPEG/PNG 与 KTX2 候选，结合实际文件体积和 GPU 运行收益自适应选择。
- 对完整 B3DM 生成基准候选和优化候选，以最终容器字节数作硬保护；优化版本更大时回退基准版本。
- 汇总输出拓扑转换率、简化成功率、Draco/KTX2 采用率、回退原因、最终字节数和纹理内存估算。

当前实现仍是 KTX2 或 Draco 编码成功后采用，没有完成 JPEG/PNG 与 KTX2 的逐纹理体积比较，也没有完整 B3DM 双候选保护。因此压缩体积问题仍待下一阶段解决，不能将相关设计文档当作已实现功能说明。

下一阶段实施必须完全限定在当前项目内部，不复制、调用或依赖其他 OSGB 转换项目。验收基准由当前项目在相同输入、相同功能边界下生成。

## 7. 本次明确不提交的内容

### 本地代理与工具配置

- `.claude/settings.json`：仅用于本机代理/插件配置，不是项目运行依赖。
- `.mimocode/`：包含本地插件、依赖和计划文件，体积较大，部分计划还与当前实现矛盾。

建议后续将 `/.claude/` 和 `/.mimocode/` 加入根 `.gitignore`，但不要为了本次功能提交临时混入无关的忽略规则改动。

### 已过期或冲突的文档

- `docs/superpowers/plans/2026-07-10-osgb-local-coordinate-plan.md`
- `docs/superpowers/specs/2026-07-10-osgb-local-coordinate-design.md`

旧文档把地理顶点解释为绝对经纬度，与当前经验证的 `LocalENU` 方案冲突。原文件不应直接提交；如需保留历史，应先增加醒目的替代说明并修正错误结论。

`.mimocode/plans/` 中关于“KTX2 已禁用”或“meshoptimizer 完全跳过”的描述也已过期，不能作为当前实现文档提交。

### 尚未验证的构建脚本和说明

- `dev.sh`
- `docker-build.sh`
- `windows-build.sh`
- `README_3DTILES.MD`

这些文件本轮不与业务修复一起提交。`dev.sh` 和 `windows-build.sh` 存在字符串拼装后通过 `eval` 执行命令的问题，应改用 Bash 数组；脚本可能生成的 `build.log`、`release/` 和 Windows zip 也尚未被根 `.gitignore` 覆盖。README 需要核对命令、依赖版本、文件名和当前实际功能。只有完成语法检查、ShellCheck 及对应平台验证后，才适合单独提交。

### 生成物和缓存

`target/`、`build/`、`.cache/`、`vcpkg_installed/`、构建日志、发布目录和压缩包均不属于源代码提交内容。

## 8. 实际提交顺序与边界

1. `b54e605 fix(osgb): keep geographic vertices in local ENU`
2. `be2bb8f fix(osgb): harden conversion and asset processing`
3. `docs(osgb): record fixes and compression plan`：记录已完成修复和下一阶段压缩设计，明确区分实现状态。
4. 构建脚本、README 与 `Cargo.lock` 在完成独立检查后另行提交，不与上述代码和文档提交混合。

上述提交均按明确文件或区块边界暂存，并在提交前后核对差异和工作树状态；没有夹带本地配置、过期文档、未验证脚本或下一阶段尚未实现的功能声明。后续实现压缩计划时继续按任务边界创建清晰提交，且不得推送，除非用户另行授权。

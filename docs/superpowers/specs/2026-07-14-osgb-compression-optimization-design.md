# OSGB 压缩体积与运行效率联合优化设计

**状态：** 已确认
**日期：** 2026-07-14
**适用仓库：** `/home/shilei/study/3dtiles`

## 1. 背景

当前项目在同时启用 `--enable-draco`、`--enable-texture-compress` 和
`--enable-simplify` 时，TAOYUAN-V2.1 数据集的输出反而比普通输出大。
现有数据表明，主要原因不是 Draco 本身，而是两个覆盖率与选择问题：

1. KTX2 被成功编码后无条件采用；包含 mipmap 的 KTX2 可能比 JPEG/PNG
   更大。
2. 大量源网格使用 Triangle Strip。简化仅接受 Triangle List，Draco 又要求
   Geometry 只有一个 Triangle List primitive，导致优化覆盖率偏低。

本设计同时优化磁盘体积和客户端运行效率。两者冲突时，以输出体积为硬约束：
任何优化都不能使最终 B3DM 大于同一输入在当前项目内生成的普通 B3DM。

## 2. 项目边界

- 所有代码、运行逻辑、测试和验收均限定在当前 `3dtiles` 项目内。
- 不调用、不修改、不复制 `/home/shilei/study/osgbTo3DTiles` 的代码。
- 外部项目不作为编译依赖、运行依赖、测试基准或验收数据源。
- 普通候选和优化候选均由当前项目对同一份已加载 OSGB 数据生成。
- 保留现有 CLI：`--enable-simplify`、`--enable-draco`、
  `--enable-texture-compress`。本阶段不新增质量参数。

## 3. 目标与非目标

### 3.1 目标

1. 每个最终 B3DM 的字节数不大于当前项目生成的普通候选。
2. 在满足体积约束时，优先采用有利于传输、解码、显存或渲染的简化、Draco
   和 KTX2 表示。
3. 将 Triangle Strip、Triangle Fan、Quad 和 Quad Strip 纳入三角网格优化流程。
4. 将简化和 Draco 的失败边界缩小到单个 primitive。
5. 保持坐标、瓦片层级、材质、纹理语义和包围体行为不变。
6. 输出可审计的压缩统计和回退原因。

### 3.2 非目标

- 不改变 OSGB 坐标系处理、PagedLOD 树构建、`--skip-missing` 语义或
  `error_scale` 计算。
- 不引入新的第三方压缩库。
- 不追求无条件使用 Draco 或 KTX2；没有体积收益时允许采用率为零。
- 不在本阶段以转换耗时作为阻断指标，但必须记录耗时并排除资源泄漏。

## 4. 总体架构

压缩流程采用“不可变源数据 -> 候选生成 -> 候选验证 -> 最终选择”的结构。

### 4.1 `mesh_processor`

`src/mesh_processor.cpp` 和 `src/mesh_processor.h` 提供无序列化副作用的候选生成能力：

- 将受支持的 OSG primitive 转成经过验证的三角索引。
- 为单个 primitive 生成简化候选。
- 对单个 primitive 做局部顶点重映射并生成 Draco 候选。
- 从一次像素整理结果生成 JPEG/PNG 基准候选和 KTX2 候选。
- 返回明确状态、候选字节和失败原因，不直接声明 glTF 扩展。

### 4.2 `osgb23dtile`

`src/osgb23dtile.cpp` 负责当前项目内部的编排和序列化：

- 每个 OSG primitive 对应一个独立的候选处理单元。
- 为每个 Draco primitive 创建独立 bufferView 和属性 ID。
- 仅根据最终采用结果写入 `KHR_draco_mesh_compression` 或
  `KHR_texture_basisu`。
- 在同一已加载场景上生成普通 B3DM 候选和优化 B3DM 候选。
- 比较两个完整 B3DM 的最终字节数并选择输出。
- 聚合当前转换任务的统计信息。

### 4.3 Rust CLI 与 FFI

`src/main.rs` 和 `src/osgb.rs` 继续传递现有三个布尔开关。自适应选择是这些开关
启用后的内部行为，不改变现有命令格式，也不增加外部项目依赖。

## 5. 几何处理设计

### 5.1 统一拓扑转换

建立唯一的三角索引提取函数，支持 `DrawArrays`、`DrawElementsUByte`、
`DrawElementsUShort` 和 `DrawElementsUInt`，并处理以下模式：

- `GL_TRIANGLES`：每三个索引构成一个三角形。
- `GL_TRIANGLE_STRIP`：从第三个索引开始生成三角形；奇偶三角形交换前两个索引，
  保持一致正面绕序。
- `GL_TRIANGLE_FAN`：第一个索引作为中心，和每对后续相邻索引构成三角形。
- `GL_QUADS`：每四个索引拆成两个三角形。
- `GL_QUAD_STRIP`：每两对相邻索引拆成两个三角形，并保持原始绕序。

转换必须过滤三个顶点中任意两个相同的退化三角形，并在返回成功前验证：

- 每个索引小于顶点数量。
- 结果非空且索引数量是 3 的倍数。
- 所有源计数运算和目标容量计算无溢出。

点、线和无法识别的模式不进入简化或 Draco；它们继续走现有未压缩写入路径。
绕序、退化过滤和 DrawArrays 基址处理必须写详细注释。

### 5.2 逐 primitive 简化

- 每个 primitive 独立调用 meshoptimizer。
- 默认保持当前 `target_ratio = 0.5`、`target_error = 0.01`、法线和纹理坐标保护策略。
- 简化只创建候选索引，不原地修改共享的 OSG 顶点数组。
- 候选必须通过索引范围、三角形计数、有限数值和非空检查。
- 简化失败、没有减少索引或候选无效时，仅当前 primitive 使用原始索引；其他
  primitive 继续优化。

### 5.3 逐 primitive Draco

- 简化选择完成后，对当前 primitive 实际引用的顶点建立局部旧索引到新索引映射。
- POSITION、NORMAL 和 TEXCOORD_0 按同一映射复制；缺失或绑定不匹配的可选属性
  不写入 Draco。
- 每个 primitive 独立构造、编码和拥有 Draco Mesh、bufferView 与属性 ID。
- 位置量化保持 14 位；法线 10 位、纹理坐标 12 位保持现有默认值。
- 编码失败、数据无效或 Draco 候选没有被最终选择时，当前 primitive 使用未压缩表示。
- 只有至少一个 primitive 最终采用 Draco 时，才声明 Draco 扩展。

局部重映射、属性一致性和独立状态边界必须写详细注释，禁止多个 primitive 共用
同一份 DracoState。

## 6. 纹理处理设计

### 6.1 像素整理与标准候选

每张纹理只执行一次尺寸、数据类型、行跨度和通道顺序校验，并整理出紧密排列的
RGB 和 RGBA 像素：

- RGB/BGR 使用 JPEG，质量保持当前值 80。
- RGBA/BGRA 使用 PNG，完整保留透明通道。
- 不支持或损坏的源纹理返回真实错误，不生成白色占位纹理。

标准候选在普通和优化 B3DM 构建之间复用，避免重复 JPEG/PNG 编码。

### 6.2 KTX2 候选

- KTX2 质量保持当前值 128。
- 当 `max(width, height) >= 256` 时生成 mipmap；更小的纹理不生成 mipmap。
- 保留 Basis Universal 外层互斥锁；`cFlagThreaded` 只控制一次编码内部并行。
- 编码返回空指针、空数据、无效签名或异常时，KTX2 候选失败并安全回退。

### 6.3 纹理选择

- KTX2 完整字节数小于或等于 JPEG/PNG 候选时，优化候选采用 KTX2。
- KTX2 更大或无效时，优化候选采用 JPEG/PNG。
- 只有最终纹理 MIME 为 `image/ktx2` 时，才为对应纹理写入
  `KHR_texture_basisu`。
- RGBA/BGRA 的标准回退始终为 PNG，不因 KTX2 失败丢失透明通道。

## 7. 完整 B3DM 体积保护

只比较 Draco 数据块或纹理数据块不能覆盖 Accessor、BufferView、JSON 扩展和字节
对齐开销。因此，任一压缩开关启用时，每个瓦片都在内存中生成：

1. **普通候选：** 不简化、不使用 Draco、纹理为 JPEG/PNG。
2. **优化候选：** 按用户开关生成简化、Draco 和自适应纹理结果。

两个候选使用同一已加载场景和可复用的标准纹理缓存。选择规则为：

- 优化候选通过结构验证且 `optimized_size <= baseline_size`：输出优化候选。
- 优化候选更大或验证失败：输出普通候选。
- 两个候选只存在于当前瓦片处理期间，不写出临时 B3DM。

因为每个最终 B3DM 都不大于自己的普通候选，而 tileset 层级和 JSON 生成逻辑保持
不变，所以同一输入的最终输出目录不会因这些压缩选项而大于普通输出目录。

## 8. 验证与错误处理

### 8.1 可恢复错误

拓扑不支持、简化失败、Draco 失败、KTX2 失败和优化候选较大均为可恢复优化失败。
处理层级依次为 primitive、纹理和瓦片，只回退最小必要范围。

### 8.2 不可恢复错误

无法读取必需 OSGB、原始几何无法序列化、纹理源损坏且无合法标准候选、普通 B3DM
候选无效等情况继续报告转换失败。`--skip-missing` 只跳过缺失的 PagedLOD 文件，
不吞掉上述错误。

### 8.3 输出结构校验

选择 B3DM 前至少检查：

- B3DM magic、版本、总长度和 GLB 偏移。
- GLB magic、版本、总长度以及 JSON/BIN chunk 范围。
- Accessor 和 BufferView 索引及字节范围。
- Draco 与 BasisU 扩展引用的对象存在。
- POSITION 包围值和瓦片包围体为有限数。

## 9. 统计与日志

转换结束后输出一次聚合摘要：

- 普通候选 B3DM 总字节数、最终 B3DM 总字节数、节省字节和比例。
- primitive 总数、拓扑转换数、简化尝试数和采用数。
- Draco 尝试数、采用数，以及按“不支持、无效、编码失败、体积无收益”分类的回退数。
- JPEG、PNG、KTX2 最终数量和字节数。
- 因完整优化候选更大或无效而回退普通 B3DM 的瓦片数。
- 转换耗时、单瓦片两个候选的最大合计字节数，以及估算的纹理解码内存变化。

纹理解码内存是跨设备估算值，日志必须明确标注“estimated”。逐 primitive 细节只写
调试日志，普通级别不输出海量重复警告。统计聚合必须支持当前并行转换流程。

## 10. 测试策略

### 10.1 单元测试

- 所有受支持拓扑的 DrawArrays 和 DrawElements 转换及预期绕序。
- 退化三角形、越界索引、非法计数和不支持模式。
- 多 primitive 中一个失败、其他成功的局部回退。
- 简化候选不修改源 Geometry。
- Draco 局部顶点重映射、属性一致性和独立 bufferView/属性 ID。
- 14 位位置量化配置不回退。
- RGB 行填充、RGBA 透明通道、JPEG/PNG/KTX2 实际大小选择。
- KTX2 并发编码、失败回退、MIME 与扩展一致性。
- 统计聚合在线程并发下计数和字节数准确。

### 10.2 集成测试

- 构造完整普通与优化 B3DM，验证优化更大时输出普通候选。
- 验证 GLB/B3DM 长度、BufferView、Accessor 和扩展引用。
- 验证同一测试场景的瓦片数量、变换和包围体不因压缩开关改变。

### 10.3 当前项目数据集验收

使用当前项目分别执行普通命令和带三个优化开关的命令，输入均为
TAOYUAN-V2.1，并都使用 `--skip-missing`。验收不读取外部项目输出。

## 11. 验收标准

1. 同一输入下，每个最终 B3DM 字节数不大于当前项目生成的普通候选。
2. 最终 B3DM 总字节数和输出目录总字节数不大于当前项目普通输出。
3. 两种输出的瓦片数量、tileset 层级、坐标变换和包围体一致。
4. 不产生无效 GLB/B3DM、越界引用、错误扩展声明、纹理丢失或模型破碎。
5. Draco 和 KTX2 只在实际成功且被采用时声明扩展。
6. 位置量化保持 14 位，简化默认误差和比例保持不变。
7. 全量转换完成后输出第 9 节规定的聚合统计。
8. 转换时间和峰值候选内存被记录；没有随瓦片数量持续增长的内存泄漏。

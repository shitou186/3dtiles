# OSGB 转 3D Tiles：自适应压缩说明

本项目的 OSGB 转换支持网格简化、Draco 几何压缩和 KTX2 纹理压缩。三项能力默认关闭；启用后采用“生成候选、验证候选、按最终字节选择”的策略，优化失败不会直接使整个瓦片失败。

## 命令行参数

### `--enable-simplify`

为受支持的面 primitive 生成网格简化候选。每个 primitive 独立处理：拓扑不支持、索引或属性无效、简化失败，或者简化后没有收益时，只让当前 primitive 回退到原始几何；同一瓦片内的其他 primitive 仍可继续优化。该参数不会改变 `--skip-missing`、坐标转换、瓦片层级或几何误差的语义。

### `--enable-draco`

为每个可压缩 primitive 独立生成 Draco 候选。编码失败、数据无效或没有体积收益时，仅当前 primitive 使用未压缩表示；只有最终实际采用 Draco 的 primitive 才会声明 `KHR_draco_mesh_compression`。客户端若要渲染被采用的 Draco 候选，必须支持该扩展。

### `--enable-texture-compress`

在保留标准纹理候选的同时生成 KTX2 候选。无透明通道的标准候选为 JPEG，有透明通道的标准候选为 PNG；KTX2 只有在编码有效且完整编码字节数不大于对应 JPEG/PNG 时才会被采用，否则自动回退到标准纹理。只有最终实际采用 KTX2 的纹理才会声明 `KHR_texture_basisu`，因此开启参数不代表每张纹理都会输出为 KTX2。

## 完整瓦片回退保证

只要任一上述优化参数启用，每个瓦片都会从同一份已加载的 OSGB 场景生成两个完整候选：

1. 当前项目基线候选：不简化、不使用 Draco，纹理使用 JPEG/PNG。
2. 优化候选：按命令行参数应用局部简化、Draco 和自适应 KTX2。

项目会验证完整、对齐后的 B3DM，而不是只比较某个 Draco 数据块或纹理数据块。优化 B3DM 仅在结构有效且最终字节数不大于基线 B3DM 时采用；优化候选无效、构建失败或体积更大时，整个瓦片回退到当前项目生成的基线候选。基线候选本身无效仍属于转换错误，不会被优化回退掩盖。

这一保证以单个 B3DM 为单位，不依赖其他转换项目，也不拿外部项目输出作为基准。坐标、包围体和 tileset 层级继续使用基线构建结果。

## 性能与内存代价

自适应选择需要构建并比较候选，因此开启优化后转换耗时通常会增加。单个瓦片选择期间，内存中最多同时保留基线和优化两个完整 B3DM 候选；聚合日志中的 `peak candidate bytes` 记录两者合计字节数的峰值。纹理标准候选会在同一瓦片的两次构建之间复用，但这不消除双候选的峰值内存开销。

转换结束时会输出一次聚合摘要，包括基线/最终 B3DM 字节数、优化采用和整瓦片回退数量、primitive 简化与 Draco 统计、JPEG/PNG/KTX2 数量和字节数、耗时、候选峰值字节数，以及明确标为 `estimated` 的纹理解码内存估算。

## 示例

```bash
# 仅生成当前项目基线输出
./target/debug/_3dtile -f osgb -i /path/to/osgb -o /path/to/baseline --skip-missing

# 启用全部自适应优化
./target/debug/_3dtile -f osgb -i /path/to/osgb -o /path/to/optimized \
  --enable-simplify \
  --enable-draco \
  --enable-texture-compress \
  --skip-missing
```

`--skip-missing` 只跳过缺失的 PagedLOD 文件；必需源数据无效、基线 B3DM 无效等错误仍会导致转换失败。

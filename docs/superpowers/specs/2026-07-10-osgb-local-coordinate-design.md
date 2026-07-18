# OSGB 局部坐标与地理定位修复设计

## 目标

修复 EPSG/WKT 倾斜摄影数据生成的 `boundingVolume.box` 落入数百万米坐标范围的问题，同时保持 `CoordinateTransformer::ToWGS84()`、`ToECEF()` 和绝对源坐标转换的正确语义。

转换完成后应满足：tile 顶点和边界体积位于根节点局部坐标系；根 `tileset.transform` 负责唯一一次 ENU→ECEF 定位；ECEF 平移量为数百万米是正常现象。

## 根因

现有模型只记录源 CRS 是 EPSG、WKT、ENU 或 LocalCartesian，没有记录顶点是绝对源坐标还是相对 `SRSOrigin` 的偏移。CRS 类型和顶点存储方式是两个独立维度。让所有 EPSG/WKT 分支直接返回原值虽然能隐藏当前症状，但会破坏通用转换接口。

## 采用方案

在 `CoordinateSystem` 中增加：

```cpp
enum class CoordinateStorage {
    Absolute,
    RelativeToOrigin
};
```

EPSG/WKT 工厂默认使用 `Absolute`，保证未迁移调用点维持通用绝对坐标语义。OSGB 元数据入口了解数据源约定，因此在入口层解析源 CRS 并显式选择：地理 CRS 使用 `Absolute`；投影 CRS 使用 `RelativeToOrigin`。通用转换器不再通过 CRS 类型猜测存储方式。

## 转换规则

### ToWGS84

- `Absolute`：直接把输入作为源 CRS 绝对坐标交给 OGR。
- `RelativeToOrigin`：先加 `GetSourceOrigin()`，再交给 OGR。
- 两种模式都必须保持“返回 WGS84 经纬高”的接口契约。

### ToLocalENU

- `RelativeToOrigin`：输入已经是根节点局部偏移，直接返回；根 transform 负责地球定位。
- `Absolute`：执行源 CRS→WGS84→ECEF→局部 ENU 的完整转换。
- ENU 与 LocalCartesian 保持现有分支语义。

当前新增但未接入的 `CoordinateTransformer::IsSourceGeographic()` 删除。地理/投影判断只在了解 OSGB 存储约定的元数据入口执行。

## 备选方案

- 增加 `ToTileLocal(point, isRelative)`：改动小，但布尔参数容易误用。
- 所有 EPSG/WKT 直接返回：会破坏绝对投影坐标、地理坐标、`ToWGS84()` 和 `ToECEF()`，不采用。

## 错误处理

OGR CRS 导入和坐标转换检查返回值并记录错误；失败后不得继续把投影米值当作经纬度。存储模式不通过坐标数量级自动猜测，数量级只用于测试和诊断。

## 测试

1. 默认 EPSG/WKT 存储模式为 `Absolute`。
2. `EPSG:4326 + Absolute` 的 `ToWGS84()` 保持经纬度。
3. `EPSG:3857 + Absolute` 的源原点经 `ToLocalENU()` 后接近零，而不是保留数百万米。
4. `EPSG:3857 + RelativeToOrigin` 的数百米输入经 `ToLocalENU()` 后仍为局部量级。
5. `RelativeToOrigin` 的 `ToWGS84()` 先加源原点再执行 OGR。
6. 局部点应用根 ENU→ECEF 矩阵后才进入数百万米 ECEF 范围。

测试先在错误实现上失败，再编写最小生产代码使其通过。

## 范围

只修改坐标系统、转换器、OSGB 元数据初始化、坐标测试和测试构建入口；不处理当前工作区中的网格简化、几何误差、URI 或缺失文件改动。

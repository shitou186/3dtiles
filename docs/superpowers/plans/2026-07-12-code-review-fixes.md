# Code Review Fixes Implementation Plan

**Status:** 已完成，并分别收录在 `b54e605`（坐标修复）和 `be2bb8f`（转换与资源处理加固）。

**Goal:** 修复当前 OSGB 坐标、Draco、错误传播和 CLI 失败语义中的高优先级问题。

**Architecture:** 保持现有 Rust→C FFI→C++ 转换结构。所有可能失败的转换和序列化操作改为显式返回状态；投影坐标统一转换到真正的原点局部 ENU；Draco 仅在能够为单个三角列表 primitive 生成匹配数据时启用，并按实际成功状态声明扩展。

**Constraints:** 不覆盖无关用户改动；先写失败测试；仅按审查通过的边界创建明确提交；未经用户授权不推送；不改变未涉及格式的公开 CLI 行为。

## Tasks

1. 为两分量 `SRSOrigin`、GLB 序列化失败、unsupported primitive 和 CLI 失败退出补回归测试并修复错误传播。
2. 用“源坐标还原→WGS84→ECEF→原点 ENU”实现 Absolute/Relative 投影坐标转换，并让失败可被调用者识别。
3. 将 Draco 压缩边界缩小到单个已验证的三角列表 primitive；多 primitive 或不支持模式安全回退未压缩输出。
4. 将 Shape FFI 的位置量化同步为 14 位，补充参数一致性检查。
5. 运行聚焦 C++/Rust 测试、完整可用构建和差异检查，记录无法在沙箱执行的验证。

## Completion record

- `b54e605 fix(osgb): keep geographic vertices in local ENU`：完成坐标存储语义、LocalENU、转换失败传播和坐标回归覆盖。
- `be2bb8f fix(osgb): harden conversion and asset processing`：完成 CLI/FFI/PagedLOD 错误语义、B3DM/URI 加固、14 位 Draco、纹理与简化回退，以及对应测试接入。
- 上述提交只说明稳定性和正确性修复；自适应 KTX2、逐 primitive 优化和完整 B3DM 体积保护仍属于后续压缩优化计划。

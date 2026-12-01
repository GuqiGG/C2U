# ue-plugin — UE5 插件（C++）

`C2UImporter`：读取 `.c2u` 场景文件（MessagePack），在 UE5 中生成玩家 Actor、
动画曲线和 Level Sequence。

尚未创建，需要先安装 UE5 和 Visual Studio 2022（C++ 游戏开发组件）。

读取格式见 `crates/c2u-scene/src/lib.rs`：所有数据已经是 UE5 坐标系
（厘米、X 前 / Y 右 / Z 上），插件不需要再做坐标转换。

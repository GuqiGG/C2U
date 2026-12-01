# C2U — CS2 Demo to Unreal Engine 5

> 把 Counter-Strike 2 的 `.dem` 录像转换成 Unreal Engine 5 场景与动画序列，用 UE5 的硬件光追、Lumen、Niagara 天气等能力渲染出电影级的视频。

**状态：** 早期开发。Rust 核心已能把 demo 转成 `.c2u` 场景文件；UE5 插件、桌面程序尚未开始。

## 快速开始（开发者）

```powershell
cargo build --release
# 查看 demo 概要（地图、时长、玩家、事件统计）
target/release/c2u info match.dem
# 转换为场景文件（.c2u = MessagePack；用 -o xxx.json 输出可读的 JSON）
target/release/c2u convert match.dem
# 查找本机 CS2 安装和地图
target/release/c2u locate
```

场景格式定义见 [crates/c2u-scene/src/lib.rs](crates/c2u-scene/src/lib.rs)，坐标已转换为 UE5 坐标系（厘米，X 前 / Y 右 / Z 上）。

---

## 1. 项目目标

### 核心目标
输入一个 CS2 demo 文件 → 输出一个可在 UE5 中直接打开并渲染的 Level Sequence（关卡序列）。

```
.dem ──► 解析 ──► 中间格式 (C2U Scene) ──► UE5 插件导入 ──► Level Sequence ──► Movie Render Queue ──► 视频
```

### 功能目标（分阶段）

| 阶段 | 目标 | 说明 |
|------|------|------|
| **M1 数据** | Demo 解析 | 每 tick 的玩家位置、视角、动作、武器、开火、投掷物、死亡、回合事件 |
| **M2 场景** | 地图导入 | 从用户本地 CS2 安装目录提取地图几何、材质、贴图并转换为 UE5 资产 |
| **M3 角色** | 角色与动画 | 玩家模型、武器模型导入；位移/开火/换弹/投掷/蹲下等动画驱动 |
| **M4 镜头** | 相机系统 | 第一人称 POV、第三人称跟随、自由电影机位、自动导播（击杀聚焦） |
| **M5 特效** | 效果还原 | 枪口火焰、弹道、烟雾弹（体积雾）、闪光、燃烧瓶、血迹、弹孔 |
| **M6 画质增强** | 超越原版画面 | 硬件光追 (HWRT) / Lumen / Path Tracing、**雨雪天气**（Niagara 粒子 + 湿润材质 + 水坑反射）、昼夜/时间切换、体积云与雾 |
| **M7 渲染输出** | 一键出片 | 自动配置 Movie Render Queue（分辨率、抗锯齿采样、运动模糊、EXR/ProRes 输出） |

### 发布形式
最终产品是一个**独立的桌面软件**，通过 **安装程序（`C2U-Setup.exe`）** 分发，不要求是单个 exe：
- 安装后有图形界面：选择 demo → 选回合/选玩家 → 设置天气、时间、画质 → 一键开始渲染
- 安装程序内含：主程序、UE5 插件、天气/特效资产、Source2Viewer 等依赖工具
- 首次启动时自动检测本机的 CS2 安装目录和 UE5 安装目录

**待定：UE5 的依赖方式**
- **方案 A（先做）**：要求用户自己安装 UE5，软件自动把插件装进去，并在后台通过命令行调用 UE5 完成导入和渲染，用户不用自己打开编辑器
- **方案 B（远期）**：随安装包附带一个打包好的 UE5 渲染程序，用户不需要安装 UE5（安装包会到数 GB，并且要解决运行时导入地图和光追兼容的问题）

### 非目标
- 不做实时回放（UE5 运行时实时播放 demo 可作为远期目标，但首要是离线高质量渲染）
- 不做游戏本体、不做反作弊相关的任何东西
- **不分发任何 Valve 的游戏资产**：地图、模型、贴图一律在用户本机从其合法安装的 CS2 中提取

---

## 2. 技术语言选型

**结论：Rust 做核心，C++ 做 UE5 插件，Python 做编辑器自动化。** 用 Rust 是合理的选择，但 UE5 那一侧绕不开 C++。

| 模块 | 语言 | 理由 |
|------|------|------|
| Demo 解析 / 数据处理 / CLI | **Rust** | 社区已有成熟的 CS2 demo 解析库 [demoparser2](https://github.com/LaihoE/demoparser)（Rust 编写）；性能好、内存安全，适合处理大量 protobuf + 位流数据 |
| 桌面程序界面 | **Tauri**（Rust 后端 + Web 前端） | 后端直接复用 Rust 代码；自带打包工具，可直接生成 Windows 安装程序（NSIS `setup.exe` / MSI）；Win11 自带 WebView2，安装包小 |
| 中间格式定义 | Rust（serde） | 由 Rust 定义 schema，输出二进制（如 MessagePack / FlatBuffers）+ 可读 JSON 调试版 |
| 地图 / 模型提取 | 调用外部工具 | Source 2 资源格式（`vmap_c`/`vmdl_c`/`vtex_c`）最成熟的解析器是 [ValveResourceFormat / Source2Viewer](https://github.com/ValveResourceFormat/ValveResourceFormat)（C#）。初期直接调用其 CLI 导出 glTF，由 Rust 做编排，不重复造轮子 |
| UE5 插件（导入器、Sequence 生成、角色驱动） | **C++** | UE5 原生插件只能用 C++；读取 C2U 中间格式、生成 Actor / Skeletal Mesh 动画 / Level Sequence 轨道 |
| 编辑器自动化 / 批处理 | Python（UE Editor Scripting） | 材质批量替换、渲染队列配置、一键流水线脚本 |
| 天气 / 特效 | UE5 蓝图 + Niagara + 材质 | 雨、湿润表面、水坑、烟雾体积等以 UE 资产形式随插件提供 |

### 为什么不全用 Rust？
- UE5 的插件 API 是 C++，Rust 通过 FFI 接入成本高、调试困难，收益不大。
- 合理分工：**Rust 负责"把 demo 变成干净的数据"，C++ 负责"把数据变成 UE5 里的东西"**，两者通过文件格式解耦，可以独立开发和测试。

---

## 3. 架构草图

```
c2u/
├── crates/
│   ├── c2u-demo/        # Rust：封装 demoparser2，提取每 tick 状态与事件
│   ├── c2u-scene/       # Rust：中间格式 schema（玩家轨迹、事件、相机、元数据）
│   ├── c2u-assets/      # Rust：调用 Source2Viewer CLI 提取地图/模型，转 glTF/FBX
│   └── c2u-cli/         # Rust：命令行入口  c2u convert match.dem -o out/（调试/批处理用）
├── third_party/
│   └── csgoproto/       # 内置的 CS2 协议定义（来自 demoparser，免去编译时装 protoc）
├── app/                 # Tauri 桌面程序（主程序界面）
├── installer/           # 安装程序配置（NSIS / MSI）
├── ue-plugin/
│   └── C2UImporter/     # C++：UE5 插件，导入 .c2u 文件并生成 Level Sequence
├── ue-content/          # UE5 资产：天气系统、湿润材质、特效、相机预设
└── scripts/             # Python：UE 编辑器自动化、渲染批处理
```

### 关键技术难点（提前标注）
1. **坐标系转换**：Source 2 为 Z-up 右手系、单位 inch；UE5 为 Z-up 左手系、单位 cm（1 inch = 2.54 cm）。
2. **动画还原**：demo 里没有完整骨骼动画，只有位置/速度/朝向/状态，需要在 UE 侧用动画蓝图（Blend Space + 状态机）根据这些参数重建动画。
3. **tick 插值**：demo 为 64 tick，视频常为 60/120fps，需要平滑插值（位置线性/样条、旋转四元数 slerp）。
4. **材质转换**：Source 2 材质 → UE5 PBR 材质的映射与批量替换，以及给所有表面加"湿润"参数以支持下雨。
5. **烟雾弹**：CS2 的体积烟雾需要用 UE 的 Heterogeneous Volume 或 Niagara 体积重建。

---

## 4. 环境要求（暂定）

**最终用户：** Windows 10/11、已安装 CS2；方案 A 下还需要 UE5。

**开发者：**
- Rust stable（最新版）
- Node.js（Tauri 前端用）
- Unreal Engine 5.4+（硬件光追需要支持 DXR 的显卡，建议 RTX 30 系及以上）
- 本机已安装 Counter-Strike 2（用于提取地图与模型资产）
- Source2Viewer CLI

## 5. 许可证
代码建议采用 MIT 或 Apache-2.0（Rust 生态惯例，双许可）。
Counter-Strike 2 及其资产版权归 Valve Corporation 所有，本项目与 Valve 无关联。

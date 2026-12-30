# C2U — CS2 Demo to Unreal Engine 5

CD2U5 / CS2 Demo To UE5 is a realistic renderer for animators: it removes the large step of making UE5 CS videos. Now you only need a `.dem` and the CS2 game.

> 把 Counter-Strike 2 的 `.dem` 录像在 Unreal Engine 5 中回放，用 UE5 的硬件光追、Lumen、Niagara 天气等能力渲染出电影级的视频。最终是一个独立的桌面软件，用户不需要安装 UE5。

**状态：** 早期开发。Rust 核心能把 demo 转成 `.c2u` 场景文件，并从本机 CS2 导出完整地图（几何 + 材质贴图，不含光照）；UE5 插件能在运行时加载地图并回放玩家移动（目前用彩色圆柱代替角色），并有自己的天空与昼夜系统（真实太阳轨迹、大气、体积云、动态阴影、Lumen GI，可任意调时间），地图自带的灯具也会按真实流明和色温亮起；角色、特效、天气、出片和桌面程序尚未开始。

## 快速开始（开发者）

```powershell
cargo build --release
# 查看 demo 概要（地图、时长、玩家、事件统计）
target/release/c2u info match.dem
# 转换为场景文件（.c2u = MessagePack；用 -o xxx.json 输出可读的 JSON）
target/release/c2u convert match.dem
# 查找本机 CS2 安装和地图
target/release/c2u locate
# 从本机 CS2 导出地图为 glTF（缓存在 %LOCALAPPDATA%\C2U\maps，CS2 更新后自动重新导出）
target/release/c2u map de_mirage
# 调节自动生成的法线强度（默认 1，0 保留源材质）
target/release/c2u map de_mirage --normal-strength 0.6
```

首次使用前下载外部工具（Source2Viewer CLI，约 68 MB，固定版本并校验 SHA256）：

```powershell
powershell -ExecutionPolicy Bypass -File scripts/fetch_tools.ps1
```

场景格式定义见 [crates/c2u-scene/src/lib.rs](crates/c2u-scene/src/lib.rs)，坐标已转换为 UE5 坐标系（厘米，X 前 / Y 右 / Z 上）。

**一键查看（自由视角）**：

```powershell
powershell -ExecutionPolicy Bypass -File scripts/play.ps1 -Demo path\to\match.dem -Time 17.5
```

双击 [play.bat](play.bat) 启动，或用 [play-no-rt.bat](play-no-rt.bat) 关闭硬件光追、继续使用软件 Lumen。两个启动器都可拖入 `.dem`，默认从 19:30 浅夜开始。普通查看器用 Lumen 表面缓存减轻预览开销，需要命中点光照时可用 `scripts/play.ps1 -Cinematic`。开启 HUD 提示可查看 FPS 和 Game、Render、RHI 帧时间。

自动转换 demo、导出地图、编译并打开窗口（加载地图约 20 秒）。按键：WASD + 鼠标飞行，E/Q 上下，
Shift 加速；K 暂停，J/L 后退/前进 5 秒，[ ] 调播放速度；1～0 切到第 N 名玩家的第一人称，F 回到自由视角；
T/G 调时间（按住连续调），V 开关云，U 切换暴雨，H 隐藏提示。按 Tab 或 M 操作左下角磨砂面板，可导入本机 `.dem`、选择地图预览、跳到上一或下一回合，以及单独控制 Lumen、硬件光追、命中点光照和地图灯。用 `-noraytracing` 启动后，启用硬件光追需要移除该参数并重启。

**提前准备地图光照缓存**：已有原生地图包时可运行以下命令。

```powershell
powershell -ExecutionPolicy Bypass -Command '& scripts/bake-native.ps1 -Map "$env:LOCALAPPDATA/C2U/maps/de_mirage/de_mirage.gltf" -Scene target/play/spirit-vs-heroic-m2-mirage.c2u -Stage MapLighting'
```

该步骤会等待 UE 完成网格距离场和 Lumen 网格卡片，并使用本机 UE 派生数据缓存供出片调用。首次生成原生地图包时，可将阶段改为 `-Stage Map,MapLighting`。 [烘焙脚本](scripts/bake-native.ps1)

批量准备 Dust II、Nuke 和 Anubis 的地图光照缓存。关闭 C2U 查看器后执行，脚本会逐张复用或生成原生地图包，再完成光照预热。

```powershell
powershell -ExecutionPolicy Bypass -File scripts/bake-map-lighting.ps1
```

在编辑器里回放：先用 `c2u map <地图名>` 导出地图，再用 UE 5.8 打开 `renderer/C2URenderer.uproject`，
在关卡里放一个 `C2U Replay Actor`，把 `Scene File` 设为转换好的 `.c2u` 文件，点 Play。地图会按场景里的地图名自动加载。

测试：

```powershell
cargo test --workspace
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_tests.ps1      # C++ 读取部分（不需要 UE）
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_ue_tests.ps1   # UE 自动化测试 + 地图截图（target/ue-snapshots）
```

---

## 1. 项目目标

### 核心目标
输入一个 CS2 demo 文件 → 输出渲染好的视频。

```
.dem ──► Rust 解析 ──► 中间格式 (.c2u) ──► UE5 渲染程序运行时回放 ──► Movie Render Queue ──► 视频
                                              ▲
                     用户本机 CS2 ──► 提取地图/模型 ┘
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
- 首次启动时自动检测本机的 CS2 安装目录

**已决定：安装包自带打包好的 UE5 渲染程序，用户不需要安装 UE5 / Epic 启动器。**

```
C2U-Setup.exe
 ├─ C2U.exe              主程序界面（Tauri / Rust）
 └─ Renderer/            由 renderer/ 工程打包出的 UE5 程序（预计 1～3 GB）
```

- 渲染程序在运行时读取 `.c2u` 和地图，因此回放逻辑全部写在插件的运行时模块里，编辑器和打包版行为一致
- 只有开发者需要安装 UE5（当前用 5.8）
- 地图不随安装包分发：首次使用某张地图时，从用户本机 CS2 导出为 glTF（Mirage 约 6 秒、315 MB）并缓存，渲染程序运行时用 glTFRuntime 加载（无 Nanite）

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
| UE5 插件与渲染程序（回放、角色驱动、出片） | **C++** | UE5 原生插件只能用 C++；读取 C2U 中间格式，运行时驱动玩家、相机和特效 |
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
│   ├── c2u-assets/      # Rust：定位 CS2，调用 Source2Viewer CLI 导出地图为 glTF 并缓存
│   └── c2u-cli/         # Rust：命令行入口  c2u convert match.dem -o out/（调试/批处理用）
├── third_party/
│   └── csgoproto/       # 内置的 CS2 协议定义（来自 demoparser，免去编译时装 protoc）
├── app/                 # Tauri 桌面程序（主程序界面）
├── installer/           # 安装程序配置（NSIS / MSI）
├── renderer/            # UE5 宿主工程，打包成独立渲染程序
│   └── Plugins/glTFRuntime/  # 内置的第三方插件（MIT），运行时加载 glTF 地图
├── ue-plugin/
│   ├── C2UImporter/     # C++：UE5 插件，读取 .c2u 并在运行时回放
│   └── tests/           # 读取部分的独立测试 + UE 自动化测试脚本
├── ue-content/          # UE5 资产：天气系统、湿润材质、特效、相机预设
├── scripts/             # fetch_tools.ps1（下载外部工具）、以后的自动化脚本
└── tools/               # 下载的外部工具（不进 git）
```

### 关键技术难点（提前标注）
1. **坐标系转换**：Source 2 为 Z-up 右手系、单位 inch；UE5 为 Z-up 左手系、单位 cm（1 inch = 2.54 cm）。
2. **动画还原**：demo 里没有完整骨骼动画，只有位置/速度/朝向/状态，需要在 UE 侧用动画蓝图（Blend Space + 状态机）根据这些参数重建动画。
3. **tick 插值**：demo 为 64 tick，视频常为 60/120fps，需要平滑插值（位置线性/样条、旋转四元数 slerp）。
4. **材质转换**：目前用 glTFRuntime 的通用 PBR 材质；导出的 glTF 里保留了原始 vmat 参数（extras），以后可据此换成自己的主材质，并加"湿润"参数以支持下雨。
6. **地图完整性**：Source2Viewer 目前不导出 3D 天空盒（地图外的远景），需要另外补。
5. **烟雾弹**：CS2 的体积烟雾需要用 UE 的 Heterogeneous Volume 或 Niagara 体积重建。

---

## 4. 环境要求（暂定）

**最终用户：** Windows 10/11、已安装 CS2、支持 DX12 硬件光追的显卡（建议 RTX 30 系及以上）。

**开发者：**
- Rust stable（最新版）
- Node.js（Tauri 前端用）
- Unreal Engine 5.8（Epic 启动器安装，不需要调试符号）
- Visual Studio 2022 Build Tools：C++ 工具集 + .NET Framework 4.8 SDK（UE 编译工具需要）
- 本机已安装 Counter-Strike 2（用于提取地图与模型资产）
- Source2Viewer CLI（`scripts/fetch_tools.ps1` 下载）

## 5. 许可证
代码建议采用 MIT 或 Apache-2.0（Rust 生态惯例，双许可）。
Counter-Strike 2 及其资产版权归 Valve Corporation 所有，本项目与 Valve 无关联。

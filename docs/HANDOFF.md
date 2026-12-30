# C2U 交接文档（进度、决策、怎么继续）

> 写给接手的人 / AI agent。最后更新：2026-12-02。先读这份，再读 `README.md` 和 `ue-plugin/README.md`。
> 用户用中文沟通，回复请用中文。

## 1. 项目是什么

把 CS2 的 `.dem` 录像，放到 **UE5 里用硬件光追 + Lumen 渲染成电影级视频**（以后还要下雨等天气）。

**已定的大方向（用户确认过，不要推翻）：**

- **独立软件**，用安装包 `C2U-Setup.exe` 分发（不要求单 exe）。用户**不需要装 UE5 / Epic**：安装包自带一个由 `renderer/` 工程打包出来的 UE5 渲染程序。
- **不分发任何 Valve 资产**：地图、模型、贴图都在用户本机从 CS2 安装目录现场导出并缓存（软件体积小，但依赖用户的 CS2）。
- 语言：**Rust**（demo 解析、数据、导出、以后的 Tauri 桌面程序）+ **C++**（UE 插件）+ PowerShell 脚本。
- **地图原有的烘焙光照一律不用**，光照全部由我们自己的动态系统负责（可以任意调时间）。地图自带的灯具要亮。
- 用户要"**真实**"：物理单位（lux、lumens、EV100）、真实太阳轨迹、硬件光追。

## 2. 当前进度（全部能跑、有测试）

```
.dem ─► c2u convert ─► .c2u 场景（玩家每 tick 状态 + 事件，已转 UE 坐标）
用户 CS2 ─► c2u map ─► glTF 地图 + 贴图 + <map>_lights.json（缓存于 %LOCALAPPDATA%\C2U\maps）
                         │
UE 渲染程序（renderer/ + ue-plugin/C2UImporter）：运行时加载地图、回放玩家、自己的天空/光照
```

| 模块 | 状态 |
|------|------|
| Rust demo 解析（`crates/c2u-demo`，基于 LaihoE/demoparser） | ✅ 10 人、2918 事件、0.5 s |
| 场景格式（`crates/c2u-scene`，MessagePack/JSON，列式） | ✅ |
| 地图导出（`crates/c2u-assets`：Source2Viewer CLI → glTF，缓存、去掉特效面片、发光材质设亮度、导出 72 盏灯） | ✅ Mirage 约 6 s |
| UE 插件：读取 `.c2u`、插值回放、玩家代理（彩色圆柱 + 第一人称相机） | ✅ |
| UE 插件：运行时加载地图（glTFRuntime），与 demo 坐标对齐 | ✅ 测试验证 |
| 天空/昼夜（`C2USkyActor`）：真实太阳轨迹、月亮、大气、体积云、实时天光、雾、自适应曝光 | ✅ 截图验证 |
| 地图自带灯具（点光源/矩形面光，真实流明/色温）、发光材质 | ✅ 截图验证 |
| 室内漏光（单面屋顶 → 双面投影） | ✅ |
| 自由视角查看器（`scripts/play.ps1`，按键见 README） | ✅ 用户实际跑过 |
| 查看器控制面板（Slate，左下角：时间 0–24h、地图灯亮度、云、播放/暂停、进度条；Tab 或 M 切换鼠标） | ✅ 已编译，待用户实测 |
| 原版角色模型 + 原版武器（握姿来自原版第一人称 idle 动画），程序化步态/躯干 | ✅ 截图验证（手枪、AK、刀） |
| 法线 / 视差（POM） | ✅ 地图导出生成法线和 ORM 高度，UE 运行时加载 POM 主材质，见 §6 |
| 远景地面、星空、角色模型/动画、开火/投掷物/烟雾特效、下雨、出片（MRQ）、Tauri 桌面程序、安装包 | ❌ 未开始 |

**Git：** 只有 1 个提交（Rust 骨架）。**之后所有工作都未提交**（UE 插件、renderer 工程、地图导出、天空、灯光、脚本、测试）。用户之前没明确同意提交；接手后先问用户是否提交。提交时**排除 `renderer 5.8/`**（见 §7）。git 作者已设为仓库本地 `c2u-dev <c2u@localhost>`。**不要推到 GitHub**，用户明确说过先别。

## 3. 目录

```
crates/
  c2u-scene/   场景格式 + 坐标转换（coords.rs：Source (x,y,z) inch → UE (x,-y,z) cm，yaw/pitch 取反）
  c2u-demo/    demo → 场景（两遍解析：一遍玩家 tick，一遍事件——demoparser 同时要事件时会跳过 tick 数据）
  c2u-assets/  定位 CS2（Steam 注册表 + libraryfolders.vdf）、map_export.rs、gltf_cleanup.rs、lights.rs
  c2u-cli/     c2u info / convert / map / locate
third_party/csgoproto/   内置的 demoparser 协议代码（免 protoc，免编译时 clone 大仓库）
renderer/                UE 5.8 宿主工程（打包成独立渲染程序）
  Config/DefaultEngine.ini   SM6、硬件光追、Lumen HWRT 命中点光照、默认 GameMode/空关卡 等，均有注释
  Plugins/glTFRuntime/       第三方插件（MIT，固定提交，见 C2U_VENDORED.md）
ue-plugin/C2UImporter/   我们的 UE 插件（运行时模块 C2URuntime）
  C2USceneData.h/.cpp  纯 C++：.c2u 读取（自写 MessagePack 解码）、插值
  C2USolar.h/.cpp      纯 C++：太阳/月亮位置
  C2UReplayActor       回放：加载场景、地图、天空，逐帧驱动玩家
  C2UPlayerProxy       玩家代理（圆柱 + POV 相机）
  C2UMapActor          运行时加载地图 glTF + 灯具 JSON
  C2USkyActor          天空与昼夜
  C2UGameMode / C2UPlayerController   独立查看器（命令行参数、自由飞行、快捷键、屏幕提示）
  Private/Tests/       UE 自动化测试（读取、回放、地图对齐、截图）
ue-plugin/tests/         独立 C++ 测试（不需要 UE）+ 测试脚本
scripts/fetch_tools.ps1  下载 Source2Viewer CLI 21.2（校验 SHA256）到 tools/（不进 git）
scripts/play.ps1         一键：转换 demo → 导出地图 → 编译 → 打开查看器
app/ installer/ ue-content/  只有 README 占位
out/      本地测试 demo 等（不进 git）；out/test_demo.dem 来自 demoparser 仓库（Mirage，15 分钟）
target/   编译产物、测试输出、截图 target/ue-snapshots/（不进 git）
```

## 4. 环境（这台机器）

- Windows 11；Rust 1.100（MSVC）；Node 26；Python 3（有 numpy/PIL，只用于测试/原型）
- **UE 5.8.4 在 `D:\UE_5.8`**（启动器的安装清单里没登记，脚本里写死了这个路径，可用 `-Engine` 改）
- VS 2022 **Build Tools**（MSVC 14.44、Win SDK 26100、**.NET Framework 4.8 SDK**——UE 编译必须）
- CS2 在 `D:\steam\steamapps\common\Counter-Strike Global Offensive`；显卡 NVIDIA（支持光追）
- Source2Viewer CLI 在 `tools/source2viewer/`（用 `scripts/fetch_tools.ps1` 获取）

## 5. 怎么构建 / 测试 / 运行

```powershell
cargo test --workspace                                                     # Rust 单元测试
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_tests.ps1     # 独立 C++ 测试（读取/插值/太阳，对照 Rust 输出）
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_ue_tests.ps1  # 导出测试地图→编译 UE→分进程运行 7 个自动化测试和截图
powershell -ExecutionPolicy Bypass -File scripts/play.ps1 -Time 21         # 打开查看器（自由视角）
```

- UE 测试结果：`target/ue-automation/index.json`；截图：`target/ue-snapshots/*.png`（**改了画面相关的东西一定要看截图**，测试通过 ≠ 好看）。
- 最近一次全部 UE 测试：7 个通过，天空截图仍有一条非 Nanite 的 VSM 工作队列溢出警告。
- 单独编译 UE：`D:\UE_5.8\Engine\Build\BatchFiles\Build.bat C2URendererEditor Win64 Development "-Project=<repo>\renderer\C2URenderer.uproject" -WaitMutex -NoHotReload`

## 6. 下一步（按用户最近的意愿排序）

### 进度记录（2026-12-04）

- **自然水面**：`C2UWaterRipples.*` 在镜头周围 24 m 窗口（256×256，约 9.4 cm/格）做波动方程模拟（波速约 2.3 m/s，阻尼 0.982），窗口随镜头整格滚动、波纹固定在世界里；暴雨每秒约 380 个雨滴扰动；脚在洪水里的玩家按速度持续扰动，移动时自然拖出 V 形尾波。每帧把高度场转法线上传。新材质 `M_C2U_FloodWater`（`generate_c2u_wet_materials.py` 的 `flood_water_master`）：世界空间流动法线（弱，FlowStrength 0.12）+ 实时波纹法线（RippleWindow 外沿渐隐）重定向混合。地图 Actor 只在下雨时 Tick；离线截图/导出要手动推进（测试里 `Map->Tick` 90 帧）。
- ~~雨滴水花精灵~~：用户嫌假，已删除。洪水材质改为引擎 Single Layer Water + Water 插件的 `T_Water_TilingNormal_Waves_02`（两层不同尺度/方向）+ 实时波纹。
- **Niagara 雨（替换旧的自绘 CPU 雨丝）**：
  - 资产 `/Game/C2U/FX/NS_C2U_Rain` 由测试 `C2U.Generate.NiagaraRain`（`Private/Tests/C2UNiagaraRainGenerator.cpp`）用 UE 5.8 的 Niagara 外部编辑 API（`UNiagaraExternalEditUtilities`，实验性）从引擎模板 `Fountain` 生成：CPU 模拟、本地空间，每秒 6500 滴、寿命 0.9–1.4 s（约 7500 滴存活），24×24×18 m 盒子，9.5 m/s 斜落，速度对齐精灵 1.0–1.7 × 45–85 cm。生成后把编译状态、堆栈问题和全部输入写到 `target/niagara-rain.txt`。
  - 材质 `M_C2U_RainStreak`（`generate_c2u_wet_materials.py` 的 `rain_streak_master`，`C2U_ONLY=rain` 只生成它）：无光照半透明，按粒子寿命淡入淡出、近处 60–220 cm 淡出、DepthFade，**屋顶遮挡**：俯视高度图里低于“从天上落下第一个碰到的表面”的像素隐藏（室内、阳台下不下雨，门口外照下）。
  - 运行时 `UC2UStormRainComponent`（`Private/C2UStormRain.*`，继承 `UNiagaraComponent`）：跟随镜头（盒子在眼睛下 4 m 到上 14 m），用户参数 `RainMaterial` 绑定 MID；`RainColor` 按日照；遮挡图 128×128、40 cm/格（51 m），镜头离中心 6 m 后每帧 16 行重建，切镜（>15 m）一次建完。
  - **为什么 CPU 不用 GPU**：渲染器在 SceneCapture 里不更新 GPU 粒子（`FSceneView::AllowGPUParticleUpdate()` 排除 `bIsSceneCapture`），导出和截图测试都用 SceneCapture。ViewRecycler 模板也依赖玩家相机，所以弃用。
  - 坑：新建 Niagara 系统默认 SystemState 是“播放一次 5 秒”，已改为无限循环；`SetEmitterData` 传部分 JSON 会重置其余属性（发射器从此被禁用），所以 SimTarget/本地空间直接在 C++ 里设；必须 `RequestCompile(true)` 强制编译，否则系统脚本过期、发射器读到 Disabled。
  - 坑：`EDIT.delete_all_material_expressions` 对已被 Niagara 引用的材质会断言崩溃（`!IsRooted()`），重新生成 `M_C2U_RainStreak` / `M_C2U_FloodWater` 前先删掉对应 `.uasset` 再跑 `C2U_ONLY=rain|flood`。
  - `C2U.Render.SkySnapshots` 的离线循环现在每次捕获都 `++GFrameCounter`（同导出的 `BeginMovieFrame`），否则同一引擎帧内 Tick 函数只跑一次，Niagara 不推进。
- **导出改为“查看器自录”**（`render-clip.ps1` → `UnrealEditor-Cmd -game -RenderOffScreen -ResX=1920 -ResY=1080 -ForceRes -C2URecord=<frames> -C2UStart= -C2USeconds= -C2UPov= -C2UProgress=`，逻辑在 `AC2UGameMode::TickRecording/OnRecordShot`）：
  - 原因：旧导出（测试 `C2U.Export.PlayerMovie`，独立世界 + SceneCapture）里引擎会关掉 GPU 粒子更新、实时天光捕获（`ReflectionEnvironmentRealTimeCapture.cpp` 跳过 `bIsSceneCapture`），画面偏冷发灰过曝，也没有 HUD，玩家姿势走的是另一套更新。
  - 现在：固定步长 1/30 s（`FApp::SetUseFixedTimeStep`），同步导入；先暂停在起点 60 帧让曝光/雨/波纹稳定并等着色器编译完，再播放；每帧 `FScreenshotRequest(bShowUI)` → `OnScreenshotCaptured` → 线程池写 `frame-%06d.jpg`；写完自己退出（退出码 0）。日志行 `C2U movie: player N name, F frames at 30 fps` 照旧给脚本数帧。
  - 录制进程不建面板/播放条/状态条，只留 HUD（比分、击杀、观战名牌、准星）；观战名牌下移到底部。
  - 查看器也加了 `-C2UStart=<秒> -C2UPov=<槽位>`（配合 `-C2UShot` 时暂停在该帧），方便和导出帧对比。
  - 验证：上海 demo 85 s / 74 s，1920×1080，与查看器同一时刻截图一致（暖色黄昏、水面反射、HUD）。
  - 未验证：画面里有其他玩家时的姿势（这次片段里没有同框队友）；近处水面偶有大块白色反光；1/30 步长下动态模糊较重。
- 阴影页池 2048 → 4096（之前导出有阴影页池溢出，阴影丢失）。
- **下雨 = 夜里**（用户要求）：开暴雨时时间自动跳到当地天文夜（太阳 −18°，`StormTwilightElevationDeg`；无交点时 22:30），不再是 −5.5° 黄昏。暴雨夜单独的自动曝光范围 `StormNightExposureEV100 = (-0.2, 2.5)`（晴夜仍是 (-1.5, 3.5)），去掉了夜间 +0.65 曝光补偿，补光 1.35 → 0.7 lux；之前曝光会把夜里拉成白天。雨丝夜间亮度 0.7 → 1.6，不透明度 0.32 → 0.2 → 0.05（用户要求 5%）。查看器帧率上限 60（`t.MaxFPS`，在 `AC2UGameMode::StartPlay` 设置，录制进程不设）。新增面板「夜间亮度」滑块（`NightLift` 0–1，默认 0.5，曝光下限最多再降 3.5 档，存 `GameUserSettings` 的 `C2U.Viewer`，导出通过 `-NightLift`/`-C2UNightLift=` 带上）。效果：天是黑的，路灯/门洞灯在水里反光，雨丝可见。`SkySnapshots` 的湿地面对比改在下雨的白天做，夜雨只检查不是全黑（fill 0.187）。
- 用户反馈“太暗了，啥也看不见”→ 加了「夜间亮度」滑块（默认 50%）；雨不透明度按用户要求定为 5%；查看器帧率上限 60（用户不在意性能）。
- **当前状态（12-04 收尾）**：上面最后三项（夜间亮度滑块、雨不透明度 5%、帧率上限 60）**还没编译、没测**——当时用户的查看器开着（Live Coding 锁住编译）。下次先关查看器编译 `C2URendererEditor`，再导出 85 s / 76 s 暴雨帧看亮度和雨。全部改动仍未提交。
- **项目主页 + 仓库**：`site/index.html`（中文单页，纯 HTML/CSS/少量 JS，素材在 `site/assets`，可直接用 GitHub Pages 发布 `site/`）。
  - 首屏背景是导出片段 `assets/clip.mp4`（8 s，1280 宽，3.1 MB，封面 `clip-poster.jpg`）：**页面滚动时播放、停止滚动约 0.16 s 后暂停**（用户要的效果，不是“滚到视频区才播”）；首屏和夜雨横幅有视差（`data-parallax`，系统开了“减少动态效果”时关闭）。
  - 下载区：源码 ZIP（`archive/refs/heads/main.zip`）、`git clone`、安装包标“即将推出”。网站改动**还没提交/推送**。
  - 仓库 https://github.com/GuqiGG/C2U（公开）是 **SHA-256 对象格式**，本地项目仓库是 SHA-1，不能直接 push/fetch。12-05 的做法：克隆到 `target/c2u-remote`（sha256），`git fast-export | git fast-import` 导入本地历史，合并 GitHub 的初始提交（README 保留项目版，加上用户那行英文简介），从那里 push，远程 main = `53d6c77`。想把项目 `.git` 换成 sha256 那份时 `.git` 被占用没换成；以后推送要么在 `target/c2u-remote` 里提交，要么关掉占用后替换 `.git`（旧的改名备份）。
  - 推送后才发现：`renderer/Content/C2U/Characters/T_C2U_PlayerWeaveNormal.uasset` 里含本机用户名（源图路径），已公开。
- **能不能发 release exe：暂时不能**（用户 12-05 问过）。原因：
  1. 查看器靠编辑器二进制跑（`UnrealEditor.exe -game`）。插件里 23 处 `WITH_EDITOR`：贴图运行时压缩在打包版里直接跳过（4096 贴图未压缩约 85 MB/张，会爆内存）；导出录制调用 `UnrealEditor-Cmd`；Niagara/材质生成器只在编辑器里。要出 exe 得先改成导出时预压缩/预处理，再 Cook + Package 并实测。
  2. 安装包（`installer/`，计划 Tauri + NSIS，含主程序、插件、Source2Viewer）一行没写。
  3. 这台机器没有 `gh`/GitHub 令牌，Claude 建不了 Release；exe 做好后用户网页上传，或装好 `gh` 登录后再做。
  - 网站下载区已如实写“即将推出”。打包版建议单独开一个会话做。
- 待做：落地水花（引擎原生方式：Niagara 第二个发射器，在遮挡图/水面高度上生成）；水面波纹中心的黑点；画面里有其他玩家时的姿势检查。

### 进度记录（2026-12-03 晚）

- **暴雨小洪水**（`AC2UMapActor::BuildStormWater`）：不再找坑洼，按约 42 cm 网格采样所有露天地面（向上射线判断露天，室内不进水），水面 = 地面 + 15 cm，相邻连通格子平滑两遍，形成连续水面；台阶/路沿高于水面的露出来。Mirage 约 1.19 万 m²、13 万三角形。代码生成可平铺的波纹法线贴图，下雨时地图 Actor 才 Tick，每帧滚动 `normalOffset`，水面在流动。验证截图：`C2U_TEST_WEATHER=1` 跑 `C2U.Render.SkySnapshots`（不设这个变量，weather_* 截图不会更新！）。
- **贴图压缩**（`C2UTextureCompression.*`）：人物/手套/武器导入后，把 glTFRuntime 生成的 BGRA 贴图用引擎压缩器重建为 DXT1/DXT5（颜色、遮罩）或 BC5（法线），内容哈希做源 ID → 第一次压缩、之后走 DDC 缓存；压缩完立刻 `Source.Reset()` 并释放原始贴图的 GPU 资源和像素（否则内存反而翻倍）。分辨率恢复：武器、第一人称 4096，第三人称 2048。只在编辑器二进制（现在的查看器）生效，将来打包版需要导出时压缩。
  - 实测（上海 Major，20 次随机跳转）：贴图显存 13–15 GB → 3.9 GB；加载后 4.4 → 1.6 GB。
  - 仍未解决：进程提交内存在大量随机跳转后仍到 ~38 GB，LLM 显示 31 GB 为 “Untracked”（不是引擎分配器，疑似 D3D12 驱动/显存溢出到系统内存），需要 PIX/D3D12 驻留分析。
- **燃烧弹火焰**：对照原版 `molotov_groundfire_child_base.vpcf`（`fire_explosion_1`，`m_flAddSelfAmount 1`，`m_flOverbrightFactor 2.5`）。黑边原因：我们的精灵材质是 alpha 混合，火焰暗红边缘在白天曝光下比地面暗，盖住地面。改为“近似加法”：颜色 ÷0.15、alpha ×0.15（加的光不变，遮挡只剩 15%）；火焰帧 128 → 256 px；边缘颜色外扩（避免缩放把透明黑像素混进边缘）；核心火焰改用原版 `fire_explosion_1`。
- **待办**：烟雾（原版是体素体积烟，现在 `C2UReplaySmoke` 用 Heterogeneous Volume，截图几乎看不见）；上面 31 GB 未跟踪内存；白天火焰可再加点不透明度（0.15 → 0.25）。

### 进度记录（2026-12-03）

**界面**：重做成中文磨砂 UI（Slate，`C2UUiStyle.*` 统一字体/颜色/毛玻璃）。Tab/M 打开左侧设置面板（内容/环境/灯光/画质），底部播放条（回合、速度、导出片段），右下状态条，H 显示中文快捷键卡。字体用系统微软雅黑 UI，缺字回退引擎 DroidSansFallback。调试：`-C2UPanel -C2UHelp -C2UShot=<png> -C2UShotDelay=<s>`（注意离屏 UI 截图里背景模糊不生效，要看真窗口）。

**内存/卡顿（崩溃根因已查清）**：`C2U.Perf.Replay` 测试（上海 Major Mirage，`Tests/C2UPerfTests.cpp`）测得：
- 崩溃不是显存不够，是**系统提交内存耗尽**：运行时从 glTF 导入的人物/武器皮肤贴图全是未压缩 BGRA，旧模型变垃圾后 60 秒 GC 才回收，跳几次进度条就 50 GB 提交。
- 已做：武器贴图上限 2048、第三人称人物 1024、第一人称手臂/手套 2048；内存守护（提交增长 1.5 GB 或系统余量 < 6 GB 时连做两次 GC + Trim）；拖进度条时不导入新皮肤（松手再加载）；武器皮肤后台异步导入（`UC2UWeaponImportTask`，仅查看器，测试/导出仍同步）；人物模型 LRU 钉住 24 个。
- 效果：拖动每步 201 ms → 18 ms；播放平均帧 40.8 ms → 6.6 ms。
- 还剩：人物模型（手套组合 × 两边 ≈ 40 个）仍是同步导入，每个约 0.65 s，换边/首次出现会卡；真正解法是导出时压缩成 BC 贴图 + 原生资源烘焙（`bake-native.ps1` 的 ReplayAssets 阶段被人用 `&& 0` 关掉了），做完也能恢复 4096。
- 测试截图注意：GPU 蒙皮按帧号选骨骼缓冲，seek 后要摆两次姿态（测试里的 `Seek()`），否则截到上一把武器的姿势。

**画面**：第一人称 CS:GO 式轻微晃动（8 字形，`ApplyViewAnimation`）；枪口闪光灯 9000 lm / 5 m / 90 ms + 间接光；后期开启泛光（Bloom 0.9）；下雨积水更深更大（22 cm、最多 40 个、半径约 3.5 m）；枪口火焰/弹道从原版枪口发出；导出片段时覆盖层显示实时预览。手套材质加布料光泽（Cloth 着色）和加深法线，对应 CS2 `csgo_customglove` 的 `F_CLOTH_SHADING`/`g_flSheenScale 2`（运动手套 | 树篱迷宫 = paint kit 10038 `sporty_green`，原版没有自发光通道，“发光感”来自布料光泽）。

**待办**：火焰/烟雾按原版重做（原版定义在 VPK 的 .vpcf/.vmat，用 Source2Viewer 解出来对照，比 IDA 看引擎代码更直接）；BC 压缩 + 原生烘焙；用户实测新 UI 磨砂和导出预览。

### 进度记录（2026-12-02）

已完成（未提交）：
- **步频**：按人类步频（1.5 + 0.24·m/s 步/秒，蹲走再慢 15%）累计步态周期，不再按距离硬换算。跑 635 cm/s → 3.0 步/秒，走 304 → 2.23，蹲走 199 → 1.68。
- **驼背**：躯干基础前倾从 −5° 改为 +1°，跑步前倾 −9° → −5°，视角俯仰对脊柱的影响 0.30 → 0.15，头部跟随俯仰 0.88 → 0.6（都加了限幅）。侧面截图 `gait_*.png` 已能看到整个人，站姿直立。
- **握枪**：手和手指来自原版第一人称 idle 动画第 0 帧（手相对 `wpn` 骨 = 武器模型的 `weapon` 骨），不是 `ag1_hand_r`（那个是朝枪管的挂点）。程序化手臂的 IK 目标也改成原版握点，左手放在步枪护木上。
- **刀**：bowie 等没有自带 idle 的刀，借用默认刀 `knife` 的握姿。
- **枪口**：开火的光/弹道起点改用原版枪口（idle 动画里的 `muzzle` 节点，映射到武器 `weapon` 骨），方向仍用程序化瞄准方向。
- **武器先加载再摆姿态**：`PosePlayer` 里 `ApplyWeaponAppearance` 移到 `PoseReplay` 之前，切枪那一帧握点不再用上一把枪的。
- **测试**：`run_ue_tests.ps1 -Only A,B` 现在能跑多个组；新增 `player_rifle.png`（步枪侧面）、`player_rifle_pov.png`（步枪第一人称）及"两手都在原版握点、左手在护木"的断言。
- **白天灯具**：`C2UMapActor` 的 `DayFixtureBoost` 当前为 60。此前从 6 调到 30（五倍），这次从 30 到 60（再翻倍）。正午局部照明和灯面自发光使用同一倍率。增益随太阳高度平滑过渡，夜间恢复原亮度。查看器面板的灯光滑块继续调节局部光源。
- **灯光验收**：UE 5.8 编译通过，关闭硬件光追时 `C2U.Render.SkySnapshots` 通过。Mirage 正午同机位、固定曝光开关灯对照，差异最大的机位有 1,289,379 个像素增加至少 12 级亮度。报告位于 `target/ue-fixtures-doubled/index.json`。
- **整场渲染暂停**：`2` 对应 Trahun <3 V。已生成 2 秒有声样片 `target/movie-slot2/Mirage-player-2-preview.mp4`，样片使用五倍调整前的灯光。整场视频尚未完成，按用户要求保持暂停。

- **回放特效与天气**：第一人称枪口焰使用当前武器动画挂点和第一人称投影，世界枪口仍负责照明。中弹血雾移到角色迎弹一侧。录像烟雾事件驱动浓局部体积雾，最多同时 8 个。按 `U` 或面板 `Heavy rain` 切换暴雨，启动脚本支持 `-Storm`。雨滴合批为单网格，最多 384 滴。

- **持枪、穿墙和碎裂**：第三人称根据原版武器握点约束支撑手，M4A4 和 M4A1-S 低头实录帧的左右腕误差均小于 0.001 cm。`F` 切到可穿墙的自由镜头。Mirage 的 VIP 狗洞、梯子侧封板和超市木百叶用原网格切碎，保留材质，倒回时恢复。新版转换器识别该 Mirage 录像中完整超市木百叶被删除且左残件同 tick 出现的实体状态变化，首个事件为 tick 2384。UE 优先采用有明确证据的破坏事件。VIP 和梯子侧现也从录像实体删除恢复时序，首个事件分别为 1996 和 4408。新版取消了穿越推断。验收报告见 `target/ue-shared-pose-final/index.json` 和 `target/ue-final-runtime/index.json`。
- **查看器更新**：默认 19:30 浅夜，开暴雨自动跳到深夜（见 12-04 记录）并为合格地表铺设反光湿膜。磨砂面板提供回合编号、计时、上一/下一回合、导入 DEM、地图预览和 Lumen / HWRT / 局部灯开关。
- **瞄准**：第三人称步枪管轴跟随录像视线，播放真实弹着时保留录像终点，缺记录时使用原始视角生成回放视觉弹道。原版第一人称 CT/T 袖片已恢复，肩端移出画面，保留前臂袖口。实录 M4A4、M4A1-S 均通过枪口方向与双手握点检查。
- **狙镜与音效**：原版狙镜贴图、击杀武器与爆头 SVG 从本机 CS2 提取。实录开镜回归覆盖 90° → 40° → 15° → 90°，爆头回退与本机图标检查通过。脚步、SSG 08 拉栓、AK 检视均有成功创建音源的日志。脚步目前使用混凝土音色，检视音效覆盖 AK 与默认刀。报告：`target/ue-hud-audio/`。
- **换图内存**：显式销毁旧回放地图后再清理并加载新地图。仅会话内换图使用 1024 纹理上限及中途内存保护，不影响 HUD 或冷启动画质。低余量时保留当前地图；若已在加载中才触及下限，则清理未完成地图并报错。NullRHI 中 Mirage → Anubis 成功且旧地图释放，返程因剩余 3175 MiB 被安全拒绝；GPU 连续往返仍待验收。报告：`target/ue-switch-release/test.log`。
- **体素烟雾**：原版 239 点预览快照烘焙为 64×64×40 三维密度纹理，开发版查看器使用 UE 异构体积渲染；未解码原版逐帧体素，打包版或本机快照缺失回退局部雾。验收 `target/ue-voxel-smoke-coordinates/index.json`。
- **实录涂装**：原导入录像的 13 个刀皮现均可导出；手套按录像型号、涂装及磨损选择本机生成的模型变体，无录像种子时近似。第一人称手套绑定截图回归通过。
- **观战**：顶部比分按录像回合结束、换边和回退更新。左右方向键循环存活玩家，阵亡后优先切活队友，无可用目标回到自由镜头。验收 `target/ue-recorded-final/index.json` 与 `target/ue-spectator-final/index.json`。
- **性能基准**：匹配骨骼名称、层级、绑定姿态及网格变换后，第三人称手套复用身体的步态、俯仰与双手解算。1080p 软件 Lumen 同机位采样的中位帧时从最初基线的 5.76 ms 降到 4.51 ms，游戏线程 4.40 → 3.34 ms，渲染线程 5.71 → 4.49 ms，GPU 3.31 → 3.17 ms。录像预览仍有 CPU 渲染线程瓶颈。原始 CSV 见 `target/ue-replay-perf/shared-pose.csv`。

待办：
- 用户实测控制面板（Tab/M 切换鼠标时 Slate 可能吃掉 Tab，所以加了 M）。
- 完整 UE 测试套件在加面板后没跑完（被中止让用户启动查看器），需重跑：`run_ue_tests.ps1`。
- 第一人称步枪截图偏暗（第一人称图元在截图里的光照），需单独看。
- 第三人称地面步态已接入本机 CS2 原版剪辑。`c2u locomotion` 缓存步枪、手枪、刀三组共 78 段 standing/crouched idle 和八方向走、跑、蹲走。用录像朝向、平面速度、蹲姿和步态相位采样，录像仍决定人物世界位置。第三人称武器跟随原版主手骨。
- 第三人称转身和空中动作已接入本机 CS2 原版剪辑。移动清单 v3 共 216 个动作键，覆盖步枪、手枪和刀的左右原地转身、四向起跳、空中蹲伏和落地。回放从录像状态重建动作触发和身体转向，头颈及腰背跟随录像俯仰。Mirage 实录截图和「原地转身脚步变化」「跳蹲屈腿」断言通过，见 `target/ue-air-turn/index.json`。独立起步仍待接入。
- 第一人称现使用本机视角动画图中的原版待机、检视、开火、换弹和起枪剪辑，驱动枪械挂点、肩肘腕和手指。当前 Mirage 清单有 26 组起枪、15 组开火/换弹。没有独立移动剪辑时，让原版整套待机骨架一起摆动。武器内部弹匣、枪机等零件的独立骨骼轨道仍待接入。

### 用户最新反馈（2026-12-01，待实施）

**第一人称与全身动画还原**

- 第一人称持枪视角不对，枪和刀的位置都对不上手，能看出手没有握住武器。核对原版相机相对变换、武器握点、左右手和手腕骨骼，恢复枪械的主手与支撑手接触，以及刀具的实际握持位置。
- 第三人称站姿不对，移动仍然僵硬。优先从本机 CS2 资源完整梳理原版动画图、剪辑、骨骼约束、武器挂点和状态过渡，按录像可读的输入与状态重建姿态。已有程序化步态供缺少资源或信号时回退。记录哪些状态或动画参数来自录像，哪些需要推断。
- 验收用连续片段检查第一人称持枪与持刀、开枪、换弹、检视和切换武器，确认握点在动作过程中持续对齐。第三人称检查持械站立、自然起步、横移探身、急停反向、蹲起与跳落地，确认躯干、肩臂与下肢协调。

**可视化菜单**

- 增加软件内的简洁可视化菜单。面板用磨砂半透明效果，边缘不画描边，靠柔和阴影区分层次。界面只放实际需要的控件。
- 优先把时间调节放进菜单，同时让现有播放和画质选项容易找到。当前两个 BAT 都默认从 21:00 开始，便于查看发光灯具。键盘 T 每次加 15 分钟，G 每次减 15 分钟，长按可连续调节。启动脚本可用 `-Time 12` 直接从正午进入。

### 优先参考的 CS2 → UE5 出片教程

用户指定后续参考这个教程，优先用于核对地图导入、录像数据转换、角色与武器动画以及 UE 出片流程。处理第一人称握点错位、持械站姿和动作衔接时，先从完整流程中核实教程如何导入及驱动这些资产，再决定哪些环节接入现有 C2U。以下工具和路径由用户提供。[Bilibili 教程（BV1bqnFzSE2o）](https://www.bilibili.com/video/BV1bqnFzSE2o/)

**教程工具与版本**

- UE EditingTools v4.0
- S2 Maps Tool
- CS2Parser & DataModel
- Blender 4.0
- Unreal Engine 5.6
- Counter-Strike 2 Workshop Tools

**教程中的 Windows 路径**

- UE 5.6 插件目录 — `C:\Program Files\Epic Games\UE_5.6\Engine\Plugins`
- CS2 地图目录 — `C:\Program Files (x86)\Steam\steamapps\common\Counter-Strike Global Offensive\game\csgo\maps`

当前机器使用 UE 5.8（`D:\UE_5.8`），CS2 地图目录在 `D:\steam\steamapps\common\Counter-Strike Global Offensive\game\csgo\maps`。后续准备复现时先确认教程工具和插件是否适配当前引擎版本。需要下载时沿用现有约定，先说明来源和大小，等用户同意。

### 既有事项

1. **重跑 UE 测试**确认 VSM 警告消失；让用户用 `play.ps1` 看新版本（SM6 首次启动要编译着色器，很慢）。
2. **法线 + 视差**（已接入）：
   - 调研结论：Mirage 376 种材质里 **243 种只有平的默认法线**（`default_normal_tga…png`，约一半表面），129 种有真实法线，**全部没有高度图**。很多老贴图只有 256×256。
   - 方案：在 `c2u map` 导出时（Rust，结果缓存）——平法线的材质：颜色亮度带通滤波 → 高度 → 法线；有真实法线的：周期 Poisson 积分 → 高度。高度存进 ORM（metallicRoughness）贴图的 alpha。
   - UE：用 Python 编辑器脚本生成**自己的主材质**（不透明/镂空/半透明三种，含引擎 `ParallaxOcclusionMapping` 函数），通过 glTFRuntime 的 `MaterialsConfig.UberMaterialsOverrideMap` + `bMaterialsOverrideMapInjectParams = true` 替换默认材质。这个主材质以后也是下雨（湿润/水坑）的基础。
   - 原型：`target/normal-proto/compare.png`（Python，numpy）。注意 POM 不改几何，光追阴影看不到；运行时 Nanite 不可用（打包版不能构建 Nanite）。
3. **远景地面**：地图外是大气的"星球地面"（地平线下一片平色）。Source2Viewer 不导出 3D 天空盒（`skybox_reference` 实体存在），需要自己补远景地形或至少大地面。
4. 星空 / 月相（现在月亮固定在太阳对面）。
5. 角色与武器已有原版模型加载及程序化回放。优先按上面的验收要求还原原版动画；投掷物、烟雾等事件特效继续列为后续事项。
6. 下雨天气（Niagara + 湿润材质）、Movie Render Queue 出片、Tauri 桌面程序、NSIS 安装包、打包渲染程序（`C2URenderer` Game 目标）。

## 7. 坑 / 必须知道的事

- **坐标**：场景用 Source (x,y,z)→UE (x,−y,z)×2.54。Source2Viewer + glTFRuntime 的地图落在 (−x,y,z)×2.54，所以 `C2UMapActor` 给整张地图转了 180°（有注释、有对齐测试 `C2U.Runtime.MapAlignment`）。灯具 JSON 已按场景约定转换，**不要**再转。
- **查看器开着时**编译会失败（Live Coding / DLL 被锁），导出地图到默认缓存也可能失败，导出和 UE 测试也会被启动互斥锁挡住；不要杀用户的查看器，等用户关。
- **PowerShell 5.1**：原生程序写 stderr 在 `$ErrorActionPreference="Stop"` 下会变成错误，脚本里用 Continue + `$LASTEXITCODE`。
- **Claude 的 Bash 沙盒**会虚拟化 `%LOCALAPPDATA%`：从 Bash 里删/替换 `%LOCALAPPDATA%\C2U\maps` 会报 os error 4395。用 PowerShell 跑就正常（用户自己跑不受影响）。
- Source2Viewer CLI 会把以点开头的输出目录（如 `.entities`）当文件名；临时目录不要用点开头。
- demoparser 的 `parser` crate 在 debug 下要关 overflow-checks（已在 Cargo.toml 设置）。
- **截图测试里蒙皮会滞后一次姿态更新**：GPU 蒙皮按帧号选骨骼缓冲，测试里不推进帧，seek 后只摆一次姿态，截图显示的是*上一次*姿态（曾经表现为"拿 AK 还是手枪姿势"）。测试里用 `Seek()`（同一 tick 调两次 `SetPlaybackTick`）再截图。实际播放每帧都更新，最多晚一帧，不受影响。关掉 `SetComponentSpaceTransformsDoubleBuffering` 没用。
- **武器 ↔ 角色骨骼表示**：武器用 glTFRuntime 默认基、角色用 LeftHanded，两者差绕 Z 的 180°。世界旋转 `Q * HalfTurnZ`，局部旋转（手指）共轭 `T * R * T⁻¹`，统一在 `WeaponToAgentHalfTurn()`。已用截图确认正确，别再改。
- 截图测试在无主视口环境里：天光需 `bRealTimeSkyCapture=false` + 手动 `USkyLightComponent::UpdateSkyCaptureContents`；材质要先"预热"渲染再等着色器编译完，否则是灰棋盘格。
- 运行时网格要 `bBuildLumenCards`（否则 Lumen 无反弹光、阴影纯黑）；要碰撞时 `bAllowCPUAccess`。
- 曝光：`r.EyeAdaptation.CachedLightingPreExposure=8`（覆盖 EV −4..16）；白天曝光范围 13.5–15.5、夜晚 −1–5（`C2USkyActor`）。
- 地图导出缓存的失效依据：CS2 buildid + 地图 vpk + 导出工具 + `EXPORT_SETTINGS_VERSION`（改了导出逻辑就 +1，现在是 5）。
- **`renderer 5.8/` 目录**（2.7 GB）不是我们建的，像是用户用编辑器打开工程时产生的副本。没动过；提交时排除，问用户是否删除。
- 用户关心流量/体积；下载任何东西（工具、引擎组件）前先说明来源和大小并征得同意。

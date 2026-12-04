# ue-plugin — UE5 插件（C++）

`C2UImporter`：读取 `.c2u` 场景文件，在 UE5 中回放玩家移动。所有逻辑都在运行时模块里，
所以编辑器（PIE）和打包后的独立渲染程序（`renderer/` 工程）行为一致。

## 结构

```
C2UImporter/
├── C2UImporter.uplugin
└── Source/
    └── C2URuntime/                     # 运行时模块
        ├── Public/
        │   ├── C2USceneData.h          # 场景数据、读取、插值（纯标准 C++，不依赖 UE）
        │   ├── C2USceneFile.h          # UE 入口：LoadSceneFile(FString 路径)
        │   ├── C2UReplayActor.h        # 回放 Actor：加载场景和地图、生成玩家、逐帧驱动
        │   ├── C2UMapActor.h           # 运行时加载 `c2u map` 导出的地图 glTF（不含光照）
        │   ├── C2USkyActor.h           # 自己的天空与昼夜：太阳/月亮/大气/体积云/天光/雾/曝光
        │   ├── C2USolar.h              # 太阳、月亮位置（纬度 + 日期 + 时刻，纯 C++）
        │   └── C2UPlayerProxy.h        # 单个玩家：按阵营着色的圆柱 + 第一人称相机
        └── Private/
            ├── C2UMsgPack.h            # 带边界检查的 MessagePack 解码器
            ├── *.cpp
            └── Tests/
                ├── C2URuntimeTests.cpp     # 读取、回放、地图对齐测试
                └── C2URenderTests.cpp      # GPU 截图：无光照贴图检查 + 不同时间的天空/光照（target/ue-snapshots）
tests/
├── scene_reader_test.cpp               # 不需要 UE 的读取/插值测试（含截断/损坏输入测试）
├── expected_summary.py                 # 从 Rust 输出的 JSON 生成对照结果
├── run_tests.ps1                       # Rust 转换 → C++ 读取 → 对照
└── run_ue_tests.ps1                    # 导出测试地图、编译 renderer 工程、运行 UE 自动化测试（-NoRender 跳过截图）
```

数据格式见 `crates/c2u-scene/src/lib.rs`：所有数据已经是 UE5 坐标系
（厘米、X 前 / Y 右 / Z 上），插件不需要再做坐标转换。

## 使用

用 UE 5.8 打开 `renderer/C2URenderer.uproject`，在关卡里放一个 `C2U Replay Actor`：

- `Scene File`：`c2u convert` 生成的 `.c2u` 文件
- `Load Map` / `Map File`：自动加载场景里的地图（默认从 `c2u map` 的缓存位置），或手动指定 glTF
- `View Player Index`：从哪名玩家的第一人称视角看（-1 = 不切换相机）
- `Playback Rate`：播放速度

点 Play 即可回放。玩家使用原创程序化角色和双手瞄准姿态，T 和 CT 用装备颜色区分。脚步跟随录像位移，姿态会按速度、方向输入和视角混合，覆盖横移探身、反向急停、蹲起、起跳和落地。死亡后用 Chaos 关节布娃娃，回放暂停时保存物理动量，跳播时按死亡姿势和地图碰撞近似重建。

开火和换弹随录像事件触发，含枪口闪光、曳光、撞击和受击血效。若录像缺少弹着点，优先用受击位置，其余按地图碰撞估算。重新转换旧 demo 可补充按键、换弹和弹匣状态，旧场景继续由原轨迹和事件驱动。

### 天空与时间（`C2U Sky Actor`）

回放 Actor 开始播放时会自动生成一个（关卡里已有就不再生成）。也可以手动拖进关卡，
在编辑器里直接拖 `Time Of Day` 预览。全部是动态光照，任意时刻都能用：

| 参数 | 说明 |
|------|------|
| `Time Of Day` | 当地太阳时 0～24（12 = 太阳最高）。可在 Sequencer 里打关键帧 |
| `Time Speed` | 每秒流逝的游戏小时数，0 = 时间静止 |
| `Day Of Year` / `Latitude` | 日期和纬度，决定太阳轨迹（默认夏至、马拉喀什，贴合 Mirage） |
| `North Yaw` | 哪个方向算北，整体旋转太阳轨迹 |
| `Sun Illuminance Lux` / `Moon Illuminance Lux` | 太阳 / 月光照度（真实值，大气会自动让日出日落变暗变红） |
| `Cloud Coverage` / `Cloud Bottom Km` / `Cloud Thickness Km` | 体积云云量和云层高度 |
| `Fog Density` / `Volumetric Fog` | 近地薄雾和体积光 |
| `Day/Night Exposure EV100`、`Exposure Compensation` | 自动曝光范围（随太阳高度在白天/夜晚之间过渡）和整体补偿 |

太阳阴影用虚拟阴影贴图，云会投影；环境光来自实时捕获的天空；全局光照用 Lumen 硬件光追（命中点光照）。

### 原版人物和武器外观

查看器从本机 CS2 安装导出录像使用的原版探员、手臂、袖子和枪械。探员定义编号通过本机物品表解析。录像只记录地图默认类别时，从本机地图配置选择可用模型。体验地图默认 SAS 时，防毒面具和镜片来自该探员本身。

可用 `c2u agents <场景>` 与 `c2u weapons <场景>` 预备缓存。不带场景执行 `c2u weapons` 会准备全部本机可识别的武器型号。原版贴图的颜色、法线、粗糙度和金属度用于 UE PBR。支持的枪械涂装使用本机纹理、录像磨损和种子离线烘焙近似，导出会列出未支持的涂装。

检视根据录像按键或可用的武器状态触发，使用本机 CS2 的官方第一人称剪辑。查看器进入玩家第一人称后，按 `I` 可暂停回放并预览当前枪械的检视动作。

### 地图材质视差

用新版 `c2u map` 导出后，地图会为带高度的材质启用 UE 的 Parallax Occlusion Mapping。高度保存在线性 ORM 贴图的 alpha 通道，ORM 的 RGB 仍提供 AO、粗糙度和金属度。旧缓存会随导出设置版本更新；不含高度的 glTF 仍可直接加载。

`C2UMapActor` 的 `Parallax Height Ratio` 默认是 `0.02`，在下次加载地图时生效。POM 会随视角调整表面采样位置，物体轮廓和碰撞保留网格形状。

主材质位于项目内容的 `/Game/C2U/Materials`，包含不透明、镂空和半透明及对应双面实例。[编辑器生成脚本](C2UImporter/Scripts/generate_c2u_materials.py)可重建这些资产，再由打包配置纳入游戏。主材质中的 Dry Base Color、Dry Roughness 和 Dry Normal 节点是后续湿润效果的接入位置。

## 测试

```powershell
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_tests.ps1       # 先跑：生成测试场景
powershell -ExecutionPolicy Bypass -File ue-plugin/tests/run_ue_tests.ps1    # 再跑：UE 自动化测试
```

## 状态

- [x] `.c2u` 读取（已用真实 demo 验证与 Rust 端一致）
- [x] 插值采样（位置/视角/蹲伏；传送、断档、死亡时不插值）
- [x] 运行时回放 Actor + 玩家代理 + 第一人称相机（UE 5.8 编译和自动化测试通过）
- [x] 地图运行时加载（几何 + 材质贴图；与 demo 坐标对齐已验证：玩家 100% 在地图内，98.9% 脚下有地面）
- [x] 地图自带灯具：从实体表读取 72 盏灯（点光源 / 矩形面光，真实流明和色温），发光材质按真实亮度发光；单面屋顶双面投影，室内不漏光
- [x] 自己的天空与昼夜：真实太阳轨迹、大气、体积云、月光、动态阴影、Lumen GI、自适应曝光（截图已验证：早晨/正午/下午/日落/深夜）
- [ ] 地图外的远景地面（现在地平线以下是大气的"星球地面"）
- [ ] 角色模型与动画蓝图
- [ ] 事件特效（开火、投掷物、烟雾）
- [ ] 渲染出片（Movie Render Queue）

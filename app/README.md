# C2U 项目管理器

Windows x64 桌面启动器。新建项目或拖入 CS2 的 .dem 文件，选择项目后打开回放。最近项目保存在 %LOCALAPPDATA%\C2U\Launcher，录像留在原位置。项目目录中有转换结果和启动日志。

在仓库根目录运行 powershell -ExecutionPolicy Bypass -File app/build.ps1，生成 target/launcher/C2U.exe。本机开发可复用已编译的 UE 5.8 查看器。发布目录通过 installer/stage.ps1 生成。

## 地图 BC 包（进入回放前必需）

启动器先从用户本机 CS2 准备地图，再为该地图下载并验证对应 BC 包。以 Mirage 为例，HTTP 200 直接提供以下文件。

- https://c2u.gvqi.top/bccompress/maps/de_mirage/manifest.json
- https://c2u.gvqi.top/bccompress/maps/de_mirage/de_mirage.zip

~~~json
{
  "version": 1,
  "map": "de_mirage",
  "gltfSha256": "<本机导出 de_mirage.gltf 的 64 位十六进制 SHA-256>",
  "file": "de_mirage.zip",
  "sha256": "<ZIP 的 64 位十六进制 SHA-256>",
  "size": 12345678
}
~~~

ZIP 根目录放 UTF-8 的 index.json，以及各纹理相对路径对应的 .c2u.dds 旁车文件。路径相对 glTF 所在目录，使用正斜线。例如 textures/wall.png 对应 textures/wall.png.c2u.dds。

~~~json
{
  "version": 1,
  "textures": [
    {
      "source": "textures/wall.png",
      "sourceSha256": "<原始纹理的 SHA-256>",
      "sha256": "<DDS 的 SHA-256>"
    }
  ]
}
~~~

仅发布有分发权限的 BC 资源。ZIP 无需包含地图 glTF、原始贴图或压缩器 EXE。用户本机的 glTF 和原始贴图必须匹配包版本，更新地图后需要发布与新导出匹配的包。已安装且仍匹配的包可离线复用。缺包或校验失败时，启动器停在地图 BC 阶段。

生成本机下载包时，先用 scripts/prepare-bc-textures.py 准备目标 glTF 的旁车，再运行以下命令。输出的 maps 目录对应站点的 /bccompress/maps。小于 4 像素或边长未对齐 BC 块的贴图保留原图。

~~~powershell
python scripts/package-map-bc.py de_mirage de_dust2 de_nuke de_anubis
~~~

## 独立 BC 纹理压缩工具

「工具与组件」从 https://c2u.gvqi.top/bccompress/manifest.json 检查版本，并从同一目录下载 c2u-bccompress.exe。清单使用 UTF-8 JSON，文件名固定，size 为二进制文件的字节数，sha256 为 64 位十六进制字符串。

~~~json
{
  "version": 1,
  "release": "2026.12.06",
  "windowsX64": {
    "file": "c2u-bccompress.exe",
    "sha256": "<替换为真实 SHA-256>",
    "size": 12345678
  }
}
~~~

请在服务器直接返回 HTTP 200。先上传 Windows x64 EXE，再发布清单。启动器校验文件大小与 SHA-256 后安装到 %LOCALAPPDATA%\C2U\Launcher\tools\bccompress。此入口用于手动安装和更新。正常打开项目时，地图 BC 包验证通过、探员和武器从本机 CS2 导出后，启动器也会自动下载安装压缩器，并处理本机 agents、weapons 缓存。压缩器接收一个或多个 glTF 文件或目录作为位置参数，复用有效的 DDS 旁车，成功退出码为 0。压缩明细保存到项目目录的 model-bc.log。

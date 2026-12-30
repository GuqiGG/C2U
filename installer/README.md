# Windows 发布

运行 powershell -ExecutionPolicy Bypass -File installer/stage.ps1，生成 target/launcher-release/C2U。可用 -StagedRenderer 指向一个已完成 Cook 和 Stage 的 Windows 渲染器目录，跳过 UE 打包。发布目录含 C2U.exe、Rust CLI、回放启动脚本和独立 UE 渲染器。

使用 Inno Setup 编译 installer/C2U.iss 生成 C2U-Setup.exe。默认路径对应上述发布目录，可用 /DPayload=绝对路径 指定另一份。

BC 压缩工具通过启动器按需下载。录像与由本机 CS2 导出的缓存均保存在用户目录。

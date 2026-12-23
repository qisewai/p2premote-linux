# 构建 P2P Remote 的 MiniRTC

此目录包含可独立构建的 MiniRTC 源码，基于 [上游 MiniRTC](https://github.com/kunkundi/minirtc/tree/f5b53e920db0713b456e23af6a0fe9907d94a612)。测试分支保留 P2P Remote 的信令、统计和原生编解码接入。视频帧准入、码率、发包和弱网恢复沿用上游实现。

`src/media/video/windows/` 下包含 D3D11、NVENC、Quick Sync 和 AMF 接入。`src/media/video/linux/` 下包含 FFmpeg 的 VA-API、NVENC 和 H.264 解码接入。应用使用 `src/api/minirtc.h` 和 `include/managed_api.h` 提供的接口。

`P2PRemoteMiniRtcApi` 提供基础表 v5。

## Tailscale 局域网连接

修改 `thirdparty/libnice/` 后，需要用下方脚本重新构建 MiniRTC，再构建客户端和被控服务。仅重新编译主项目会继续使用已有的媒体库。

未配置 STUN 或 TURN 的局域网会话会补充默认 Tailscale 网卡的 IPv4 候选（Windows 为 `Tailscale`，Linux 为 `tailscale0`）。无需打开全部虚拟网卡的候选收集。验证时，让两台无法通过物理局域网互访的设备通过 Tailscale 连接，检查浏览器 WebRTC 统计里选中的远端地址是否为被控端的 Tailscale IP，并确认视频解码帧数持续增加。

## Windows x64

使用 VS 2022 x64 Developer PowerShell、Windows SDK、CMake 和 Xmake 3.1.1。在此目录运行下列命令，默认把 DLL、头文件和许可文件写入 `out/minirtc/`。

```powershell
./Build-Windows.ps1
```

`-OutputDirectory` 可指定输出目录。`-DependenciesDirectory` 可复用已下载的 SDK。`-Xmake` 和 `-Perl` 可指定工具路径。构建会准备带校验的 NVENC、AMF 和 oneVPL 依赖。Windows 的 oneVPL 适配将驱动运行时搜索限定在系统目录和驱动存储。

## Linux

使用 Xmake 3.1.1、C++ 编译器和 FFmpeg 的 `libavcodec`、`libavutil` 开发包。在此目录运行下列命令，默认把共享库、头文件和许可文件安装到 `~/.local/share/p2premote/minirtc/`。

```bash
bash Build-Linux.sh
```

`P2PREMOTE_LINUX_MINIRTC_DIR` 可指定安装路径。`XMAKE_BIN` 可指定 Xmake 路径。`P2PREMOTE_BUILD_JOBS` 可指定并发数。

## P2P Remote 探针

主仓库的 `tools/minirtc_probe/` 提供诊断程序和测试。Windows 探针的构建入口为主仓库中的 `tools/minirtc_probe/Build.ps1`。Linux 构建可以设置 `P2PREMOTE_MINIRTC_PROBE_DIR` 以加载探针测试目标。

许可证和第三方声明见 [LICENSE](LICENSE) 和 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。

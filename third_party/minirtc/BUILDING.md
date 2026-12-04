# 构建 P2P Remote 的 MiniRTC

此目录包含可独立构建的 MiniRTC 源码，基于 [上游 MiniRTC](https://github.com/kunkundi/minirtc/tree/f5b53e920db0713b456e23af6a0fe9907d94a612)。与 P2P Remote 集成的信令、统计、弱网传输和画质恢复已经合入源码。Windows 和 Linux 都使用正式构建的恢复包排序行为。

`src/media/video/windows/` 下包含 D3D11、NVENC、Quick Sync 和 AMF 接入。`src/media/video/linux/` 下包含 FFmpeg 的 VA-API、NVENC 和 H.264 解码接入。应用使用 `src/api/minirtc.h` 和 `include/managed_api.h` 提供的接口。

`P2PRemoteMiniRtcApi` 提供基础表 v5 和普通画面补帧表 v9。版本查询对旧的画质实验表 v6 至 v8 返回空指针。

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

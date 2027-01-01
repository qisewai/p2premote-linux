# P2P Remote

P2P Remote 通过局域网或 Tailscale 访问被控设备，无需 P2P Remote 账号。设备发现、连接码验证和远程控制均由两端直接完成。跨网络使用时，请先将两端加入可互访的 Tailscale 网络。

| 入口 | 地址 |
| --- | --- |
| Windows / Linux 客户端 | 被控端局域网或 Tailscale IPv4，默认端口 27887 |
| 网页主控 | 被控端 HTTPS 地址，默认端口 27890 |

客户端安装包从 [GitHub Releases](https://github.com/qisewai/p2premote-linux/releases/latest) 下载。旧版公网机器号、账号通讯录和公网网页入口已停用。已有直连收藏和本机连接码继续使用。

### 直连设备

在被控端的「本机」页开启远程控制。在 Windows 或 Linux 主控端，单击左侧设备查看详情，双击设备或按 Enter 发起连接。首次连接输入被控端显示的连接码，勾选「连接成功后收藏并记住连接码」即可在下次双击时直接连接。连接码保存在本机系统凭据库，可在「直连收藏」中编辑备注、更新连接码或删除收藏。

- **直连收藏** 优先显示已保存的设备。同一设备在局域网和 Tailscale 都回复发现请求时，按 P2P Remote 设备 ID 合并，优先使用局域网地址。
- **Tailscale 设备** 显示本机 Tailscale 可见的其他节点。客户端通过本机的 `tailscale status --json` 每 15 秒刷新一次，也可点击左侧刷新按钮。「节点在线」表示 Tailscale 在线但未收到远控服务回复，可以点击「尝试直连」。离线节点及没有 Tailscale IPv4 的节点无法从此入口连接。
- **局域网设备** 自动显示同网段内开启远控的其他电脑。点击「＋」可按九位局域网号搜索，或手动输入局域网或 Tailscale 地址，例如 `100.64.0.1:27887`。

Tailscale 不转发局域网广播，客户端只向可见的在线节点发送定向发现请求（UDP 27888）。被控端回复后会显示「可连接」或「控制中」。若网络只允许直连端口而未开放发现端口，仍可尝试直接连接。两种方式均使用原有的被控端身份和连接码验证。没有安装或未登录 Tailscale 时仍可使用局域网。

手动发起连接时，通过验码的主控可以接管当前会话，原主控会收到断开提示。自动重连只可恢复空闲会话。

### 局域网网页主控

Windows 被控端支持两种 HTTPS 入口。

- **Tailscale 域名**。在被控机安装并登录 Tailscale，启用 tailnet 的 HTTPS 证书后，Windows 客户端在开启被控时自动启动 Tailscale Serve。在「本机」点击「复制 Tailscale 链接」，用同一 tailnet 中有访问权限的浏览器打开 `https://设备名.网络名.ts.net:27890/`。浏览器使用 Tailscale 管理的证书，无需导入本机 CA。请使用域名，直接输入 Tailscale IP 无法匹配该证书。
- **普通局域网 IP**。通过 `https://192.168.0.43:27890/` 这样的地址访问时，替换为被控机的实际局域网 IP，并在主控浏览器信任被控端的 CA 证书。

Serve 只向 tailnet 提供服务，转发到本机回环地址上的 HTTPS 监听端口。退出 Windows 客户端或关闭被控后自动撤销本应用的入口。若 Tailscale Serve 的 27890 端口已由其他程序使用，客户端保留已有配置并定期重试。原生客户端仍使用 Tailscale IP 和 27887 端口。

在网页输入同一个本机连接码即可连接或接管。网页和原生主控共用一个入站会话名额，画面和键鼠通过加密的 WebRTC 传输。

网页远控连接成功后会尝试播放被控端的系统声音。浏览器要求手动播放时，打开「控制中心 → 被控端声音」即可收听，也可用同一开关静音。

### 局域网网页文件传输（Windows）

此功能只在安装了被控服务、当前 Windows 用户已解锁、浏览器通过 HTTPS 获得远控授权后可用。先在被控端用当前 Windows 用户手动创建 `%LOCALAPPDATA%\P2P Remote\LAN Share`，再从网页「控制中心 → 局域网文件」选择要上传的文件，或输入共享目录里要下载的完整文件名（含扩展名）。下载完成后点「保存到本机」。不要把不打算共享的文件放在这个目录里。服务不会自动创建或公开列出目录，也不会访问其子目录。

文件通过同一局域网 HTTPS 地址直传，不经过信令服务器或 TURN；远控画面与键鼠仍使用 WebRTC。每次只传一个文件，单文件最多 32 MiB，每个连接最多上传 256 MiB，传输速度上限约 4 MiB/s。上传写入临时文件，完整保存后才确认，不覆盖同名文件。断开、接管或锁屏会撤销当前会话的文件权限；被控端解锁后如需继续传输，请重新连接。取消不撤销已经完成的保存。

### 网页键盘与剪贴板

点击远控画面后，网页按物理键位转发按键，输入法由被控端处理。即使主控端输入法正在组词，只要浏览器仍提供物理键位，网页也会继续转发。网页不会切换主控电脑的系统输入法。切到工具栏、左侧剪贴板或其他窗口时，网页会通知被控端释放按键。回到画面后，重新按下需要的组合键。

在被控端应用里用鼠标点击「复制」和「粘贴」，会直接使用被控端的系统剪贴板。连接、点击远控画面或切回网页都不会自动把主控端文字写到被控端。

要跨机粘贴纯文本，在主控端复制文字，再在远控画面的输入框按 `Ctrl+V`。浏览器会在被控端确认写入后触发粘贴。只用鼠标时，可在左侧「剪贴板 → 文本」中粘贴文字，点「发送到被控端」，再用被控端应用的「粘贴」菜单。

在远控画面按 `Ctrl+C` 或 `Ctrl+X`，或使用被控端应用的复制菜单后，只要焦点还在远控画面，按 `Ctrl+V` 就会直接粘贴被控端剪贴板里的内容。切回主控端复制新文字，再回到远控画面即可跨机粘贴。

远控画面保持焦点时，按 `Ctrl+C`、`Ctrl+X` 或点击被控端应用的复制菜单，纯文本会自动同步到主控端。网页仅在点击或剪切后的 1.5 秒内响应一次被控端剪贴板变化。浏览器拒绝写入时，可在左侧「剪贴板 → 文本」点「复制到本机」。面板也支持手动读取和发送。每条同步的文本限 60 KiB，锁屏时暂停共享。

设备详情提供「文件传输」和「端口转发」快捷入口。文件传输在打开时连接设备。端口转发可以先配置监听地址和目标地址，点击「启动转发」后才连接。两种工具等待连接时都会显示动画和当前阶段。工具窗口和远控标签页共用设备连接，可以按任意顺序打开。关闭远控标签页后，已打开的工具和正在监听的端口转发规则可以继续使用；最后一个窗口关闭且转发规则清空后，客户端释放连接。当前独立打开工具仍使用现有远控协议，可能产生音视频流量。

两端支持时，原生客户端的「文件传输」在局域网直连中通过加密 TCP 收发文件。未协商到此功能的对端沿用 MiniRTC 数据通道。文件传输仍可在窗口中浏览原有目录，传输协议由会话自动选择。

文本剪贴板、文件剪贴板、文件传输、端口转发、快捷输入、键盘状态同步和画面浮层均由 C++ 实现。程序不加载外部脚本。已授权的远控会话支持双向复制粘贴文本，每条最多 60 KiB。

文件剪贴板使用 v2 握手。可用 `Ctrl+C` 复制文件或文件夹，在另一端的文件管理器中按 `Ctrl+V` 粘贴。两端均采用虚拟文件按需传输，仅在粘贴时读取文件内容。一次复制最多 512 项，含子文件和子目录，清单上限为 60 KiB。请保持会话连接和源文件可读。可在「设置 → 功能开关」停用并重新连接。

Qt 主控的「输入」菜单提供快捷键、文本模板和键盘状态同步，「远程工具」菜单提供文件传输和原生 TCP 端口转发，「画面」菜单提供手动码率和浮层开关。设置中的「输入与控制」「画面与音频」「画面浮层」提供对应配置。键盘同步首次使用默认关闭。快捷输入和键盘同步需两端更新客户端。

「端口转发」默认启用，可在「设置 → 功能开关」停用。主控端停用后会释放监听端口，被控端停用后会关闭已有转发连接并拒绝新连接。已安装系统被控服务的电脑会请求系统授权，以便同步服务的开关。重新启用后，再次展开当前控制会话的「远程工具」即可打开「端口转发」。在「新增转发」中配置规则后，点击「启动转发」，通道就绪后开始监听。


远控窗口顶部可分别选择 720p、1080p 或 1440p 的传输分辨率，以及视频码率上限。默认使用 1080p、14 Mbps，画面菜单显示被控端确认的配置。实际视频码率由 MiniRTC 按网络反馈分配。浮层显示解码分辨率和 RTP 收发带宽，包含音频、数据、重传、填充和 SRTP 开销。会话两端都需要支持当前控制协议。

本测试分支使用上游 MiniRTC 的视频帧准入、码率分配、RTP 发包节奏及弱网恢复。视频接收仍使用上游的重传、前向纠错和关键帧请求。

选择 720p 时，MiniRTC 主控端对收到的画面做轻量亮度边缘增强，让放大的文字更易辨认。源桌面缩小时损失的细节取决于原始字号和画面尺寸。


Viewer 的「连接状态」浮层默认位于画面右下角，显示会话时长、连接类型、呈现帧率、分辨率、上下行带宽、RTT、视频丢包率和帧等待。MiniRTC 的「原包丢包」约每秒结算一次，给序号缺口至少 100 ms 等待乱序原包。重传和纠错另有恢复统计。没有可结算的原包时显示「—」。Win32 工具栏的「浮层」复选框可切换显示。

## 构建与运行

目标运行环境为 Windows 11 x64 的 SDR 桌面，显卡需支持 D3D11。构建需要 Visual Studio 2022 的「使用 C++ 的桌面开发」工作负载、Windows SDK 10.0.22621.0 或更新版本、CMake 3.23 或更新版本，以及 OpenSSL 3 的 x64 静态库。Windows 采集实验使用 `windows-x64` 预设，Qt 6 客户端使用 `windows-x64-qt` 预设。

在 Visual Studio Developer PowerShell 中构建并启动预览。

```powershell
cmake --preset windows-x64
cmake --build --preset windows-x64-release
& .\out\build\windows-x64\Release\p2premote_host.exe
```

在下拉框中选择一个显示器并点「开始预览」。点「停止」结束采集，随后可导出本次预览的逐帧 CSV。预览窗口和采集源位于同一显示器时，画面会显示预览窗口自身。有第二台显示器时，可把窗口放到另一屏观察。

## 实验 A 验证

在被采集的显示器上运行 `p2premote_test_pattern.exe`。测试图包含 RGB 色块、递增帧号、明暗交替带和移动方块。

1. 让 1920 × 1080 的 SDR 显示器播放测试图，开启预览并持续运行 10 分钟。观察状态栏中的采集和呈现帧率，以及丢帧和队列峰值。
2. 检查 RGB 色块顺序、文字方向和画面比例。改变预览窗口宽高比，确认黑边与内容按比例调整。尝试最小化后恢复。
3. 预览期间在系统设置中更改被采集显示器的分辨率，确认预览恢复且状态栏更新到新尺寸。随后恢复原分辨率。
4. 停止并导出 CSV。确认包含各分辨率的帧元数据和连续的 QPC 时间戳。重新启动预览，确认新的会话从头统计。

## 实验 B 依赖验证

验证预设固定使用 Windows x64 的 Shiguredo `m156.8078.3.4`，该发行包使用 MSVC STL 和静态 CRT。版本、WebRTC 源提交、下载地址和 SHA-256 记录在 [`cmake/webrtc-release.cmake`](cmake/webrtc-release.cmake)。下载约 782 MB，校验通过后解压到 `out/deps`。[发行记录](https://github.com/shiguredo-webrtc-build/webrtc-build/releases/tag/m156.8078.3.4)

此预设使用 Ninja 和 MSVC，以 x64 Release 和 `/MT` 构建客户端与验证程序。已验证的工具链为 MSVC 14.44（Visual Studio 2022 17.14）和 Windows SDK 10.0.22621.0。本机原有的 MSVC 14.39 缺少该发行包链接所需的 STL 符号。

在配置好 x64 工具链、CMake 和 Ninja 的 Developer PowerShell 中，从仓库根目录运行以下命令。下载使用 Windows 的 `curl.exe`。

```powershell
cmake -P tools/fetch_webrtc.cmake
cmake --preset windows-x64-webrtc
cmake --build --preset windows-x64-webrtc-release --parallel
ctest --preset windows-x64-webrtc-release -V
```

验证程序用自定义工厂调用内置 VP8，对 1280 × 720 合成帧做一次编码和解码，检查 `kNative` 的 `ToI420()` 回退以及解码像素。随后创建 `PeerConnection`，配置接收端最小抖动缓冲延迟为 0，生成只接收 VP8 视频的 SDP 并关闭连接。两机 LAN 传输和延迟有独立的实验 B 验收项。

## 实验 B 单机双进程串流

先用 `windows-x64-webrtc-release` 预设构建客户端。在仓库根目录使用 Go 1.23 或更新版本构建并启动信令服务。

```powershell
go -C signaling test ./...
go -C signaling build -o ../out/p2premote_signaling.exe .
& .\out\p2premote_signaling.exe
```

信令服务监听 `127.0.0.1:8787`，用 WebSocket 转发会话请求和 SDP。另开终端启动 Host 和 Viewer。

```powershell
& .\out\build\windows-x64-webrtc\p2premote_host.exe --share
& .\out\build\windows-x64-webrtc\p2premote_viewer.exe
```

1. 在 Host 选择显示器并点击「创建会话」。在 Viewer 输入 Host 显示的 12 位十六进制会话代码，再点击「连接」。代码有效期为 2 分钟。
2. 在 Host 点击「允许共享」。WebRTC 连接建立后，Host 开始采集并按采集时间戳节流，按源画面比例缩放到最高 1280 × 720、30 fps。Viewer 开始呈现 VP8 画面。
3. 任一端点击「断开」都会结束会话。可在两端分别导出每秒统计 CSV，然后在 Host 创建新会话重连。

状态栏显示提交、编码、接收、解码和呈现速率。CSV 的帧数是各进程各自从连通开始的累计值，计时项是本机均值。Host 的采集至提交和 Viewer 的绘制至 Present 返回都包含各自的画面转换开销。软件路径还包括 Host 的 GPU 回读和 Viewer 的 D3D11 上传。

### 同机键鼠体验

1. 将 Host 和 Viewer 并排放在同一屏幕上，确保 Host 的测试区可见。按上面的流程连接，在 Host 点击「共享并允许键鼠测试」。
2. 在 **Viewer 回传画面**里点击 Host 的蓝色测试区，观察颜色翻转。按住左键拖动方块，或滚动鼠标、输入文字，观察回显。
3. 按 `Esc` 或切换窗口退出键鼠输入，再次点击画面即可恢复。任一端点击「断开」可以结束会话。

键鼠测试模式将输入送入 Host 测试区，测试区的变化经屏幕采集和串流回到 Viewer。双机整桌面控制在局域网直连模式中启用。

### 720p60 低延迟模式

在 Host 创建会话前勾选「低延迟 60 fps」，可将采集提交与 WebRTC 发送的帧率上限从 30 提高到 60。分辨率上限是 1280 × 720。断开后可切回 30 fps。

两端可在断开后导出 CSV。发送排队是 RTP 视频包从打包到交给网络套接字的平均等待，接收缓冲是视频帧在 WebRTC 抖动缓冲中的平均等待，解码后等待是最终呈现的帧从交给 Viewer 到被取出绘制的平均等待。三项均为本次会话的累计平均值，缺少样本时列为空。Viewer 还记录 WebRTC 丢弃帧数和被更新的解码帧覆盖的帧数。

## 双机局域网测试

把 `p2premote_signaling.exe` 和 `p2premote_host.exe` 放在被控机，将 `p2premote_viewer.exe` 放在操控机。下例用 `192.168.0.43` 代表被控机的局域网 IPv4 地址，请按被控机的 `ipconfig` 输出替换。两台机器都使用被控机的同一个信令地址。

在被控机的程序目录运行：

```powershell
Start-Process .\p2premote_signaling.exe -ArgumentList '-bind 192.168.0.43'
Start-Process .\p2premote_host.exe -ArgumentList '--share --signal ws://192.168.0.43:8787/signal'
```

在操控机的程序目录运行：

```powershell
Start-Process .\p2premote_viewer.exe -ArgumentList '--signal ws://192.168.0.43:8787/signal'
```

在 Host 选择要共享的显示器，可勾选「低延迟 60 fps」，然后创建会话。把 Host 的 12 位代码输入 Viewer 并连接，再回到 Host 点击「允许共享」或「共享并允许键鼠测试」。后者允许 Viewer 在回传画面里点击、拖动和向 Host 测试区输入文字。

这组命令使用明文 WebSocket 信令，适用于可信局域网。视频和键鼠由 WebRTC 直接在两台机器间传输。

- 如果 Viewer 无法连接信令，从操控机运行 `Test-NetConnection 192.168.0.43 -Port 8787`。检查被控机上的信令服务是否在运行，以及防火墙是否允许专用网络访问该程序的 TCP 8787 端口。
- 如果能看到 Host 的授权请求，但授权后视频建连超时，检查两台机器之间的 UDP 连通性，以及 Windows 防火墙是否允许 Host 和 Viewer 使用专用网络。[Windows 防火墙规则说明](https://learn.microsoft.com/en-us/windows/security/operating-system-security/network-security/windows-firewall/configure)

### 一键直连与整桌面控制

信令在被控机用 `-direct-peer` 指定主控机的 IPv4 地址。两端传入 `--direct` 后，Host 启动即等待，Viewer 点击「一键直连」直接发出请求。以下用 `192.168.0.43` 作为 Host、`192.168.0.32` 作为 Viewer 示例。

被控机：

```powershell
Start-Process .\p2premote_signaling.exe -ArgumentList '-bind 192.168.0.43 -direct-peer 192.168.0.32'
Start-Process .\p2premote_host.exe -ArgumentList '--share --direct --signal ws://192.168.0.43:8787/signal'
```

主控机：

```powershell
Start-Process .\p2premote_viewer.exe -ArgumentList '--direct --signal ws://192.168.0.43:8787/signal'
```

在 Host 点击「允许整桌面控制」后，点击 Viewer 画面即可操作共享显示器上的普通 Windows 应用。Host 的启动参数加上 `--auto-control` 后，信令放行的局域网主控机可直接连接并控制桌面。Viewer 正常断开后，自动授权的 Host 会恢复等待。Host 可点击「断开」或按 `Ctrl+Alt+F11` 停止接收连接，再点「等待直连」即可恢复。按 Viewer 的 `F12` 可释放本地键鼠。

测试时可以用 `-direct-lan` 替换 `-direct-peer 192.168.0.32`。信令根据 `-bind` 所在网卡的 IPv4 子网放行 Viewer。与 Host 的 `--auto-control` 同时启用时，同网段内的主控机可以直接接管共享桌面。

Viewer 可在连接中分别调整传输分辨率和视频码率上限，默认使用 1080p 和 14 Mbps。状态栏按秒显示 WebRTC 会话上下行带宽。

Viewer 的连接状态面板显示实际选中的 ICE 路径和 UDP/TCP 协议、RTT、近期视频丢包率、编解码方式和收流、解码、呈现帧率。没有有效分母的视频丢包样本显示为「—」。导出的统计 CSV 同时包含协议和累计视频包计数。

已建立的局域网直连遇到信令或视频中断时，Viewer 会在约 30 秒内自动重试，Host 也会恢复监听。在 Host 使用确认模式时，重连仍需要确认。任一端主动结束会话、明确拒绝请求，或 Viewer 在重连期间点击「断开」，都会结束本轮重连。恢复后重新点击画面接管键鼠。测试自动重连时使用同一版本的 Host、Viewer 和信令程序。

Host 和 Viewer 在局域网整桌面控制中会协商本地光标。Host 单独传输指针形状和热点，Viewer 接管后在鼠标当前位置显示。Windows 采集源无法分离指针时，指针随视频显示。

用 `Start-Viewer-SyncedCursor.cmd` 或给局域网 Viewer 加 `--video-cursor`，可以对照画面同步光标。Windows 将 Host 光标与桌面合到同一条视频流里，拖拽时 Viewer 看到两者一起更新。这个模式下光标响应也受视频回显延迟影响。

局域网直连和选中 UDP 直连的 MiniRTC 会话使用 DXGI 同步间隔 0。

局域网 Host 的 WebRTC 屏幕共享使用 6 Mbps 的初始带宽估计、更高的短时发包速率和约 30 ms 的发送队列排空目标。编码码率上限由画质档位决定，拥塞控制仍根据网络反馈调整发送预算。

直连默认使用 60 fps。若要换显示器或切回 30 fps，在 Host 先点「断开」，调整选项后点击「等待直连」。键盘布局和输入法由被控机处理。Windows 的权限隔离限制向更高权限的应用或 UAC 安全桌面发送键鼠输入。[Windows SendInput](https://learn.microsoft.com/windows/win32/api/winuser/nf-winuser-sendinput)

### H.264 硬件模式

在两端的启动参数中添加 `--hardware-video`。Host 按显卡和驱动选择 H.264 编码器，使用 D3D11 缩放和色彩转换。Viewer 使用 DXVA 解码，并在 GPU 上把解码纹理转换为显示格式。状态栏显示实际协商的编解码器，并标记硬件和 GPU 转换是否启用。双方未共同提供 H.264 硬件模式时协商 VP8。局域网测试包提供 `Start-Viewer-Hardware.cmd` 以及用于对照的 `Start-Viewer.cmd`。

Viewer 状态栏显示「直写上屏」时，GPU 在一次视频处理操作里完成色彩转换和缩放，直接写入交换链。驱动不支持时使用原有的 GPU 转换和绘制路径。

Windows Host 使用 DXGI Desktop Duplication 采集桌面。视频会话启动时会请求唤醒显示器，并在共享期间保持亮屏。会话关闭后，显示器恢复按系统电源计划运行。若 Windows 被控服务等待 DXGI 首帧超过一秒，会在普通桌面上用 GDI 以最高 60 fps 采样，静止时复用已转换的画面，DXGI 恢复出帧后自动切回。若主控端仍未收到首帧，会显示提示并继续等待画面。

Windows 和 Linux 被控端通过普通视频接口提交采集帧，由上游 MiniRTC 决定是否准入编码。

Windows 被控端优先用 NVIDIA NVENC、Intel Quick Sync（oneVPL）或 AMD AMF 编码 H.264，运动时按链路预算使用可变码率。优先使用采集设备对应的显卡。该显卡无法初始化编码器时，尝试其他受支持的硬件适配器。所有原生硬件编码器都无法初始化时，回退到 OpenH264 软件编码。需要跨显卡或软件编码时，按需回读 NV12 画面。

NVENC 使用 H.264 High。主控请求完整帧（FIR）时，被控端按上游恢复流程编码关键帧。

使用 `--latency-trace` 时，`h264_gop` 记录驱动接受的 GOP 帧数，`h264_encoded` 的位 0 表示实际 IDR、位 1 表示 WebRTC 请求了关键帧。Viewer 的 `h264_decode_input` 与 `frame_present_submitted` 使用同一个 RTP 时间戳，可对齐关键帧和呈现时间。进行静止画质对照时，让全屏静态图覆盖被控端的状态栏、系统时钟和其他会更新的界面。

排查实时性时，给两端加 `--latency-trace <目录>`，或使用测试包的 Diagnostics 启动脚本。正常断开后，CSV 记录本机单调时钟上的输入序号、视频 RTP 序号及大小、带宽估计、编码目标码率、解码和提交呈现事件。两端的输入序号和 RTP 标识可用于匹配，跨机时间仍需先对齐。日志到达容量上限后会统计省略事件数。

### 自动验证静止后滚动首帧

在带 D3D11 GPU 的 Windows 机器上，从仓库根目录运行以下命令。探针加载可执行文件同目录的 MiniRTC DLL，在本机建立 Host 和 Viewer，无需登录或操作桌面。

```powershell
cmake --build --preset windows-x64-qt-release --target idle_scroll_test
ctest --test-dir out/build/windows-x64-qt -R '^idle_scroll_test$' -V
```

测试在 1080p、60 fps 下先确认接收端看到静止图，等待一秒后只提交一次带新标记的画面。共运行 10 次，输出从提交到首次解码出新标记的毫秒数。500 ms 内未解码出新标记会输出 `MISS` 并返回非零退出码。把 `idle_scroll_test.exe` 复制到另一份解压的 Windows 发布包中运行，即可检验那一份 DLL。

桌面没有新画面时，MiniRTC 在编码队列空闲且发包队列有余量的情况下，按目标帧率的一半重新编码最近一张画面。可用 `ctest --preset windows-x64-qt-release -R '^static_repeat_video_test$'` 验证静止补帧，以及暂停和恢复时的行为。

持续滚动的回归测试可运行 `out\build\windows-x64-qt\idle_scroll_test.exe --continuous`。它以 1080p、60 fps 和 8 Mbps 视频预算在本机传输滚动的文字与图像，预热后记录 8 秒。输出中的 `max_submit_gap_ms` 是发送端最长提交间隔，`max_update_gap_ms` 是主控端取得的相邻解码画面之间的最长间隔。该测试要求至少取得 440 帧且最长更新间隔小于 100 ms，同时比对两端的 RTP 码率统计。若发送机自身未能按时提交，会单独报告计时无效。

### 独立 UDP 打洞测试

`p2premote_nat_probe.exe` 可以在两台 Windows 电脑上单独运行。它默认用同一个 IPv4 UDP 套接字访问西安 STUN `103.236.93.69:23969` 和原节点 `179.253.242.112:3478`，列出各节点看到的公网映射，再用同一个套接字进行双向直连探测。测试只依赖 STUN 和两台电脑之间的 UDP。

1. 两端各打开同一新版程序，等待它显示 `udp1.` 开头的连接码。
2. 交换连接码，在两端分别粘贴对方的码并按 Enter，尽量同时开始。默认探测 30 秒。
3. 把两端的 `nat-probe-*.txt` 报告放在一起查看。程序会打印保存路径，Windows 下存放在 `%LOCALAPPDATA%\P2PRemote\NATProbe`。报告含网络地址和端口。

探测先发送独立工具生成的 ICE 格式 STUN 探测，再在同一套接字上加入普通 UDP 对照。报告按格式分别统计发出的探测、收到的请求和匹配的回复。STUN 回复还带回对端看到的本机地址和端口，可以和通告值比较。两端均零接收时，报告仍无法区分 NAT 映射变化、入站过滤等原因。

仅测 STUN 可运行 `p2premote_nat_probe.exe -discover-only`。用 `-stun 103.236.93.69:23969` 只测西安节点，用 `-bind 192.168.0.43:0` 绑定本机指定 IPv4 地址，用 `-duration 60s` 延长探测。使用 Go 1.23 或更新版本，在 `signaling` 目录运行 `go build -o ../out/p2premote_nat_probe.exe ./cmd/natprobe` 即可构建。

### MiniRTC 双端数据回环

实验分支使用 CrossDesk v1.7.0 固定的 MiniRTC `f5b53e920db0713b456e23af6a0fe9907d94a612`。回环程序使用该版本的原生 ICE、DTLS-SRTP 和数据流 API，记录实际直连／中继路径、路径变化、匹配回复数和最低应用往返时间。

从仓库根目录使用 MSVC x64 和 Xmake 3.1.1 构建。`Build.ps1` 会把源码和构建产物放在 `out`。如遇 Xmake 的 Strawberry Perl 安装问题，可以用 `-Perl` 指定便携版 Strawberry Perl 的 `perl.exe`。

```powershell
powershell -ExecutionPolicy Bypass -File tools/minirtc_probe/Build.ps1
Push-Location signaling
go build -o ../out/minirtc-probe/minirtcsignal.exe ./cmd/minirtcsignal
Pop-Location
```

运行 `out\minirtc-probe\minirtcsignal.exe -out out\minirtc-probe`，记录输出中的 `SIGNAL` 和 `STATE_DIR`。信令只监听 `127.0.0.1`，默认向客户端下发西安 STUN。它会生成本次测试的 `host.txt`、`viewer.txt` 和 `ca.pem`。下面用 `47000` 代指 `SIGNAL` 中的端口，用 `SESSION` 代指 `STATE_DIR`。

```powershell
out\minirtc-probe\p2premote_minirtc_probe.exe host wss://127.0.0.1:47000/signal SESSION\host.txt SESSION\ca.pem direct 20
out\minirtc-probe\p2premote_minirtc_probe.exe viewer wss://127.0.0.1:47000/signal SESSION\viewer.txt SESSION\ca.pem direct 20
```

双机时用 SSH 反向端口转发把主控端的本地 WSS 端口接到信令服务。把探测程序、同目录的 `p2premote_minirtc.dll`、`viewer.txt` 和 `ca.pem` 放到主控机，主控端使用它本机的转发端口。转发承载信令，MiniRTC 在两台电脑间自行建立数据流。程序只在自身进程中加载实验 CA 并校验信令主机名或 IP。

测试自动中继时，给信令增加 `-turn-file <JSON>`，字段为 `urls`、`username`、`credential` 和 Unix 秒 `expires_at`，并把两端的 `direct` 改为 `auto`。可以用 `-stun 103.236.93.69:23969,179.253.242.112:3478` 比较两个 STUN 节点看到的映射。对照 `ROUTE`、`RESULT` 行和 `logs-host`、`logs-viewer` 下的候选对日志。结束后关闭信令并删除两份测试身份文件。分发链接 MiniRTC 的二进制时参照其 [许可和第三方声明](https://github.com/kunkundi/minirtc/blob/f5b53e920db0713b456e23af6a0fe9907d94a612/THIRD_PARTY_NOTICES.md)。

排查公网直连时可以在启动探测程序的 PowerShell 中设置 `$env:P2PREMOTE_MINIRTC_PROBE_ICE_PACING_MS = '60'`，独立调节 libnice 收集候选地址和发送连通性检查的间隔。取值为 20–200 毫秒，默认 20 毫秒。日志中的 `Probe STUN pacing interval` 会确认探测程序采用的值。对照测试时可为每端单独设置，测试完执行 `Remove-Item Env:P2PREMOTE_MINIRTC_PROBE_ICE_PACING_MS` 恢复默认值。

### MiniRTC 桌面和键鼠验证

在两台机器已登录且解锁的 Windows 桌面上运行探测器，并在两端命令末尾追加 `desktop`。被控端启动后共享主显示器，通过 MiniRTC 发送 H.264。主控端窗口收到画面后可操作远端鼠标和键盘。被控端关闭共享提示窗口即可结束会话，主控端可按 F12 或关闭窗口。自动测试可以在两端统一使用 `desktop-check`。它在被控桌面显示专用色块，主控端在看到初始色块后发送鼠标移动、点击和 F8，读取实际显示的画面，确认点击和按键引起的两次颜色变化。

验收看两端的 `DESKTOP=pass` 和 `RESULT=pass`。自动测试要求 `mouse_verified=1` 和 `keyboard_verified=1`。公网直连还要求 `path=direct`，加密要求 `srtp=1`。桌面模式使用实验信令和被控端的主显示器，适用于明确授权的测试会话。

画质回归时，两端把末尾参数改为 `quality-check`，时长建议至少 90 秒。探测器按 60 帧目标配置发送端，以约 50 帧每秒提交 1080p 动态测试图，主控端检查预热后的实际分辨率和解码后的细线对比度。通过时输出 `QUALITY=pass`。

### 局域网浏览器主控原型

沿用上面的 MiniRTC 探测器和信令构建方式。将探测器与其同目录的 `p2premote_minirtc.dll` 一起复制到已登录且解锁的 Windows 被控机，运行以下命令并将 `192.168.0.18` 替换为该机的局域网 IPv4 地址。信令启动后，另开一个终端启动探测器，将 `SESSION` 替换为输出的 `STATE_DIR`。

```powershell
out\minirtc-probe\minirtcsignal.exe -out out\minirtc-probe -web-lan 192.168.0.18 -port 47000
out\minirtc-probe\p2premote_minirtc_probe.exe host wss://127.0.0.1:47000/signal SESSION\host.txt SESSION\ca.pem direct 120 browser
```

在同一局域网的主控机上直接打开信令输出的 `WEB` HTTP 地址，并输入 `viewer-web.txt` 中 `@` 后面的连接码。连接后点击画面操作键鼠，在顶部浮动工具栏切换全屏或断开，点击箭头收起或展开工具栏。浏览器页面和信令使用 HTTP 和 WebSocket，视频和输入走 WebRTC 加密直连。探测器继续通过回环 WSS 使用 `ca.pem`。将末尾的 `browser` 改为 `browser-check` 可在专用色块窗口验证鼠标、F8 和断开时的按键释放。结束测试后退出信令和探测器。

浏览器测试版优先使用 DXGI 以被控屏原始尺寸采集，并复用 Windows H.264 编码器选择和软件回退。DXGI 桌面静止时按画质菜单所选帧率的一半提交最近一帧。在顶部「控制中心」可切换码率上限和 30／60 帧，菜单以被控端确认的设置为准。默认码率上限为 14 Mbps。浏览器测试版协商 H.264 SDR 4:2:0，真彩和 HDR 显示为不可用。

### Qt 6 客户端

Qt Widgets 客户端使用 `p2premote_core.dll` 的 [C ABI](core/include/p2premote/core_api.h) 访问会话、D3D11 视频和内置会话功能。两者在 Windows x64 上分别使用动态与静态 MSVC 运行库。Qt 界面通过 Windows 等待句柄驱动采集和呈现。

在 x64 Visual Studio 开发终端中设置 `VCPKG_ROOT`，指向已完成 `bootstrap-vcpkg.bat` 的 vcpkg 仓库。用 `& "$env:VCPKG_ROOT/vcpkg.exe" install openssl:x64-windows-static --classic` 安装 OpenSSL。也可通过 `OPENSSL_ROOT_DIR` 指定已安装的 OpenSSL 3 静态库。以下预设通过 vcpkg 的 `qt-ui` 特性安装 Qt 6，再构建和安装 Qt 客户端。当前验证使用 Qt 6.11.3 和 vcpkg 提交 `277978ad2eddc3b05ecf288dcd33071968cd2f79`。

在 [GitHub Releases](https://github.com/qisewai/p2premote-linux/releases/latest) 下载 `p2premote-<版本>-windows-x64-setup.exe`，双击安装。默认安装到 `%LOCALAPPDATA%\Programs\P2P Remote`，从开始菜单启动，可选创建桌面快捷方式。客户端可在 Windows 设置的「已安装的应用」中卸载。如果在客户端内启用了系统被控服务，请先关闭「允许远程控制本机」，再卸载客户端。

Windows 本地打包产物放在仓库根目录的 `dist/` 下。

- `dist/app/` 存放最新 Release 程序和运行库。直接运行其中的 `p2premote_qt.exe`。
- `dist/packages/` 存放带时间戳的便携 ZIP。把 ZIP 拷到目标电脑，完整解压后运行 `p2premote_qt.exe`。

准备好构建依赖后，双击仓库根目录的 [Package-Windows.cmd](Package-Windows.cmd) 即可更新程序并生成 ZIP。依赖放在自定义目录时，可用 `.\Package-Windows.cmd -VcpkgRoot <路径> -MiniRtcDir <路径>`，也可加 `-OutputDirectory <路径>` 指定 ZIP 输出位置。

如需本地生成 EXE 安装包，完整构建 Qt 客户端并安装 Inno Setup 6.3 或更新版本，再从仓库根目录运行。请使用空的 `dist/installer-stage` 目录。

```powershell
cmake --install out/build/windows-x64-qt --config Release --prefix dist/installer-stage
.\tools\p2prelease\Package-WindowsInstaller.ps1 -StageDir dist/installer-stage -OutputDirectory dist/packages
```

也可以手动配置、编译和部署：

```powershell
cmake --preset windows-x64-qt
cmake --build --preset windows-x64-qt-release --parallel
ctest --preset windows-x64-qt-release
```


启用系统服务时，安装程序会把被控端组件和加密的本机配置部署到 `Program Files\P2PRemoteHost`。后台服务在已授权会话连接时按需启动控制台用户的会话辅助进程。文件传输在锁屏时继续，文本剪贴板、文件剪贴板和键盘状态同步暂停到解锁，注销会中止用户态操作。原生 TCP 端口转发在已授权控制的后台服务和普通接收会话中均可用，主控端可指定监听 IP 和端口，并将连接转发至被控端可访问的目标 IP 和 TCP 端口。两端支持 IPv4 和 IPv6。监听端口填 0 时自动分配，监听地址填 `0.0.0.0` 或 `::` 时覆盖相应地址族的所有接口。

远控画面获得键鼠焦点时，主控端暂时使用直接键盘输入。按 F12、切换标签页或离开画面会恢复原输入法。

Qt 远控窗口的「画面 → 画面浮层」可分别开关连接状态和会话秒表，也可一键隐藏全部。连接状态默认位于右下角，秒表默认隐藏，启用后位于右上角。字号、位置和不透明度可在设置中心的「远控与媒体 → 画面浮层」分别调整。

文件剪贴板等功能的操作提示短暂浮在远控画面底部，显示和消失时画面尺寸保持固定。通过主窗口的「运行日志」或远控窗口的「控制中心 → 会话管理 → 查看运行日志」可回看最近 500 条会话与工具事件，按设备和级别筛选，或按关键词搜索。日志保存在内存中，可手动复制单条或导出筛选结果。

Windows 和 Linux 的设置中心共用两级导航，搜索框可以按页面、卡片、选项和说明查找设置。「功能开关」集中列出七项内置功能，可单独启用或停用。画面浮层、快捷输入和键盘状态同步可通过「配置」调整。停用端口转发立即生效，其他开关在下次连接时生效。

便携目录的 `licenses/` 包含 vcpkg 提供的 Qt 与其依赖许可。Qt Base 的对应源码归档可在 [Qt 下载站](https://download.qt.io/archive/qt/6.11/6.11.3/submodules/) 获取，构建补丁来自 [vcpkg qtbase port](https://github.com/microsoft/vcpkg/tree/277978ad2eddc3b05ecf288dcd33071968cd2f79/ports/qtbase)。

## GitHub 发版与客户端更新

[发版工作流](.github/workflows/release.yml) 在推送与 `VERSION` 一致的 `vX.Y.Z` 标签时构建 Windows 和 Linux x64。两端测试通过后，发布任务签名并校验清单、整包和可用的增量包，随后把完整的草稿 Release 发布为最新版本。在 Actions 手动运行工作流可验证构建、签名和草稿上传。临时草稿会自动清理，签名后的验证产物可在对应运行中下载。

Windows 构建从同一批程序和运行库生成 EXE 安装包及便携整包。安装和卸载测试通过后，发布任务将 EXE 和 SHA-256 校验文件一并上传。客户端自动更新使用签名的整包或增量包。

工作流缓存 Windows 的 vcpkg 二进制包以及两端的 MiniRTC 库、头文件和许可文件。MiniRTC 缓存随独立库源码和工具链变动更新。发版配置或依赖文件推送到 `main` 时会运行构建和测试，为后续版本标签预热缓存。也可以在 `main` 手动运行来预热。

首次发版前，把 `p2prelease keygen` 生成的公钥保存到 `cmake/update-public.key`，并把对应私钥的 Base64 内容存为仓库的 Actions secret `P2PREMOTE_UPDATE_PRIVATE_KEY`。发布新版本时先更新 `VERSION` 和 `CHANGELOG.md`，再给该提交打标签并推送标签。普通的分支推送可以继续用于提交代码。

桌面客户端在缓存中有与当前版本和签名匹配的整包时，会优先下载从该版本生成的 BSDIFF40 `.delta` 文件。客户端验签后在缓存中还原并复验整包，随后按正常流程提示重启。首次升级、底包缺失、没有更小的增量包或增量校验失败时，客户端会下载整包。

### Linux 客户端

Linux x86-64 与 Windows 共用直连界面。鼠标移入远程画面即可接管键鼠，F11 切换全屏，F12 释放键鼠。

两端共用 C++ 会话功能与通信协议。Linux 支持文本剪贴板、文件剪贴板、文件传输窗口、原生 TCP 端口转发、快捷宏、键盘锁定状态、手动码率、连接状态和会话秒表。直连凭据使用桌面的 Secret Service 密钥环。

Linux 系统被控服务在 Xorg 和 Wayland DRM/KMS 下均支持局域网及 Tailscale 文件传输、双向文本和文件剪贴板、键盘状态同步与端口转发。桌面辅助进程以当前登录用户身份为每条已授权会话处理剪贴板和文件传输。Wayland 由桌面合成器通过 XWayland 提供剪贴板访问。安装新版后，重新打开 Linux 客户端或重新登录桌面即可启动辅助进程。锁屏时文件传输继续，剪贴板和键盘状态同步暂停，解锁后恢复。注销或切换用户会结束原用户的会话并中止正在进行的文件传输。

Linux 文件管理器和 Windows 资源管理器可以双向复制粘贴文件或文件夹。两侧均通过虚拟文件在粘贴时按需读取内容：Linux 接收时通过用户态 FUSE3 挂载只读虚拟目录（需要 `/dev/fuse` 与 `fusermount3`），复制时不提前下载文件内容，也不占用本地临时目录空间。

Linux 主控端开始绘制时取最新的解码帧。连接状态的 FPS 统计完成窗口缓冲交换的新视频帧，CSV 同时记录解码帧数、解码到绘制的等待时间和绘制到缓冲交换的耗时。端到端回显仍需在实际连接中测量。

Linux 被控端默认以最高 60 fps 采集并提交画面，与 Windows 默认上限一致。

Wayland 前台被控支持局域网直连。用当前登录的桌面用户启动 `p2premote_linux_host --backend=wayland --code <6 到 32 位验证码>`，在系统弹窗中选择显示器并确认共享及远程控制，然后从主控端连接。获准远程控制后，可以使用桌面助手提供的剪贴板和文件传输。只授予屏幕共享时，会话以仅查看方式运行。锁屏、注销或者从系统撤销共享后，采集和键鼠控制会停止。再次共享需要重新启动进程并授权。

在 Linux 客户端的「本机」开启「允许远程控制本机」后，被控服务自动跟随活动桌面选择后端。Xorg 使用 X11 采集，已登录的 Wayland 单显示器会话使用 DRM/KMS。开机时服务会等待活动桌面，锁屏和解锁可继续使用同一条 KMS 连接，注销或切换到其他 Wayland 登录会话会结束原连接。已授权的远程连接可唤醒显示器，并在 GNOME 锁屏界面中正常输入系统密码。

KMS 已在 Intel UHD 630 和 GNOME 上验证，提供画面和键鼠。屏幕方向、显示平面和像素格式取决于驱动支持，显示配置不兼容时服务会等待可用桌面。系统服务使用已有的管理员授权，KMS 采集和键鼠由本机辅助进程处理。

通过命令行启动 KMS 被控时，超过 30 fps 会优先使用 H.264 硬件编码。启用硬件编码后，程序先探测可访问的 DRM render 节点上的 VA-API 编码器（Intel、AMD），再尝试 FFmpeg 提供的 NVIDIA NVENC。两者都不可用或编码失败时回退到 OpenH264。支持 NV12 转换的 KMS 图形路径直接传输 NV12，旧主控需要合成硬件光标时仍可接收画面。

使用系统被控服务时，可在「本机」开启「优先使用硬件编码」。该开关默认关闭，对下一次局域网或 Tailscale被控连接生效。软硬件能力不足时会使用软件编码。

命令行的 `--backend=auto` 也使用上述桌面检测。普通用户启动 Wayland 前台被控时，自动选择 Portal 并按桌面权限提示进行共享。`p2premote_linux_host --backend=auto --probe` 可用于查看后端和启动条件，探测不会请求屏幕共享权限。只构建主控可设置 `-DP2PREMOTE_BUILD_LINUX_HOST=OFF`。只编译 Wayland Portal 后端可设置 `-DP2PREMOTE_LINUX_HOST_X11=OFF -DP2PREMOTE_LINUX_HOST_WAYLAND=ON -DP2PREMOTE_LINUX_HOST_KMS=OFF -DP2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND=OFF`。

在 Linux 客户端的「本机」选择「开启独立桌面」，启动后会显示该桌面的临时连接码。同网段设备可在「局域网 / Tailscale 直连」中发现独立桌面。独立桌面提供单屏 1920×1080 画面与键鼠。KDE Wayland 会话优先使用独立 Plasma 桌面。X11 依次检测支持内建会话管理的 Ubuntu GNOME、UKUI 和 XFCE，使用第一个可用的桌面。麒麟 V10 SP1 可使用已安装的 UKUI 会话。应用在独立桌面内打开，两个桌面可访问该用户的文件。断开主控后会话保留，关闭独立桌面或退出客户端会结束会话。

也可以使用普通用户运行 `p2premote_linux_host --backend=x11-virtual --port 27889 --code <连接验证码>`。可用 `--virtual-desktop=ubuntu`、`--virtual-desktop=ukui` 或 `--virtual-desktop=xfce` 明确选择桌面。独立桌面需要 Xvfb、`dbus-run-session`、XTEST 库和相应的 X11 桌面会话。以 Ubuntu 为例，XTEST 的运行和构建依赖分别为 `libxcb-xtest0` 和 `libxcb-xtest0-dev`。可用 `--backend=x11-virtual --probe` 检查运行条件。

KDE 独立桌面运行单独的 KWin Wayland 合成器，使用独立的 D-Bus、PipeWire 和键鼠连接。本机显示器继续使用原来的会话，锁屏后仍可连接已经开启的独立桌面。运行需要 Plasma 6 的 `kwin_wayland` 和 `plasmashell`、D-Bus、PipeWire、WirePlumber 0.5 或更新版本。系统提供 `kwin_wayland_wrapper` 和 Xwayland 时，独立会话也可以运行 X11 应用。可用 `--backend=wayland-virtual --probe` 检查启动依赖，或使用 `--backend=virtual --virtual-desktop=plasma` 显式选择 Plasma。编译需要 Wayland 客户端开发库、`wayland-scanner`、libei 和 PipeWire 开发库，可用 `-DP2PREMOTE_LINUX_HOST_VIRTUAL_WAYLAND=ON` 要求编入该后端。

接管 KDE 独立桌面时，支持本地光标的主控直接绘制鼠标位置，被控端同步光标形状和热点。仅查看和视频光标模式在视频里保留远端光标。

构建需要 GCC、CMake、Ninja、Xmake、Qt 6.8 或更新版本（Widgets、Network、WebSockets）、OpenSSL、libyuv、libsecret、PulseAudio 和 FUSE3（`fuse3`）的开发包。MiniRTC 还需要归档解压工具、Meson 1.4 或更新版本、Autotools 和 NASM。

Ubuntu 上还需安装 `libavcodec-dev libavutil-dev` 来构建 MiniRTC，安装 `zlib1g-dev libbz2-dev` 来构建更新模块，以及安装 `libxcb1-dev libxcb-shm0-dev libxcb-xfixes0-dev libxau-dev libsystemd-dev libpulse-dev` 来构建被控服务。安装 `libpipewire-0.3-dev` 可编译 Wayland Portal 后端。安装 `libdrm-dev libgbm-dev libegl-dev libgles-dev` 并设置 `-DP2PREMOTE_LINUX_HOST_KMS=ON` 可编译 KMS 后端。运行 Portal 后端需要 PipeWire 以及支持 `RemoteDesktop` 和 `ScreenCast` 的桌面 Portal。

```bash
bash third_party/minirtc/Build-Linux.sh
cmake --preset linux-x64 -DCMAKE_PREFIX_PATH="$HOME/.local/share/p2premote/qt/6.8.3/gcc_64"
cmake --build --preset linux-x64
ctest --preset linux-x64
sudo cmake --install out/build/linux-x64
sudo systemctl daemon-reload
p2premote
```

MiniRTC 默认安装到 `~/.local/share/p2premote/minirtc`。自定义路径时给脚本设置 `P2PREMOTE_LINUX_MINIRTC_DIR`，并把同一路径作为 CMake 的 `-DP2PREMOTE_LINUX_MINIRTC_DIR`。Xmake 可通过 `XMAKE_BIN` 指定。

两端都从 [MiniRTC 独立模块](third_party/minirtc/BUILDING.md) 编译。RTC 传输使用共用源码，平台编解码器位于各自的后端目录。原 Windows 中继恢复对照实验保留在[归档补丁](tools/minirtc_probe/archive/RelayRecovery.patch)中。

安装后，在「本机」打开「允许远程控制本机」，通过桌面的 PolicyKit 授权，再按需打开「允许局域网连接」。首次安装默认关闭被控。接收授权保存在当前安装的 `host.enabled` 标记中。Xorg 被控跟随活动的虚拟终端，已登录的 Wayland 桌面按前述条件自动选择 KMS。

退出或强制结束客户端会断开远程会话，服务进入休眠。关闭窗口到托盘会保留客户端进程，退出可使用托盘菜单里的「退出程序」。关闭「允许远程控制本机」会停止并移除被控服务。

局域网和 Tailscale 被控都支持转发系统声音。主控端在会话顶部的「声音设置」中勾选「远端扬声器声音」即可收听。被控端采集当前已解锁用户的默认音频输出，支持 PulseAudio 和 PipeWire 的 PulseAudio 兼容服务。登录界面和没有可用音频输出的桌面可继续进行画面与键鼠控制。

只需要主控端时使用原有的 `linux-x64-viewer` 预设。WSL 2 的 NAT 网络可能收不到局域网广播，可以手动填写被控端地址，或用 `ip -4 route show default` 查询本机 Windows 网关地址。

### Linux 安装包（`.tar.gz` 与 `install.sh`）

除了 AppImage，还提供包含自包含运行库与安装脚本 `install.sh` 的系统安装包，统一通过 `sudo` 安装到 `/usr/local`：

- 在线一键安装（校验发布清单和安装包的 Ed25519 签名，镜像需原样提供 p2prelease 生成的清单）：

```bash
curl -fsSL https://github.com/qisewai/p2premote-linux/releases/latest/download/install.sh | sudo bash
```

  可选参数：`--version <X.Y.Z>`（安装指定版本）、`--mirror <https://...>`（通过 HTTPS 镜像加速下载，仍强制验签）、`--uninstall`（卸载系统安装与被控服务，保留用户目录 `~/.config/P2PRemote` 中的个人设置）。例如：

```bash
curl -fsSL https://github.com/qisewai/p2premote-linux/releases/latest/download/install.sh | sudo bash -s -- --uninstall
```

- 离线 `.tar.gz` 安装（下载 `p2premote-<版本号>-linux-x64.tar.gz` 后解压执行，或直接指定 `--archive`）：

```bash
mkdir -p p2premote-install
tar -xzf p2premote-<版本号>-linux-x64.tar.gz -C p2premote-install
sudo bash p2premote-install/install.sh
```

首次安装默认关闭被控接收，需在界面「本机 → 允许远程控制本机」启用；升级安装会保留 `/etc/p2premote` 中的现有配置，刷新已部署的 `p2premote-host.service` 单元并重启原本运行中的服务，若任一步骤失败则自动回滚到升级前状态。

在已配置 `linux-x64`（`CMAKE_INSTALL_PREFIX=/usr/local`）的 Linux 构建机上，安装 Python 3、`patchelf` 和 OpenSSL 后即可在本地生成可直接分发的 `.tar.gz` 与 `install.sh`：

```bash
bash tools/p2prelease/Package-LinuxTarball.sh out/build/linux-x64 dist/packages
```

### Linux AppImage

在 Ubuntu 22.04 x86-64 上构建 `linux-x64` 预设，安装前缀用 `/usr/local`。准备 Python 3、`patchelf` 和 [appimagetool](https://github.com/AppImage/appimagetool/releases)，再生成主被控合一的 AppImage：

```bash
bash tools/p2prelease/Package-AppImage.sh out/build/linux-x64 dist/packages/P2PRemote-x86_64.AppImage
```

赋予 AppImage 执行权限后即可直接打开。没有可用的 FUSE 时，可加 `--appimage-extract-and-run` 参数启动。首次开启「允许远程控制本机」时，桌面会请求管理员授权，把客户端和被控服务安装到固定的系统路径，然后重新打开窗口。

可以从终端执行 `sudo env TMPDIR=/root ./P2PRemote-x86_64.AppImage --appimage-extract-and-run --install` 安装或更新系统副本。此命令在仅管理员可访问的目录中解包，保留现有被控配置。首次安装仍由用户开启被控。便携运行时通过下载新 AppImage 更新，已安装的副本可继续使用现有签名更新。

## 计时口径

- `source_qpc` 保留 WGC 给出的合成帧时间。`capture_qpc` 记录应用从帧池取到帧的时间，用作应用内计时起点。`capture_ready_qpc` 标记应用拿到帧纹理。`draw_begin_qpc` 到 `submit_qpc` 包含交换链调整、GPU 纹理复制和绘制指令提交的调用耗时。[WGC 帧时间戳文档](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.direct3d11captureframe.systemrelativetime)
- `present_return_qpc` 是 DXGI `Present` 调用返回时间。屏幕发光延迟需要用高帧率相机测量。测试图的明暗交替带和帧号可用于实验 B 的双屏录像。
- 状态栏显示最近 300 个呈现帧的分段及总耗时 P50/P95。运行中显示最近一次刷新区间的帧率，停止后显示整段会话的平均值。队列深度统计应用持有的待呈现帧，峰值为 1。
- 丢帧计数覆盖应用已收到但未呈现的帧，包括被新帧覆盖、尺寸变化期间跳过和停止时清除的待呈现帧。WGC 内部未交付给应用的帧无法从该计数得知。CSV 保留最近 262,144 个已呈现帧及每帧对应的累计计数。调整窗口触发的缓存画面重绘不计入新帧统计。

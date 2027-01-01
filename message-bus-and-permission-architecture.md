# P2P Remote 用户态插件桥接与权限隔离落地方案

> 历史设计说明。Lua 插件方案已移除，当前功能由 C++ 内置实现，本文涉及脚本、插件清单与扩展接口的内容仅供回顾。

> 实现已接入 Windows 和 Linux。自动化覆盖传输中锁屏、解锁恢复、停用插件、代理断开、未完成上传清理及五种错误原因。Ubuntu 虚拟机已完成 Xorg 锁屏和独立图形登录会话注销验证，并跨机验证了 `NING-WIN` 无人值守服务的目录浏览、文件传输及剪贴板。Windows 真实锁屏、注销和无人登录场景仍待实测。
>
> 适用范围：核心插件宿主（`core/src/plugin_host.*`、`core/src/minirtc_call.*`）、Windows 服务（`host/service_main.cpp`）、Linux 被控端（`host/linux/`）、主控端与插件（`viewer/qt/device_session.*`、`plugins/file-transfer/main.lua`）
>
> 核心目标：以极简的 **「每会话 User Plugin Bridge」** 统一 Windows 与 Linux 的跨身份插件转发，拆分 **「用户已登录」** 与 **「桌面已解锁」** 两个状态位，彻底解决：
> 1. Windows 服务模式（如 NING-WIN）无法使用用户态文件传输与文件剪贴板；
> 2. Linux 锁屏误中断正在进行的文件传输；
> 3. 远端无人登录/锁屏/插件禁用时主控端静默超时、缺少明确提示。

---

## 1. 设计边界与核心原则

### 1.1 明确原则

1. **权限最小化底线不变**：`LocalSystem` / `root` 永远不直接加载 `fs` / `file_clipboard` 插件（保留 [core/src/plugin_host.cpp:3039-3085](core/src/plugin_host.cpp) 的限制）。凡涉及用户个人文件、剪贴板、输入法状态的插件，一律在登录用户的非提升安全上下文中执行，由 OS 原生 NTFS ACL / POSIX UID 约束访问范围。
2. **一会话一连接，不做多会话总线**：被控端每条受控 P2P 会话独立对应一条本机 IPC 连接和一个独立的 `PluginHost` 实例（沿用并演进 Linux 现有的 [host/linux/clipboard_agent.cpp](host/linux/clipboard_agent.cpp) 模型）。天然物理隔离、断线即释放句柄与 FUSE 挂载，**所有 Lua 插件零多会话改造成本**。
3. **双状态正交治理**：把「用户仍处于登录会话（`logged_in`）」和「桌面处于解锁态（`unlocked`）」拆开：
   - `file-transfer` 仅要求 `logged_in`：锁屏继续传，注销立即中止并清理；
   - `clipboard-sync` / `file-clipboard` / `keyboard-sync` 要求 `unlocked`：锁屏立即暂停并清状态，解锁恢复。
4. **控制与数据各走其道，零破坏兼容**：音视频、输入和原生 `tunnel`（端口转发）继续直通 MiniRTC 通道，不经过用户态插件桥；P2P `"plugin"` 通道保持现有 `PluginPacket{id, type, payload}` 格式不变。

### 1.2 明确的非目标（刻意不做）

- **不造通用 Pub/Sub 消息总线 / `BusBroker` / Topic 路由器**：需要跨进程转发的 host 插件只有 4 个（`file-transfer`、`clipboard-sync`、`file-clipboard`、`keyboard-sync`），Qt 状态查询继续走现有轻量通道，主控端进程内继续用 Qt 信号槽。
- **不做多 `session_id` 复用与动态 handler 仲裁**：单会话单连接已保证严格隔离。
- **不做固定目录「设备收件箱（Device Inbox）」**：不在 `SYSTEM`/`root` 侧打开新的文件写入攻击面；若未来确有“开机无人登录投递文件”需求，再独立评审。
- **不要求登录自启或常驻 Qt 窗口**：Windows 用户态代理由服务按需拉起，空闲时零后台常驻进程，关闭 Qt 主窗口不影响传输。

---

## 2. 总体架构：每会话 `UserPluginBridge`

双端采用完全同构的点对点桥接模型：

```mermaid
flowchart LR
    subgraph REMOTE["远端主控端"]
        R_UI["Qt 主控 / DeviceSession"]
        R_PLUG["主控 PluginHost"]
        R_TUN["TcpTunnelEndpoint (viewer)"]
    end

    subgraph P2P["MiniRTC SRTP 会话 (每连接独立)"]
        CH_MEDIA["desktop / audio / control / cursor"]
        CH_TUN["tunnel (原生端口转发)"]
        CH_PLUG["plugin (PluginPacket)"]
    end

    subgraph HOST_SVC["被控服务进程 (SYSTEM / root)"]
        H_CORE["桌面采集 / 输入注入 / 音频"]
        H_TUN["TcpTunnelEndpoint (host)"]
        H_BRIDGE["UserPluginBridge\n(监听登录态/锁屏态 + 转发用户态插件帧)"]
    end

    subgraph HOST_USER["登录用户态代理进程 (非提升用户身份, 独立于 Qt 窗口)"]
        U_PLUG["PluginHost (host=true, restricted=false)\n• file-transfer (logged_in)\n• clipboard-sync / file-clipboard / keyboard-sync (unlocked)"]
    end

    R_UI <--> CH_MEDIA <--> H_CORE
    R_TUN <--> CH_TUN <--> H_TUN
    R_PLUG <--> CH_PLUG <--> H_BRIDGE
    H_BRIDGE <== "一会话一受鉴权本机 IPC\n(Win 一次性管道 / Linux Unix SEQPACKET)" ==> U_PLUG
```

### 2.1 模块职责边界

| 组件 | 运行身份 | 生命周期 | 职责 |
| --- | --- | --- | --- |
| **被控服务**（Win `p2premote_service.exe --service` / Linux `p2premote_linux_host`） | `SYSTEM` / `root` | 随系统服务常驻 | 持有 P2P 连接与原生 `tunnel` 端口转发。Windows 通过控制台子进程采集桌面、处理键鼠和音频。`UserPluginBridge` 根据 `logged_in` / `unlocked` 状态转发用户态插件帧，无可用代理时回传 `unavailable`。 |
| **用户态插件代理**（Win `p2premote_service.exe --user-agent` / Linux `p2premote_clipboard`） | 登录用户（非提升） | 随单次受控会话创建/结束，注销即回收 | 托管完整 `PluginHost`（无 Qt 依赖要求，Linux 沿用现有关联 Qt 剪贴板的 `fork` 子进程）；按 `LockState` 启停剪贴板类插件；受 OS 真实文件权限约束。 |
| **本机 Qt 客户端**（`p2premote_qt.exe` / `p2premote`） | 登录用户桌面 | 随用户开关窗口 | 主控界面与本机配置入口；关闭窗口不影响被控服务与用户态代理工作。 |

---

## 3. 权限与生命周期策略

### 3.1 功能策略矩阵

由被控端根据会话控制权（`allow_input` / `SupportsControl()`）、本机插件启用态（`PluginRegistration`）与两级用户状态共同裁决：

| 功能 / 插件 | 执行进程 | 所需条件 | 无人登录 | 已登录且解锁 | 传输中途锁屏 | 注销 / 切换用户 |
| --- | --- | --- | --- | --- | --- | --- |
| **桌面画面与控制** | 被控服务 | 会话授权 | Win/X11 可见登录屏 | 正常 | 正常（可输入密码解锁） | 跟随新桌面 / 释放输入 |
| **端口转发（`tunnel`）** | 被控服务 | `allow_input` + `PortForwardPolicy` | **可用** | **可用** | **继续运行** | **继续运行** |
| **`file-transfer`** | 用户态代理 | `allow_input` + `logged_in` | 拒绝（`no_user_logged_in`） | **可用** | **保持活跃继续传输** | **立即断连、关句柄、清 `.p2ptmp`** |
| **`clipboard-sync` / `file-clipboard`** | 用户态代理 | `allow_input` + `unlocked` | 不可用 | **可用** | **立即暂停、清缓存与 FUSE** | **立即销毁** |
| **`keyboard-sync`** | 用户态代理 | `allow_input` + `unlocked` | 不可用 | **可用** | **暂停** | **立即销毁** |

> 需要跨进程转发的插件集合统一封装在公共函数 `IsUserSessionPlugin(std::string_view plugin_id)` 中（包含 `file-transfer`、`clipboard-sync`、`file-clipboard`、`keyboard-sync`），取代分散在 [host/linux/clipboard_endpoint.cpp:8-13](host/linux/clipboard_endpoint.cpp) 和 [host/service_main.cpp:805](host/service_main.cpp) 的重复硬编码。

### 3.2 `PluginHost` 单点升级：`SetDesktopUnlocked(bool)`

当前 `PluginHost::SetConnected(bool)` 对所有插件一刀切开关（[core/src/plugin_host.h:39](core/src/plugin_host.h)）。新增一个方法：

```cpp
// 仅影响需要桌面解锁的 host 插件（含 clipboard / file_clipboard / input 权限）；
// file-transfer（仅需 fs + channel）不受锁屏影响，直到 SetConnected(false) 或 Stop()。
void SetDesktopUnlocked(bool unlocked) noexcept;
```

行为定义：
- 每个 `LuaPlugin` 根据其 `manifest` 推导 `requires_unlocked = host && (manifest.clipboard || manifest.file_clipboard || manifest.input)`（未来若需要也可由 `plugin.json` 可选字段 `"unlock_required": true|false` 覆盖）。
- `SetDesktopUnlocked(false)` 时：
  1. 仅对 `requires_unlocked == true` 的插件触发 `disconnected` 回调，阻止其再收发帧；
  2. 立即清理 `runtime.file_clipboard`（卸载 Linux FUSE / 释放虚拟文件状态）并暂停剪贴板轮询，防止锁屏期间密码或敏感剪贴板内容泄漏；
  3. `file-transfer` 的文件句柄、分块窗口与定时器**完全不受影响**。
- `SetDesktopUnlocked(true)` 时：对上述插件重新触发 `connected` 回调并恢复剪贴板监视。
- `SetConnected(false)` / `Stop()` 时：所有插件（含 `file-transfer`）统一断开、关闭文件句柄并清理临时文件。

---

## 4. 极简 IPC 协议（双端共用）

定义纯协议头 `proto/include/p2premote/user_bridge_protocol.h`（与 [plugin_protocol.h](proto/include/p2premote/plugin_protocol.h) 同级，纯 C++20，零平台依赖）。

### 4.1 帧结构

Linux `SOCK_SEQPACKET` 自带消息边界，直接收发 `tag + body`；Windows Named Pipe 为字节流模式，在外层加 4 字节小端长度前缀 `uint32_t frame_len`（上限 `1 + plugin_frame_limit`，即 `65537` 字节）：

```text
+---------------+------------------------------------------+
| tag (1 byte)  | body (0 .. 65536 bytes)                  |
+---------------+------------------------------------------+
```

仅定义 **3 种帧**（连接关闭 EOF 本身即代表会话结束或用户注销）：

| `tag` | 名称 | 方向 | `body` 格式 | 用途 |
| --- | --- | --- | --- | --- |
| `0x01` | `PluginFrame` | 双向 | 原始 `PluginPacket` 编码字节 | 零二次封装透传插件消息 |
| `0x02` | `LockState` | Host → Agent | `1 byte`: `0` = 锁屏，`1` = 解锁 | 驱动代理调用 `PluginHost::SetDesktopUnlocked` |
| `0x03` | `AgentReady` | Agent → Host | UTF-8 逗号分隔的已加载插件 ID（如 `file-transfer,clipboard-sync`） | 通知 Host 当前用户加载的插件集合。请求未加载插件时返回 `plugin_disabled`。已加载插件被停用时，主动通知等待数据的主控。 |

**队列与背压**：桥接使用有界发送队列（最多 `256` 帧 / `2 MiB`）。检测到锁屏时，服务丢弃仍待转发的桌面插件帧，并向队列里的控制请求回复 `desktop_locked`。文件传输帧继续按现有 ACK 窗口限速。

### 4.2 结构化快返错误（兼容现有 P2P `"plugin"` 通道）

当 Host 收到远端 `PluginPacket{id, type, payload}`（且 `IsUserSessionPlugin(id)` 为真）但无法投递时，不再静默丢弃，而是直接沿原会话的 `"plugin"` 通道回复：

```text
PluginPacket { id = req.id, type = "unavailable", payload = "<reason>" }
```

| `reason` | 触发条件 | 主控端展示文案建议 |
| --- | --- | --- |
| `no_user_logged_in` | 远端控制台无已登录交互用户 | 远端当前无人登录桌面，无法访问用户文件 |
| `desktop_locked` | 请求了需解锁的插件，且远端处于锁屏态 | 远端桌面已锁屏，请解锁后重试 |
| `plugin_disabled` | 代理已上报 `AgentReady`，但该插件未在列表内 | 远端用户已停用该插件 |
| `agent_offline` | 用户已登录但代理启动/连接失败或异常退出 | 远端用户态服务暂不可用，请稍后重试 |
| `user_logged_out` | 传输中途用户注销或切换账号（Host 主动下发） | 远端用户已注销，传输已中止 |

> 控制请求（如 `hello`、`list`、`up_open`、`dn_open`）按上述原因快返。注销时主动通知对端。已就绪的代理异常断开时，向其已加载的插件主动发送一次 `agent_offline`，让等待数据的主控立即中止。收到 `unavailable` 时直接处理，避免循环应答。

---

## 5. 双端实现细节

### 5.1 Linux 端（增量改造，不推翻重写）

现有 [host/linux/clipboard_endpoint.cpp](host/linux/clipboard_endpoint.cpp)、[clipboard_relay.cpp](host/linux/clipboard_relay.cpp)、[clipboard_agent.cpp](host/linux/clipboard_agent.cpp)、[clipboard_session.cpp](host/linux/clipboard_session.cpp) 已经非常精简（总计约 250 行），直接在此基础上做 4 处精准改动：

1. **拆分登录态与解锁态**（[host/linux/desktop_target.h](host/linux/desktop_target.h)）：
   - 保留 `valid()` 语义不变（避免影响 [host/linux/desktop_access.h](host/linux/desktop_access.h) 与音频采集）；
   - 新增 `logged_in()`：`server != DisplayServer::unknown && epoch && !session_id.empty()`；
   - [host/linux/desktop_target.cpp](host/linux/desktop_target.cpp) 的 `ActiveUserDesktop()` 保持不变，已正确分别返回登录会话信息和 `unlocked = Unlocked(id)`。
2. **锁屏不断 IPC 连接，改发 `LockState`**（[host/linux/clipboard_relay.cpp](host/linux/clipboard_relay.cpp)、[clipboard_endpoint.cpp](host/linux/clipboard_endpoint.cpp)）：
   - `OpenClipboardEndpoint` 与 `ClipboardRelay::Run` 的连接保持条件从 `active->valid()` 改为 `active->logged_in()`（并持续校验 `frame_target->SameLogin(*active)`）；
   - 记录 `last_unlocked`，每当 `active->unlocked` 变化（含首次连接成功后），立即通过 `fd` 发送 `0x02 LockState`；
   - 仅当 `!active || !active->logged_in() || !frame_target->SameLogin(*active)`（即注销、换用户、切走 VT）时关闭 `fd` 并向对端发送 `unavailable:user_logged_out`。
   - 已就绪的代理连接提前关闭时，立即停止转发，通过下一次登录状态检查区分用户注销与代理掉线。logind 的 `closing` 会话视为已不可用。
3. **代理进程响应 `LockState` 并上报 `AgentReady`**（[host/linux/clipboard_agent.cpp](host/linux/clipboard_agent.cpp)、[clipboard_session.cpp](host/linux/clipboard_session.cpp)）：
   - `clipboard_agent.cpp` 的 `accept4` 鉴权从 `active->valid()` 改为 `active->logged_in()`（锁屏态也可建立或保持文件传输会话）；
   - `RunHostClipboardSession` 改用 `user_bridge_protocol` 收发帧：启动 `PluginHost` 后发送 `0x03 AgentReady`；收到 `0x02 LockState` 时调用 `plugins.SetDesktopUnlocked(unlocked)`；收到 `0x01 PluginFrame` 时交给 `plugins.Receive(...)`。
4. **Socket 防抢注加固（随手修复）**：
   - 将抽象命名空间 `p2premote-clipboard.<uid>.<session_id>` 迁至用户专属 runtime 目录 `/run/user/<uid>/p2premote-agent.<session_id>.sock`（目录本身 `0700` 归 `<uid>` 所有，socket 权限 `0600`），保留现有 `SO_PEERCRED` + `/proc/<pid>/exe` inode 双重校验，彻底消除抽象命名空间抢注风险且无需反转 C/S 方向。

### 5.2 Windows 端（打通 NING-WIN 服务模式）

充分利用仓库现状：**[core/src/plugin_host.cpp](core/src/plugin_host.cpp) 在 Windows 上零 Qt 依赖**，且 `p2premote_service.exe` 与 `p2premote_core.dll` 已部署在受保护目录 `Program Files\P2PRemoteHost\runtime-*`（[host/service_main.cpp:804-860](host/service_main.cpp)）。

1. **部署补齐插件文件**（[host/service_main.cpp:805](host/service_main.cpp)）：
   - 将 `file-transfer`、`file-clipboard` 加入 `service_plugins[]`，随服务安装一起复制到受保护目录 `Program Files\P2PRemoteHost\runtime-*\plugins\`；
   - 因为 `RestrictedHostAccount()`（[core/src/plugin_host.cpp:3039-3085](core/src/plugin_host.cpp)）会拒绝 `SYSTEM` 加载 `fs` / `file_clipboard`，所以 Session 0 的 `--service` 仍拒绝在 `SYSTEM` 进程内加载它们。
2. **新增 `p2premote_service.exe --user-agent` 模式**（[host/service_main.cpp](host/service_main.cpp)）：
   - 命令行参数：`--user-agent --pipe <unique_pipe_name>`；
   - 打开指定 Named Pipe 后，在收发任何数据前调用 [host/service_protocol.h](host/service_protocol.h) 的 `SystemOwnedObject()` 校验管道属主必为 `WinLocalSystemSid`；
   - 创建 Win32 消息泵线程（供原生剪贴板监视使用）与 `PluginHost(host=true, send, plugin_dir, ..., user_config_dir)`：
     - `plugin_dir` 指向受保护安装目录的 `plugins\`（防止低权限篡改 Lua 脚本）；
     - `user_config_dir` 使用当前登录用户的 `%LOCALAPPDATA%\P2PRemote`（与 `p2premote_qt.exe` 的插件开关配置共享，用户在设置里停用 `file-transfer` 立即生效）；
   - 启动后立即发送 `0x03 AgentReady`，随后循环收发 `0x01 PluginFrame` / `0x02 LockState`；管道断开（EOF）时调用 `plugins.Stop()` 并干净退出。
3. **服务按需拉起与一次性管道鉴权**（新增 `core/src/win_user_plugin_bridge.{h,cpp}`，由 [core/src/minirtc_call.cpp](core/src/minirtc_call.cpp) 在 `host_ && RestrictedHostAccount() && allow_input_ && !diagnostics_` 时启用）：
   - **触发时机**：受控 P2P 会话连通（`SetPluginsConnected(true)`）时，查询当前控制台会话 `WTSGetActiveConsoleSessionId()`；
   - **获取非提升登录用户 Token**：调用 `WTSQueryUserToken(console_session, &user_token)`：
     - 若返回 `ERROR_NO_TOKEN`（无人登录），记录状态为 `no_user_logged_in`，后续收到用户态插件帧直接回 `unavailable:no_user_logged_in`；
     - 验证令牌属于当前控制台的非服务用户。分权管理员使用非提升的受限令牌（`TokenElevationTypeLimited`）。服务取得完整令牌时，只有同一用户的受限副本通过校验才会启动代理。没有可用的非提升令牌时返回 `agent_offline`，原生端口转发仍可用。
   - **一次性随机 Named Pipe**：创建 `\\.\pipe\P2PRemoteUserBridge-<32字节随机十六进制>`，带 `FILE_FLAG_FIRST_PIPE_INSTANCE | PIPE_REJECT_REMOTE_CLIENTS`，SDDL 仅授权 `SY`（LocalSystem）与该用户的精确 SID（`(A;;GA;;;SY)(A;;0x120083;;;<UserSID>)`），实例上限设为 `1`；
   - **拉起与托管**：用 `CreateEnvironmentBlock(&env, user_token, FALSE)` + `CreateProcessAsUserW`（`lpDesktop = L"winsta0\\default"`，镜像为受保护目录下的 `p2premote_service.exe --user-agent --pipe ...`）拉起子进程，并绑定 `JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE` 的 Job Object；
   - **连接核验**：`ConnectNamedPipe` 成功后用 `GetNamedPipeClientProcessId` 确认对端 PID **严格等于**刚拉起的子进程 PID，杜绝任何第三方连接。
4. **Windows 锁屏与注销感知**：
   - Session 0 中的桥接线程通过消息窗口调用 `WTSRegisterSessionNotification(hwnd, NOTIFY_FOR_ALL_SESSIONS)`，只对已绑定控制台登录的 `WM_WTSSESSION_CHANGE` 更新插件权限：
     - `WTS_SESSION_LOCK` → 向桥接发送 `0x02 LockState(0)`；
     - `WTS_SESSION_UNLOCK` → 发送 `0x02 LockState(1)`；
     - `WTS_SESSION_LOGOFF` / `WTS_CONSOLE_DISCONNECT` → 关闭管道、终止 Job，并向远端发 `unavailable:user_logged_out`。
   - 初始连接时通过 `WTSQuerySessionInformationW(..., WTSSessionInfoEx, ...)` 查询 `SessionFlags`（`WTS_SESSIONSTATE_LOCK` / `WTS_SESSIONSTATE_UNLOCK`）下发首帧 `LockState`。
5. **Session 0 的 SCM 服务持有无人值守的 MiniRTC 和 TCP 转发连接**。控制台会话内的 `--desktop-worker` 处理 DXGI、键鼠、光标和音频，通过每次启动新建、仅允许 LocalSystem 访问的通道交换数据。控制台切换或注销时立即清除旧通道，再为当前控制台启动桌面子进程。插件桥接仍绑定原用户的登录实例。
6. **`MiniRtcCall` 路由接入**（[core/src/minirtc_call.cpp:228-235, 432-446](core/src/minirtc_call.cpp)）：
   - 当 `host_ && RestrictedHostAccount() && allow_input_ && !diagnostics_` 时，把 `IsUserSessionPlugin(packet->id)` 的入站帧交给 `WinUserPluginBridge`，不再交给 `SYSTEM` 进程内的 `plugins_`（同时服务侧 `plugins_` 不再重复加载 `clipboard-sync` / `keyboard-sync`，统一交由 `--user-agent` 承载，避免双端同时抢剪贴板）。

---

## 6. 分步实施路线与验收清单

分 **3 个独立可测、可分批合入的步骤**推进：

### Step 1：共享协议 + `PluginHost` 锁屏粒度 + 修复 Linux 锁屏断文件传输

- **改动文件**：
  - 新增 `proto/include/p2premote/user_bridge_protocol.h` 及 `proto/user_bridge_protocol_test.cpp`（编解码、长度上限校验、`IsUserSessionPlugin`）。
  - 修改 [core/src/plugin_host.h](core/src/plugin_host.h)、[core/src/plugin_host.cpp](core/src/plugin_host.cpp) 及 [core/src/plugin_host_test.cpp](core/src/plugin_host_test.cpp)：新增 `SetDesktopUnlocked(bool)` 与已加载插件列表查询 `LoadedPluginIds()`。
  - 修改 [host/linux/desktop_target.h](host/linux/desktop_target.h)、[clipboard_endpoint.cpp](host/linux/clipboard_endpoint.cpp)、[clipboard_relay.cpp](host/linux/clipboard_relay.cpp)、[clipboard_agent.cpp](host/linux/clipboard_agent.cpp)、[clipboard_session.cpp](host/linux/clipboard_session.cpp) 及对应测试。
- **验收标准**：
  - 单元测试全绿：`user_bridge_protocol_test`、`plugin_host_test`（新增锁屏仅停剪贴板不停文件传输用例）、`linux_clipboard_session_test`、`linux_host_test`、`linux_file_clipboard_test`。
  - 实测：向 Linux 传大文件中途锁屏，传输持续完成且校验一致；锁屏期间剪贴板同步暂停、解锁后恢复；注销用户时传输立刻中止且无残留 `.p2ptmp`。
  - Ubuntu 22.04 验证记录：虚拟机内的主控通过 LAN 和 MiniRTC 连接临时被控实例。192 MiB 文件上传到 1% 时锁定真实 Xorg 会话，上传完成后两端 SHA-256 一致。使用独立 X11 剪贴板验证了双向文本同步在锁屏时暂停、解锁后恢复。传输中强制终止测试代理子进程后，目标目录没有成品或 `.p2ptmp` 残留。原生构建的 21 项 CTest 全部通过。
  - 在独立虚拟终端注册使用 Xvfb 的 logind 图形登录会话，上传 192 MiB 测试文件至 1% 时由 logind 执行注销。主控收到 `user_logged_out`，目标目录没有成品或 `.p2ptmp` 残留。测试后切回原有桌面会话。

### Step 2：Windows 服务 `--user-agent` 与 `WinUserPluginBridge`（解决 NING-WIN）

- **改动文件**：
  - 新增 `core/src/win_user_plugin_bridge.{h,cpp}`（一次性管道 + `WTSQueryUserToken` + `CreateProcessAsUserW` + Job Object + WTS 锁屏/注销监听）。
  - 修改 [core/src/minirtc_call.h](core/src/minirtc_call.h)、[core/src/minirtc_call.cpp](core/src/minirtc_call.cpp)：服务态 host 将用户态插件帧路由至 `WinUserPluginBridge`。
  - 新增 `--user-agent` 入口和 `file-transfer`、`file-clipboard` 部署项。Session 0 服务持有网络连接，桥接线程监听 `WM_WTSSESSION_CHANGE`。[Windows 服务](host/service_main.cpp)
- **验收标准**：
  - Windows 单测覆盖：一次性管道 SDDL 与 PID 校验、无登录用户返回 `no_user_logged_in`、进程随会话结束被 Job 回收。
  - 实测（NING-WIN）：通过 Windows 无人值守服务连入后，Linux 主控可浏览 `ning` 的桌面/下载目录并双向传文件、使用文本和文件剪贴板；关闭 NING-WIN 的 Qt 主窗口或锁屏，文件传输不断；注销 `ning` 时立即中止；未登录用户时不再卡死。
  - 跨机验证记录：Ubuntu 主控通过 LAN 连入 `NING-WIN` 的新版 `LocalSystem` 服务。配套 Qt 客户端未启动时，服务仍以 `ning` 身份启动用户态插件代理，并成功列出该用户的桌面和下载目录。双向各传输一个 8 MiB 文件，SHA-256 一致。双向文本剪贴板通过，双向 512 KiB 文件剪贴板也通过内容校验，覆盖 Windows OLE 虚拟文件和 Linux FUSE 读取。
  - Ubuntu 主控在上传到 1% 时主动断开，Windows 端未留下成品或 `.p2ptmp`，用户态代理随连接回收。该记录覆盖连接断开，Windows 图形会话注销仍待实测。

### Step 3：结构化 `unavailable` 快返与主控端错误提示

- **改动文件**：
  - 修改 `host/linux/clipboard_relay.cpp` 与 `core/src/win_user_plugin_bridge.cpp`：在 `no_user_logged_in` / `desktop_locked` / `plugin_disabled` / `agent_offline` / `user_logged_out` 时沿 `"plugin"` 通道直接回 `unavailable`。
  - 修改 [plugins/file-transfer/main.lua](plugins/file-transfer/main.lua) 与 [viewer/qt/device_session.cpp](viewer/qt/device_session.cpp)：收到 `unavailable` 立即关闭等待弹窗并展示对应中文原因，替换当前的 5 秒盲等超时。
- **验收标准**：
  - 覆盖 5 种 `unavailable` 原因码的 `plugin_host_test` 用例通过；主控端在无人登录/锁屏/插件禁用场景下 1 秒内给出明确中文提示。
  - Ubuntu 22.04 单次端到端测量中，主控分别在 203 ms、258 ms、212 ms、16 ms 和 42 ms 收到无人登录、桌面锁屏、插件停用、代理掉线和用户注销对应的中文提示。

---

## 7. 安全审计检查清单

实施与 Review 时逐项核对以下 5 条红线：

1. **绝不提权读写用户文件**：确认 `SYSTEM`/`root` 侧依然拦截 `fs` 与 `file_clipboard`；Windows `--user-agent` 的进程令牌为登录用户非提升权限，加载的 Lua 脚本来自受保护的 `Program Files\P2PRemoteHost` 而非用户可写目录。
2. **管道/套接字防抢注与防冒充**：Windows 使用一次性随机名管道 + `FILE_FLAG_FIRST_PIPE_INSTANCE` + 精确 `(SY + UserSID)` SDDL + 客户端 PID 强匹配 + 客户端 `SystemOwnedObject()` 验属主；Linux 使用 `/run/user/<uid>/`（`0700`）下 `0600` 套接字 + `SO_PEERCRED` + `/proc/<pid>/exe` inode 校验。
3. **跨用户会话绝对隔离**：用户注销或切换控制台会话时，立即关闭 IPC 并终止子进程/Job；下一会话重新创建全新管道与用户代理，绝不复用句柄或 `PluginHost` 实例。
4. **锁屏剪贴板防泄漏**：`LockState(0)` 必须同步暂停 `clipboard-sync` / `file-clipboard` / `keyboard-sync` 并卸载虚拟文件 FUSE / 清理挂起传输状态，仅保留 `file-transfer`。
5. **异常退出清理**：Windows 通过 Job Object 回收代理，未完成写入的文件句柄设置删除标记。Linux 子进程收到 IPC EOF、`SIGTERM` 或 `SIGHUP` 时走 `PluginHost::Stop()`，关闭文件槽位、清理临时文件并卸载 FUSE。支持 `O_TMPFILE` 的 Linux 文件系统由内核回收未链接文件。需要具名暂存时，同一登录用户的本地监听器创建该名称并保持目录及文件句柄。代理强制退出后，监听器只回收仍与登记文件对应的暂存项，并卸载该代理留下的 FUSE 挂载。监听器和代理同时被强制杀死，或系统崩溃时，具名暂存仍可能残留。

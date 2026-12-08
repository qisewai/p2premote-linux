# 自动模式智能带宽适配方案实施文档

> 状态：实施设计稿（指导后续分阶段开发与验收）
>
> 日期：2026-12-08
>
> 适用范围：Windows / Linux 原生被控与主控端（`core/`、`host/linux/`、`viewer/linux/`、`viewer/qt/`）、浏览器网页端（`signaling/cmd/minirtcsignal/web/viewer.js`）、传输与拥塞控制库（`third_party/minirtc/`）

---

## 1. 目标、设计原则与核心 KPI

### 1.1 核心目标

在远程桌面默认 **「自动」** 画质模式下，实现 **「快速适配带宽、流畅响应画面、静止锐利清晰」**，同时覆盖 **原生客户端（Windows / Linux Qt）** 与 **浏览器网页端**：

1. **快速适配带宽**：建连首秒与网络环境变化（局域网/公网/中转切换、链路限速骤降与恢复、桌面从长时间静止突然转为高频滚动）后，能在亚秒至 1.5 秒内逼近当前链路可承载的最高无拥塞码率，不再被动等待数秒甚至十几秒慢爬坡。
2. **流畅响应画面**：严控发送侧排队积压，保证高动态交互（快速滚动代码/网页、拖拽窗口、游戏/视频预览）下的低输入回显延迟与连续帧率；当带宽暂时不足以支撑原生分辨率 60 fps 时，允许自动档平滑保底降帧率或短暂降一档分辨率保跟手，操作停下后迅速恢复原生分辨率与文字锐利度。
3. **静止保清晰、网页端不失控**：桌面静止低流量期间保留最近验证过的健康带宽预算，不因 ALR 低发送量导致复动时掉渣；补齐浏览器网页端（`DataChannelTransport`）的动态调码与收端反馈闭环，消除自动档 `30 Mbps` 盲发打爆弱网的缺陷。

### 1.2 设计原则

1. **单环治理原则（不外挂“第二套拥塞环”）**：原生端 `IceTransportController` 内部已经完整运行着 WebRTC GCC（`DelayBasedBwe` / `TrendlineEstimator`、`SendSideBandwidthEstimation`、`ProbeController`、`PacedSender`）。禁止在应用层外包一层“发现 RTT/队列升高就另砍 20% 视频预算”的双环控制——否则同一轮队列波动会被 GCC 和外层连续削减，触发 ALR（Application-Limited Region，应用受限区）锁死恢复通道。所有快速收敛与排队控制均直接做在 MiniRTC 控制环内部。
2. **明确语义分离原则**：区分「**自动档（`automatic`）**」与「**固定手动档（`original` / `ultra` / `high` / `custom`）**」。手动档仍严格以用户设定上限与现有习惯为准，**只有「自动」档位启用全自动快速探测、有界队列与弹性分辨率/帧率协同**。
3. **向后兼容原则**：协议演进基于现有 `media_version = 5`（`proto/input_protocol.cpp`）做增量扩展。新旧端混连时，旧端忽略未知媒体控制消息并回退到现有固定上限请求流，保证不断连、不报错。
4. **可观测先行原则**：任何阈值调整前先补全传输核心与核心层的分秒统计和 CSV 导出字段，以真实压测指标（首秒收敛时间、P95 发送排队延迟、Pacer 拒帧数、降速/恢复耗时）为调参依据。

### 1.3 核心量化 KPI

| 验收维度 | 指标定义 | 目标门槛 |
| --- | --- | --- |
| **冷启动收敛速度（局域网）** | 本地/百兆以上局域网直连，从首包反馈到可用带宽估计达到实际可用带宽 80%（上限 30 Mbps） | ≤ 0.6 秒 |
| **冷启动收敛速度（公网直连）** | 公网 UDP 直连（如 15–30 Mbps、RTT 20–50 ms）达到 ≥ 80% 可用带宽 | ≤ 1.2 秒 |
| **带宽骤降响应时间** | 公网带宽从 20 Mbps 骤降至 4 Mbps，视频发送预算回落并恢复 Pacer 低队列的时间 | ≤ 500 ms |
| **带宽恢复收敛时间** | 限速从 4 Mbps 解除回 20 Mbps，视频预算恢复至 ≥ 16 Mbps 的时间 | ≤ 1.5 秒 |
| **静止切动态拉升** | 静止 10 秒（处于 ALR）后突然连续滚动/拖拽，码率拉升至最近已验证带宽所需时间 | ≤ 300 ms |
| **发送侧排队延迟** | 自动档持续滚动期间，桌面视频包在 Pacer 的 P95 排队等待时长 | ≤ 45 ms（正常稳态） |
| **高动态 Pacer 拒帧率** | 稳态及带宽变化后（排除骤降瞬态 500 ms），因 Pacer 满队被丢弃的采集帧占比 | < 2% |
| **静止文字恢复** | 若高动态期间发生临时分辨率降档，桌面停止变化后恢复原生清晰度时间 | ≤ 500 ms |
| **网页端弱网可控性** | 浏览器接入 `5 Mbps` 限速或 TURN 中转，稳定后无持续 1 秒以上卡顿，编码器不因调码反复重建发 I 帧 | 调码无编码器重建，丢包率 < 2% |

---

## 2. 现状分析与 5 个真实代码根因

### 2.1 当前双链路传输结构图

```mermaid
flowchart LR
    subgraph UI["主控端 UI 与协议 (viewer/qt · viewer/linux · viewer.js)"]
        QAuto["Qt 自动档 / 原画档"] -->|"两者均发送 bitrate = 30 Mbps"| MsgV5["media_version = 5 Request(2)"]
        WAuto["网页端 自动档 / 原画档"] -->|"两者均发送 bitrate = 30 Mbps"| MsgV5
    end

    MsgV5 -->|"原生被控端"| NativeBranch["IceTransportController + GCC + PacedSender"]
    MsgV5 -->|"浏览器网页端"| WebBranch["DataChannelTransport (无 GCC / 无 Pacer)"]

    subgraph NativeProblem["原生端瓶颈"]
        NativeBranch --> P1["MaintainResolution 写死: 禁用有界队列与弹性降级"]
        NativeBranch --> P2["CongestionWindowPushback 注释关闭: 突发无反压"]
        NativeBranch --> P3["直连固定 2.5M 起步 + ALR 退出后 5s/8s 才探针"]
    end

    subgraph WebProblem["网页端瓶颈"]
        WebBranch --> W1["UpdateVideoBitrateLimit 直接锁定 init=max=30M 盲发"]
        WebBranch --> W2["每次调码走 ReconfigureVideo 重建编码器并强制 IDR"]
        WebBranch --> W3["无 RTCPeerConnection.getStats 收端反馈闭环"]
    end
```

### 2.2 经源码核实的 5 个根因清单

| 编号 | 根因 | 精确代码位置 | 机制分析与表现 |
| --- | --- | --- | --- |
| **R1** | **协议层未区分「自动」与「原画 30M」** | `viewer/qt/app_settings.cpp:172-181`<br>`signaling/cmd/minirtcsignal/web/viewer.js:58`<br>`proto/include/p2premote/media_settings.h:46-51`<br>`proto/input_protocol.cpp:122-136` | Qt `videoBitrateMbps(automatic)` 与 `original` 同返回 `30`；网页 `bitratePresets` 中 `automatic: 30, original: 30`；`MediaSettings` 结构体只有 `{bitrate, fps, color}`，被控端无法得知主控选择的是“自动弹性适配”还是“手动锁 30 Mbps 上限”。 |
| **R2** | **写死 `MaintainResolution` 关掉有界队列与降级保护** | `core/src/minirtc_desktop_video.h:12`<br>`host/linux/host_session.cpp:391-392`<br>`third_party/minirtc/src/transport/ice_transport_controller.cpp:30-31, 47-51, 788-795` | `ConfigureMiniRtcDesktopVideo()` 固定设置 `MaintainResolution`。这导致 `UsesBoundedVideoQueue()` 恒返回 `false`（关闭有界视频队列）、`allow_spatial_downgrade` 恒为 `false`。在 2–5 Mbps 弱网下，编码器仍死扛原生高分辨率 60 fps，极易把码率撑爆，撞上 `kDesktopFrameAdmissionQueueMs = 80 ms` 或 `kDesktopPacerQueueLimitMs = 100 ms` 触发整帧丢弃（`pacer_rejected_frame_total++`），表现为主观一顿一卡。 |
| **R3** | **拥塞窗口反压（`CongestionWindowPushbackController`）被注释禁用** | `third_party/minirtc/src/qos/congestion_control.cpp:67-69, 339-342, 497-502, 516-528`<br>`third_party/minirtc/src/transport/ice_transport_controller.cpp:75` | `congestion_window_pushback_controller_` 构造为 `nullptr`，`congestion_window_size_` 恒为 `DataSize::PlusInfinity()`。遇到关键帧或画面突变超发时，发送码率不会按在途字节提前平滑压低（`0.95x`/`0.90x`），只能等 Pacer 队列堆到 80–100 ms 才触发帧级硬拒帧。 |
| **R4** | **冷启动起步保守与 ALR 退出爬坡慢** | `third_party/minirtc/src/qos/congestion_control.cpp:27-28`<br>`third_party/minirtc/src/qos/probe_controller.cc:67, 336`<br>`third_party/minirtc/src/qos/aimd_rate_control.cc:202-231` | 1）无论局域网 1 ms 还是公网 60 ms，只要非 Relay 均按 `kDirectStartingRate = 2.5 Mbps` 起步；<br>2）桌面静止期间发包极少触发 ALR（`in_alr = true`），`AimdRateControl` 在 `send_side_ && in_alr_ && no_bitrate_increase_in_alr_` 下禁止常规涨码率，只能靠 `ProbeController` 每 `5 s`（Relay `8 s`）发一次探测；<br>3）静止后突然滚动退出 ALR 时，如果之前曾发生过拥塞使 `link_capacity_` 已有估计，AIMD 只走较慢的加性增长（`AdditiveRateIncrease`），导致恢复耗时较长。 |
| **R5** | **网页端 `DataChannelTransport` 完全缺乏自适应码率** | `third_party/minirtc/src/transport/datachannel_transport.cpp:475-521` | 网页端使用 libdatachannel SCTP/RTP Track，**内部没有 `CongestionControl` 也没有 `PacedSender`**。当网页选「自动」发 `30 Mbps` 时，`ReconfigureVideo()` 将 `config.init_bitrate = config.max_bitrate = 30'000'000` 固定写入编码器，弱网必定打爆缓冲；同时每次调码都要销毁并重建编码器 + `ForceIdr()`，无法做高频连续码率微调。 |

---

## 3. 目标总体架构

### 3.1 目标架构图

```mermaid
flowchart TD
    Ctrl["控制端选择画质 (Qt / Linux / Web viewer.js)"] -->|"automatic 或 fixed + cap_bps + fps + color"| Proto["proto MediaMessage v5: adaptation_request / viewer_stats"]
    Proto --> Session["被控端 StreamSession / HostSession / MiniRtcCall"]

    Session -->|"原生对等端 (IceTransportController)"| NativePath["原生低延迟自适应单环"]
    Session -->|"浏览器对等端 (DataChannelTransport)"| WebPath["网页无重启自适应环"]

    subgraph NativePath["原生端: GCC + Bounded Pacer + Adaptation 协同"]
        N1["分级冷启动 (LAN 8M / Direct 2.5M / Relay 1.5M) + 快速探测"] --> N2["ALR 退出短脉冲复探 (300ms 内拉回已验证带宽)"]
        N2 --> N3["在途窗口反压 + 有界 Pacer (50ms) + 12%-15% 编码余量"]
        N3 --> N4["自动档动态/静态画面协同 (高动态保流畅 / 静止补锐利)"]
    end

    subgraph WebPath["网页端: WebBitrateController + 热调码率"]
        W1["viewer.js getStats 遥测 (300ms 周期上报 rx_bps / 丢包 / jitter / 冻帧)"] --> W2["WebBitrateController 状态机 (快降慢升 + 静止记忆)"]
        W2 --> W3["DataChannelTransport::SetLiveVideoTargetBitrate 热调编码器 (免重建 / 免 IDR)"]
    end

    NativePath --> Diag["统一诊断指标 (MiniRtcNetTrafficStats -> StreamStatistics -> CSV)"]
    WebPath --> Diag
```

### 3.2 「自动档」与「手动固定档」行为边界

| 行为维度 | 自动档（`mode = automatic`） | 手动档（`original 30M` / `ultra 14M` / `high 8M` / `custom`） |
| --- | --- | --- |
| **用户上限 `cap_bps`** | 最高不超过 `30 Mbps`（尊重系统能力上限与用户期望帧率） | 严格遵守用户选定的 `30 / 14 / 8 / custom Mbps` |
| **冷启动与探针（原生端）** | 启用局域网 `8 Mbps` 快起步、`80 ms` 快速探测、ALR 退出短脉冲复探 | 使用稳健探测，不超过用户设定 `cap_bps` |
| **排队上限与反压（原生端）** | 开启在途窗口反压 + 有界视频队列，桌面 Pacer 拒绝阈值 `50 ms`（硬上限 `60 ms`） | 保持现有稳定行为，允许在不超时前提下尽量压满目标画质 |
| **编码器 headroom 预留** | 为关键帧/突发帧预留 `12%–15%` 运输预算余量，降低排队抖动 | 仅扣除真实音频、数据与 FEC/RTX 开销 |
| **降级策略（DegradationPreference）** | 使用自适应协同（高动态吃紧先保流畅度/可短暂降分辨率，静止立即拉回原生分辨率） | 默认保持 `MaintainResolution`（尊重用户“宁降帧不降清晰度”偏好） |
| **网页端策略** | 启用 `getStats` 300ms 上报 + `WebBitrateController` 热调 `SetTargetBitrate` | 锁定 `cap_bps`（或按需保守启动后迅速锁定），不做被动分辨率/目标降档 |

---

## 4. 模块一 —— 媒体协议与 C ABI 扩展

### 4.1 协议扩展设计（`proto/include/p2premote/media_settings.h` & `proto/input_protocol.cpp`）

保持 `media_version = 5` 与 `control-v3` 可靠 DataChannel 复用不变，避免对旧版直接断兼容。

#### (1) 新增枚举与结构体（`media_settings.h`）

```cpp
enum class BitrateControlMode : std::uint8_t {
    fixed = 0,     // 固定上限模式（原画 / 超清 / 高清 / 自定义）
    automatic = 1, // 智能自动适配模式
};

struct MediaAdaptationSettings {
    BitrateControlMode mode{BitrateControlMode::automatic};
    std::uint8_t flags{};       // bit0: prefer_smooth_motion(1)
    std::uint16_t reserved{};
    std::uint32_t max_bitrate_bps{max_quality_bitrate}; // 最大允许天花板
    bool operator==(const MediaAdaptationSettings&) const = default;
};

struct ViewerTransportStats {
    std::uint32_t sequence{};
    std::uint32_t receive_bps{};        // 最近采样窗口实际接收视频码率 (bps)
    std::uint16_t loss_permille{};      // 丢包率千分比 [0, 1000]
    std::uint16_t jitter_buffer_ms{};   // receiver jitterBufferDelay 增量均值 (ms)
    std::uint8_t decoded_fps{};         // 近期解码帧率
    std::uint8_t freeze_delta{};        // 本周期新增冻帧次数
    std::uint16_t rtt_ms{};             // 选中候选对当前 RTT (ms)，65535 表示无效
};
```

#### (2) 线缆格式扩展（`input_protocol.cpp`）

在保留现有 `MediaKind::capabilities = 1`、`request = 2`、`reply = 3` 的前提下，扩展 3 个增量消息（全部小端序）：

| `MediaKind` 值 | 长度 | 布局说明（byte 0 为 `media_version = 5`，byte 1 为 `kind`） | 方向 |
| --- | --- | --- | --- |
| `adaptation_request = 4` | 16 B | `[0]=5, [1]=4, [2]=mode, [3]=flags, [4..7]=sequence(u32), [8..11]=max_bitrate_bps(u32), [12..15]=reserved(u32)` | Viewer → Host |
| `adaptation_reply = 5` | 16 B | `[0]=5, [1]=5, [2]=mode, [3]=flags, [4..7]=sequence(u32), [8..11]=applied_cap_bps(u32, 0=拒绝), [12..15]=reserved(u32)` | Host → Viewer |
| `viewer_stats = 6` | 20 B | `[0]=5, [1]=6, [2..3]=loss_permille(u16), [4..7]=sequence(u32), [8..11]=receive_bps(u32), [12..13]=jitter_buffer_ms(u16), [14]=decoded_fps(u8), [15]=freeze_delta(u8), [16..17]=rtt_ms(u16), [18..19]=reserved(u16)` | Web Viewer → Host |

**新旧版本互通保障**：
- 旧版被控端收到 `kind = 4` 时，`DecodeMediaMessage`（`proto/input_protocol.cpp:161`）会返回 `std::nullopt`，外层 `MiniRtcCall::Data` 将其传给 `DecodeInput` 也因 `version(5) != input_version(3)` 安全忽略；
- **新主控端发出双保底请求**：每次变更设置同时发送标准 `MediaSettingsRequest(kind=2)` 与增量 `MediaAdaptationRequest(kind=4)`（或仅在主控发送 `request(2)` 后紧跟 `adaptation_request(4)`）。若对端不支持 `kind=4`，仍能通过 `kind=2` 正常协商分辨率、帧率、色彩与 30M 上限，完全兼容 0.7.0 及更早版本。

### 4.2 核心 C ABI 与双端应用层对接

1. **C ABI 扩展（`core/include/p2premote/core_api.h`）**：
   - 将 `P2P_CORE_ABI_VERSION` 由 `11u` 递增至 `12u`（若仅在阶段一先内部对齐可同步评估，最终对外发布与 `core_api_test` 保持一致）。
   - 新增枚举 `p2p_bitrate_mode { P2P_BITRATE_FIXED = 0, P2P_BITRATE_AUTO = 1 }`。
   - 新增函数：
     ```c
     P2P_CORE_API int32_t p2p_stream_set_media_v2(
         p2p_stream* stream, uint32_t bitrate_mode, uint32_t bitrate_bps,
         uint32_t fps, uint32_t color);
     ```
   - 保留 `p2p_stream_set_media(...)` 作为向后兼容包装：内部转发给 `p2p_stream_set_media_v2(..., P2P_BITRATE_FIXED, ...)`，确保现有旧调用方/测试继续通过。
   - 更新 `p2p_stream_media_state_v1` 或新增 `p2p_stream_diagnostics_v1` 读取扩展遥测（见第 7 章）。
2. **Qt 客户端适配**：
   - `viewer/qt/remote_window.cpp` 中 `RemoteSessionTab::pushMediaSettings()`（`remote_window.cpp:796-798`）改调 `p2p_stream_set_media_v2`，当 `bitrate_mode_ == VideoBitrateMode::automatic` 时传入 `P2P_BITRATE_AUTO` 与上限 `30'000'000`。
   - `viewer/qt/app_settings.cpp` 中保留 `videoBitrateMbps()` 给固定上限显示使用，确保标签文案和持久化配置兼容已有 `stream/defaultBitrateMode` 键值。
3. **Windows / Linux Core & Host 适配**：
   - Windows：`core/src/core_stream_api.cpp`、`core/src/stream_session.cpp`、`core/src/minirtc_call.*`。
   - Linux：`viewer/linux/stream.cpp`、`viewer/linux/viewer_session.cpp`、`host/linux/host_session.cpp`。
   - 当被控端收到 `MediaAdaptationRequest` 时，保存当前 `BitrateControlMode`，下发至 MiniRTC `UpdateVideoBitrateMode`（下文第 5/6 章）。

---

## 5. 模块二 —— 原生端 MiniRTC 快速适配与低延迟改造

本模块核心思想：**不改动上层 Qt 菜单结构，只在 MiniRTC `IceTransportController` + `CongestionControl` + `ProbeController` + `VideoAdaptationPolicy` 内部完成调优。**

新增 MiniRTC 内部运行模式接口（仅在内部 `PeerConnection` / `MiniRtcCall` 间调用，并导出 `UpdateVideoBitrateMode(PeerPtr*, const char* remote_id, size_t remote_id_size, bool automatic, int max_bitrate_bps)` 到 `managed_dll.cpp` 供 `core` 使用）：

### 5.1 分级冷启动与快速探测（`CongestionControl` + `ProbeController`）

**现有痛点**：`CongestionControl` 固定以 `kDirectStartingRate = 2.5 Mbps` 起步（仅 Relay 降到 `1.5 Mbps`），且局域网首轮 RTT 极低（1–3 ms）时也从 `2.5 Mbps` 慢慢向上探。

**改造策略**：
1. **首轮 RTT 分级起步**：
   - `CongestionControl::OnTransportPacketsFeedback()` 在拿到最初 1–2 个有效 `feedback_min_rtt` 样本后，若当前仍处于 `relay_path_ == false` 且 `min_rtt <= 8 ms`，且为 `automatic` 模式：
     - 视为 **局域网 / 超低延迟直连**，立即将 `starting_rate` / 初始目标抬升至 `8 Mbps`（不超过 `max_bitrate_`），并触发一组 `16 Mbps` + `30 Mbps` 的快速探测簇（探测持续时间缩短为 `40 ms`，避免局域网填充包造成首帧抖动）。
   - 若 `min_rtt > 8 ms` 且为公网 UDP/TCP 直连：
     - 保持 `2.5–3 Mbps` 安全起步（避免极窄上行 ADSL/热点首秒拥塞），但将 `ProbeControllerConfig` 在直连自动模式下的 `initial_probe_duration` 从 `100 ms` 调优至 **`60 ms`**、`repeated_initial_probing` 等待从 `1000 ms` 压缩至 **`400 ms`**（仅限冷启动前 `2.5 s` 且 `!overusing && loss < 2%`），使公网 10–30 Mbps 链路可在 **1 秒内** 完成两级指数探测收敛。
   - 若 `relay_path_ == true`（TURN 中转）：
     - 完整保留现有 `ProbeController::SetRelayPath(true)`（`1.5 Mbps` 起步、`2x/4x` 探针、`1.5x` 递进）防止击穿中转会话配额或引发首帧丢包。

### 5.2 退出 ALR 主动短脉冲复探（解决桌面静止后突然滚动发卡/发糊）

**现有痛点**：桌面静止几秒后进入 ALR，`SetEstimatedBitrate` 与 AIMD 在 ALR 中受限；或者静止期间遭遇短暂抖动将 BWE 压低后，突然开始快速滚动时只能缓慢线性加码。

**改造策略**：
1. **链路级历史健康带宽记忆**（放在 `CongestionControl` 内）：
   - 新增 `verified_link_capacity_` 与 `verified_capacity_time_`（分直连/中转维度保存，`SetRelayPath` 切换链路时立即清零，TTL 为 `60 s`）。
   - 每当连续 `1.0 s` 满足 **实际确认吞吐 `acked_bitrate >= 0.75 * target_rate` 且 `ProbeNetworkHealthy()`（未 overuse、丢包 < 2%、RTT 未突增）** 时，更新 `verified_link_capacity_`。
   - 一旦触发真实延迟过载或丢包退让，将 `verified_link_capacity_` 按 `min(verified_link_capacity_, new_target_rate * 1.1)` 同步下修，确保不拿陈旧过高的历史带宽去冲击变差后的网络。
2. **退出 ALR 立即短探针**：
   - 在 `CongestionControl::OnTransportPacketsFeedback()` 中检测 `previously_in_alr_ && !alr_start_time.has_value()` 时：
     - 若处于 `automatic` 模式、`ProbeNetworkHealthy()` 为真、且当前 BWE < `0.75 * min(verified_link_capacity_, max_bitrate_)`，且距离上次 ALR 退出探针 ≥ `1.5 s`：
     - **立即发起单次短脉冲探针**（`probe_duration = 25 ms`，目标 `min({verified_link_capacity_, max_bitrate_, current_bwe * 2.0})`），并在通过验证后直接通过 `ApplyProbeResult` 一次性恢复带宽。
   - 同时保留定期 ALR 探针作为背景兜底（直连 `5 s` -> 自动档优化为 `3.5 s`，中转维持 `8 s`）。

### 5.3 启用在途窗口反压与收紧桌面 Pacer 队列（控制高动态延迟核心）

**现有痛点**：`CongestionWindowPushbackController` 被置空，编码器瞬时超发直接灌进 Pacer；同时自动档未开启有界视频队列，`kDesktopFrameAdmissionQueueMs = 80 ms` / `kDesktopPacerQueueLimitMs = 100 ms` 偏大。

**改造策略**：
1. **恢复并适配桌面场景的 `CongestionWindowPushbackController`**：
   - 在 `CongestionControl` 中实例化 `congestion_window_pushback_controller_`，启用 `set_add_pacing(true)`，并在 `OnProcessInterval` 与 `OnTransportPacketsFeedback` 中实时喂入 `outstanding_data` 与 `paced_sender_->ExpectedQueueBytes()`。
   - **动态窗口大小 `current_data_window_`**（`IceTransportController` 或 `CongestionControl` 根据 RTT 与当前 BWE 计算）：
     $$\text{window\_bytes} = \max\Big(\frac{\text{BWE}_{\text{bps}} \times \max(\text{rtt}_{\text{ms}}, 25)}{8000} \times 1.6,\ 2 \times \text{max\_frame\_budget\_bytes}\Big)$$
     保留关键帧瞬时 `2 帧` 容忍度（避免 4K 首帧被误伤截断），仅在连续在途 + Pacer 积压超过 1.6 倍链路 BDP 时平滑压低编码目标（`0.95x` / `0.90x`）。
2. **自动档视频预算 Headroom 预留（解决编码突发撞 Pacer）**：
   - 在 `IceTransportController::UpdateFecProtection()` 计算分流给编码器的 `share` 时（`ice_transport_controller.cpp:3887-3925`）：
     - 若处于 `automatic` 模式，在扣除 Audio/Data/RTX/FEC 之后，**额外预留 `12%`（若近期存在 Pacer 拒帧或高编码波动，放宽至 `15%`）作为编码器突发缓冲余量**，仅将 `0.85–0.88 * share` 下发给 `codec->SetTargetBitrate()`；同时 `PacedSender` 的发包速率仍由全额 GCC 预算 × `2.5` 驱动，保证队列永远处于“微欠载、快排空”状态。
3. **自动档开启有界视频队列与收紧 Pacer 阈值**：
   - 自动档在视频参数配置上向 MiniRTC 传入 **`VideoDegradationPreference::Balanced`**（仅限于传输层有界队列和自适应阶梯，`Capture` 源分辨率和客户端上屏缩放协议保持不变）；固定手动档继续维持 `MaintainResolution`。
   - 依据模式区分队列门控：
     - **自动档**：`kAutoDesktopFrameAdmissionQueueMs = 50 ms`、`kAutoDesktopPacerQueueLimitMs = 60 ms`（让画面排空更快、拖拽延迟显著更低；配合 `12–15%` 编码余量，稳态下反而极少触达拒帧线）。
     - **固定档**：维持原有 `80 ms / 100 ms`。

### 5.4 高动态保流畅、静止保清晰（自动档弹性空间/帧率协同）

**现有代码基础**：`IceTransportController` 与 `VideoAdaptationPolicy`（`third_party/minirtc/src/media/resolution_adapter/video_adaptation_policy.h`）已经实现了完整的 `Balanced` 状态机、静态内容识别（`freeze_resolution`）、以及帧健康降级/探测升档逻辑。当前唯一阻断它发挥作用的，是应用层写死了 `MaintainResolution`。

**优化调整**（`video_adaptation_policy.h` & `ice_transport_controller.cpp`）：
- 将 `VideoAdaptationPolicy::MinimumFrameRate(..., balanced=true)` 由固定 `30` 允许配合目标帧率自适应：若连续 `1.5 s`（当前 `kFrameHealthSustainMs = 1500 ms`）发生 `Pacer 拒帧 > 5%` 或编码速率不足导致掉帧且 BWE 低于对应分辨率清晰阈值（例如 1080p/1440p 高动态时 BWE < 3.5 Mbps），先降一档分辨率保 30–60 fps 流畅操作；
- 缩短 `kStaticContentEnterHoldMs`（`1000 ms` -> `450 ms`）以及高清晰恢复探测冷却（快速静止恢复：`kBandwidthResolutionCooldownMs` 对静止后无拥塞回升缩短至 `800 ms` 试探切回原生尺寸）。
- 切回原分辨率瞬间如遇到帧率恢复验证窗口，配合主动发送一帧低 QP 补帧，让静止文字在 **≤ 500 ms** 内恢复锐利。

```mermaid
stateDiagram-v2
    [*] --> HighFluencyNative: "初始建连 (原生尺寸 60fps / 自动档)"
    HighFluencyNative --> StaticSharpHold: "画面静止 & 网络健康 >= 450ms (冻结清晰度)"
    HighFluencyNative --> DynamicDownscaled: "高动态且 (BWE低估持续1.5s 或 排队拒帧>=5%)"
    StaticSharpHold --> HighFluencyNative: "发生滚屏/拖拽退出静止状态 (触发短脉冲复探)"
    DynamicDownscaled --> StaticSharpHold: "停止高动态操作 >= 450ms & 队列已排空 -> 快速恢复原生"
    DynamicDownscaled --> HighFluencyNative: "带宽回升且帧健康稳定 >= 1.5s"
```

### 5.5 数据通道/文件传输并发防抢占（`IceTransportController::UpdateFecProtection`）

**现有问题**：`ice_transport_controller.cpp:3885-3886` 目前粗暴写死 `const int64_t other = int64_t(audio) * 64000 + (data ? target_bitrate_ / 10 : 0);`——无论数据通道是否在传文件，只扣固定 `10%`；一旦传大文件跑满数据通道，视频和文件互相争抢，反而引起控制延迟飙升；而闲置只传鼠标心跳时又平白扣掉 10%。

**改造策略**：
- 统计所有活跃 `StreamType::kData` 的近期发送速率（`data_bitrate_ewma`，类似现有的 `rtx_bitrate_ewma` 写法，上升立即跟踪、下降按 `0.8x` 平滑释放）；
- 对视频预算扣减：`actual_data_reserve = clamp(data_bitrate_ewma, 32 kbps, target_bitrate_ * 0.30)`；仅当真正在传文件时准确让出不超过 30% 的实测份额，平时只保留 32 kbps 供键鼠/控制指令，且控制流 `SendData` 优先级永远高于大块文件流。

---

## 6. 模块三 —— 网页端 `DataChannelTransport` 无重启自适应码率

网页端受限于浏览器对端使用的是 `DataChannelTransport`（libdatachannel），没有 MiniRTC 自研的 GCC 和 Pacer。为此设计 **轻量闭环调码方案**，彻底去掉“固定 30M 盲发”与“改码率重启编码器”。

### 6.1 `DataChannelTransport` 热调编码目标码率

**文件**：`third_party/minirtc/src/transport/datachannel_transport.{h,cpp}`

- 新增方法 `int SetLiveVideoTargetBitrate(int target_bitrate_bps)`（以及 `UpdateVideoBitrateMode(bool automatic, int max_bitrate_bps)`）：
  - 在 `task_queue_encode_` 串行队列上直接对每个活跃视频流的 `codec->SetTargetBitrate(target_bitrate_bps)`（与 `IceTransportController::ApplyVideoBitrateUpdateOnEncodeQueue` 同款无锁/合并滞后更新模式）；
  - **不再调用 `ReconfigureVideo()` 重建 `MediaCodec` 和强插 IDR 关键帧**，使编码器在 100–200 ms 粒度内平滑降/升码率而不闪烁；
  - 仅在用户主动切换 **帧率（30/60）** 或 **手动重设硬上限区间需要改初始化参数** 时，才允许走 `ReconfigureVideo()`。
- 更新初始码率策略（不再使用 `init_bitrate = 30 Mbps`）：
  - 自动档冷启动阶段，根据选路状态给保守且合理的初始值：
    - 本地/同网段（Host ICE 候选）：`init_bitrate = 10 Mbps`
    - 公网直连（Srflx/Prflx NAT）：`init_bitrate = 4 Mbps`
    - TURN 中转（Relay）：`init_bitrate = 2 Mbps`
  - 若尚未拿到选中候选类型，默认 `4 Mbps` 起步。

### 6.2 浏览器端 `viewer.js` 收端遥测上行

**文件**：`signaling/cmd/minirtcsignal/web/viewer.js`

1. 在质量配置面板与协议层区分 `automatic` 与 `original`：
   - 当用户选择「自动」时，既发送兼容性 `MediaSettingsRequest`（cap 30M），又发送 `MediaAdaptationRequest(mode = 1, max_bitrate_bps = 30'000'000)`，提示被控端进入网页端动态调码模式。
2. 增量收端状态采集与上报：
   - 仅当当前模式为 `automatic` 且 `session.control.readyState === "open"` 时，每 **`300 ms`** 调用一次 `session.peer.getStats()`；
   - 从 `inbound-rtp (kind === "video")` 与 `candidate-pair (state === "succeeded")` 提取增量变化（而非直接传累计均值）：
     - `receive_bps` = `ΔbytesReceived * 8 / Δt`
     - `loss_permille` = `(ΔpacketsLost / max(1, ΔpacketsReceived + ΔpacketsLost)) * 1000`
     - `jitter_buffer_ms` = `ΔjitterBufferDelay * 1000 / max(1, ΔjitterBufferEmittedCount)`
     - `decoded_fps` = `round(ΔframesDecoded / Δt)` 或 `framesPerSecond`
     - `freeze_delta` = `freezeCount - lastFreezeCount`
     - `rtt_ms` = `currentRoundTripTime * 1000`
   - 打包为 **20 字节** `MediaKind::viewer_stats(6)` 消息经 `session.control` 发回被控端。
   - **兼容策略**：对不支持该消息的旧被控端，因为 `DecodeMediaMessage` 会静默丢弃未知 `kind`，可安全发送；更稳妥的做法是收到被控端回复 `adaptation_reply(5)` 后再开启 300ms 上报循环（零多余流量）。

### 6.3 被控端 `WebBitrateController` 状态机

**新增模块**：`third_party/minirtc/src/transport/web_bitrate_controller.{h,cpp}`（纯 C++20 无 IO 状态机，便于独立单元测试）

由 `DataChannelTransport` 或宿主层在收到 `ViewerTransportStats`（及无遥测定时器 tick）时驱动状态机计算 `next_target_bps`：

| 状态转换条件 | 触发动作 | 参数约束 |
| --- | --- | --- |
| **拥塞快降（Fast Decrease）** | 出现以下任一条件：<br>• `loss_permille >= 20`（≥2% 丢包）<br>• `jitter_buffer_ms > baseline_jitter_ms + 35` 且呈现连续 2 个样本上升<br>• `freeze_delta > 0`<br>• `rtt_ms > baseline_rtt_ms * 1.8 + 40` | 目标码率立即乘性下调 `0.75x`（严重丢包 ≥5% 或冻帧时 `0.65x`）；冷却时间 **`300 ms`**；下限 **`800 kbps`**。 |
| **健康探测/爬坡（Probe Increase）** | 未发生拥塞，连续 2 个采样周期（`600 ms`）满足：<br>• `loss_permille < 5` 且 `freeze_delta == 0`<br>• `jitter_buffer_ms <= baseline_jitter_ms + 15`<br>• **确有真实码率需求**：`receive_bps >= 0.70 * current_target_bps`（不在低流量静止状态） | 若处于冷启动或恢复期（当前低于最近 `verified_good_bps`）：每次 **`1.25x`**（最小步长 `+800 kbps`）；<br>若已高于历史值向外试探上限：每次 **`1.15x`**（最大不超过 `max_bitrate_bps`）；间隔 **`600 ms`**。 |
| **静止记忆（ALR Hold）** | 无丢包/抖动/冻帧异常，但 `receive_bps < 0.30 * current_target_bps` | **保持当前 `current_target_bps` 不降低**，等待下次滚动或切屏立即全速输出；仅重置 `baseline_rtt/jitter`。 |
| **遥测超时保护（Stale Fallback）** | 超过 `2000 ms` 未收到 `viewer_stats` | 将目标码率阶梯回退至当前路径安全基线（LAN 8M / Direct 3M / Relay 1.5M），防止黑盒盲发。 |

---

## 7. 模块四 —— 可观测性与诊断埋点

在调参和灰度验证阶段，必须能直接看到每一秒的拥塞决策全貌：

1. **传输层统计扩展（`third_party/minirtc/src/api/minirtc.h` & `IceTransportController` / `DataChannelTransport`）**：
   - 在 `MiniRtcNetTrafficStats`（或独立兼容结构）补充下列字段（初始化清零，`unknown` 为 `-1`）：
     - `uint32_t bwe_bps`：GCC 估计传输总带宽
     - `uint32_t acked_bps`：近期已确认接收吞吐
     - `uint32_t target_video_bps`：实际下发给视频编码器的目标码率
     - `uint32_t fec_bps` / `uint32_t rtx_bps`：冗余与重传占用
     - `uint32_t pacer_rejected_frames`：Pacer 满队累计拒帧数
     - `uint16_t encode_width` / `uint16_t encode_height` / `uint8_t encode_fps` / `uint8_t in_alr` / `uint8_t bitrate_mode` / `uint8_t adapt_reason`
2. **Core 层统计与 CSV 导出扩展（`core/src/minirtc_call.cpp`、`core/include/p2premote/stream_session.h`、`core/src/stream_session.cpp`、`core/include/p2premote/core_api.h`）**：
   - 更新 `StreamSession::ExportCsv()`（`core/src/stream_session.cpp:1840-1873`）与 `LatencyTrace` 埋点，在逐秒样本 CSV 表头追加上述诊断列。
   - **不干扰前端精简 UI**：Qt 默认状态栏与浮层文案维持现有简洁显示（仅在诊断日志/CSV、`connection-status` 插件扩展字段或 `ai-agent` 只读诊断快照中可见）。

---

## 8. 分阶段实施计划与文件变更清单

### Phase 1：可观测性与协议区分自动档（基建阶段，零风险）

**目标**：建立压测基线并让全链路识别 `automatic` vs `fixed`。

| 文件路径 | 改动内容 |
| --- | --- |
| `proto/include/p2premote/media_settings.h` | 新增 `BitrateControlMode`、`MediaAdaptationSettings`、`ViewerTransportStats` |
| `proto/input_protocol.cpp` | `EncodeMediaMessage`/`DecodeMediaMessage` 支持 `kind = 4, 5, 6`（保持旧 `kind 1..3` 不变） |
| `proto/input_protocol_test.cpp` | 增加 `adaptation_request/reply` 与 `viewer_stats` 编解码与边界单测 |
| `core/include/p2premote/core_api.h` | 增加 `p2p_bitrate_mode` 与 `p2p_stream_set_media_v2` 声明，保持 `p2p_stream_set_media` 兼容 |
| `core/src/core_stream_api.cpp`、`core/src/stream_session.cpp`、`core/include/p2premote/stream_session.h` | 透传 `BitrateControlMode`，扩展 `StreamStatistics` 与 `ExportCsv()` 诊断字段 |
| `viewer/qt/remote_window.cpp`、`viewer/linux/stream.cpp`、`viewer/linux/viewer_session.cpp`、`host/linux/host_session.cpp` | 对接 `p2p_stream_set_media_v2` 与 `MediaAdaptationRequest` |
| `signaling/cmd/minirtcsignal/web/viewer.js` | 自动档/原画档分离下发 `adaptation_request` |

### Phase 2：原生端 MiniRTC 单环调优（重点突破阶段）

**目标**：显著缩短原生端局域网/公网冷启动与复探耗时，解决高动态卡顿并保持静止锐利度。

| 文件路径 | 改动内容 |
| --- | --- |
| `third_party/minirtc/src/api/minirtc.h`、`managed_dll.cpp`、`src/rtc/minirtc_inner.cpp`、`src/pc/*` | 内部导出 `UpdateVideoBitrateMode(bool automatic, int max_bitrate_bps)` 与扩展 `MiniRtcNetTrafficStats` 诊断字段 |
| `third_party/minirtc/src/qos/congestion_control.{h,cpp}` | 分级起步（LAN RTT ≤ 8ms 升至 8M）、历史已验证容量记忆、退出 ALR 短脉冲探针触发、实例化 `CongestionWindowPushbackController` |
| `third_party/minirtc/src/qos/probe_controller.{h,cc}` | 优化自动档初始探测时长与连续探测间隙（`SetRelayPath` 仍保留 TURN 保守参数） |
| `third_party/minirtc/src/qos/congestion_window_pushback_controller.cc` | 完善针对桌面高突发关键帧的窗口反压平滑 |
| `third_party/minirtc/src/transport/ice_transport_controller.{h,cpp}` | 自动档激活 `Balanced` 有界视频队列、`50ms/60ms` 桌面 Pacer 门控、12–15% 编码 headroom、`data_bitrate_ewma` 动态扣减 |
| `third_party/minirtc/src/media/resolution_adapter/video_adaptation_policy.h` | 调优静止入/出时间阈值与高动态/静止切回原生尺寸冷却 |
| `core/src/minirtc_call.{h,cpp}` | 将协商好的 `BitrateControlMode` 下发至 MiniRTC，消费并上报新诊断指标 |

### Phase 3：网页端无重启自适应码率

**目标**：浏览器接入弱网及高动态场景不再打爆缓冲或频繁重置编码器。

| 文件路径 | 改动内容 |
| --- | --- |
| `third_party/minirtc/src/transport/web_bitrate_controller.{h,cpp}` | **新增** 浏览器侧基于反馈的 `WebBitrateController` 状态机 |
| `third_party/minirtc/src/transport/datachannel_transport.{h,cpp}` | 新增 `SetLiveVideoTargetBitrate()`（仅 `SetTargetBitrate`，不重建编码器），取消 30M 盲初始化，接入 `WebBitrateController` |
| `host/linux/host_session.cpp`、`core/src/stream_session.cpp` | 收到 `ViewerTransportStats` 后喂给被控端 `MiniRtcCall` → `DataChannelTransport` |
| `signaling/cmd/minirtcsignal/web/viewer.js` | 自动档每 300ms 采集 `getStats()` 计算增量并发送 `viewer_stats(6)` |

### Phase 4：全量集成验证、Windows/Linux 打包与服务升级

**目标**：在有线局域网、限速公网模拟（`TestLossRelay.ps1`）、TURN 中转实测达标后发布验证。

- **MiniRTC 重构命令**：
  - Windows：`third_party/minirtc/Build-Windows.ps1 -OutputDirectory out/minirtc -DependenciesDirectory out/minirtc-deps`
  - Linux：`bash third_party/minirtc/Build-Linux.sh`
- **主项目构建与测试**：
  - Windows：`cmake --preset windows-x64-qt` & `cmake --build --preset windows-x64-qt-release --parallel`
  - Linux：`cmake --preset linux-x64` & `cmake --build --preset linux-x64 --parallel`

---

## 9. 测试矩阵与量化验收方案

### 9.1 自动化单元测试

| 测试目标 | 覆盖内容 | 执行命令（按预设） |
| --- | --- | --- |
| `input_protocol_test` | `adaptation_request(4)`、`adaptation_reply(5)`、`viewer_stats(6)` 序列化/截断/越界/兼容拒绝用例 | `ctest --preset windows-x64-qt-release -R input_protocol_test` |
| `video_adaptation_policy_test`（新增/扩展） | 高动态降级判断、静止 `450ms` 冻结与原生分辨率回切冷却测试 | `ctest --preset windows-x64-qt-release -R video_adaptation` |
| `web_bitrate_controller_test`（新增） | LAN/Direct/Relay 初始档位、丢包/抖动/冻帧快降、健康 1.25x 探升、ALR 静止保持、2s 超时降档 | `ctest --preset windows-x64-qt-release -R web_bitrate_controller` |
| `media_settings_test` | 新旧 `MediaMessage` 交互兼容性、Qt & Core `BitrateControlMode` 切换 | `ctest --preset windows-x64-qt-release -R media_settings_test` |
| `direct_signal_test` & `core_api_test` | 核心 ABI 与通道回归 | `ctest --preset windows-x64-qt-release -R "direct_signal_test|core_api_test"` |

### 9.2 端到端实测与弱网回归探针（需 Windows + D3D11 GPU）

利用仓库已有探针 `idle_scroll_test`、`continuous_scroll_test`、`static_repeat_video_test`、`lan_video_test` 以及限速丢包中继工具 `tools/minirtc_probe/TestLossRelay.ps1`，执行以下 **5 组标准场景对比（改动前 vs 改动后）**，并对比导出的 `stream.csv`：

| 场景编号 | 场景名称与构造方法 | 核心验收指标与门槛 |
| --- | --- | --- |
| **S1** | **局域网高动态滚动冷启动**<br>`lan_video_test` + 持续滚动文字/图像桌面 5 s | `0.6 s` 内 `bwe_bps` ≥ 可用带宽 80%（或 ≥ 24 Mbps），`pacer_queue_ms` P95 ≤ 25 ms，无首秒糊顿 |
| **S2** | **公网限速阶跃骤降与恢复**<br>`TestLossRelay.ps1`：`20 Mbps (5s) -> 4 Mbps (6s) -> 20 Mbps (6s)` 持续滚动 | 20M→4M `≤ 500 ms` 完成回落且 `pacer_rejected_frames` 归零；4M→20M `≤ 1.5 s` 回到 ≥ 16 Mbps |
| **S3** | **静止 10 秒后突然高动态**<br>静止桌面维持 10 s（确认 `in_alr == 1`）后立即连续滚动/拖动窗口 3 s | 退出 ALR 后 `≤ 300 ms` 码率脉冲恢复至最近已验证带宽；停止滚动 `≤ 500 ms` 文字恢复原生锐利 |
| **S4** | **并发文件传输抢占保护**<br>在 `12 Mbps` 限速链路上同时通过 `file-transfer` 传输 200 MB 文件 + 操作桌面 | 输入操作与滚动不出现明显卡顿，`pacer_queue_ms` P95 ≤ 50 ms，视频预算保留 ≥ 70% 链路余量 |
| **S5** | **浏览器网页端 5M 限速与局域网直连**<br>Chrome 打开网页控制端，分别直连与通过 5 Mbps 限速代理测试滚动与静止 | 自动档不再以 30M 盲发；调码期间无 `codec->ForceIdr()` 导致的卡顿闪黑；丢包率 < 2% |

---

## 10. 风险控制、兼容性与灰度回退机制

1. **硬件编码器动态调码兼容性风险**
   - **风险点**：不同显卡驱动（NVENC / Intel Quick Sync / AMD AMF / Linux VA-API / OpenH264）对高频调用 `codec->SetTargetBitrate()` 响应速度与稳定性存在差异，过于频繁调用可能引起个别驱动码率抖动甚至掉帧。
   - **对策**：在 `IceTransportController::UpdateVideoBitrateAllocation` 与 `DataChannelTransport::SetLiveVideoTargetBitrate` 统一增加 **变化防抖门槛**：变化幅度 `< 5%`（降速超限除外）且距上次下发不足 `100 ms` 时合并延后；拥塞快降（下降 `≥ 15%`）允许立即穿透防抖生效。
2. **临时降分辨率导致的画面闪烁风险**
   - **风险点**：频繁在原生尺寸与降一档分辨率之间震荡，会导致连续触发 IDR 关键帧请求和视觉跳变。
   - **对策**：利用 `VideoAdaptationPolicy` 的迟滞阈值——降级后至少观察或维持流畅后再进入回切窗口，单次会话短周期内若连续两次回切失败自动拉长冷却周期（退避至 `3s -> 8s`），避免“锯齿式”切分辨率。
3. **环境变量/配置灰度开关（便于快速定位与 A/B 对比）**
   - 在 MiniRTC 调试/回退路径中预留环境开关（不对外暴露到 UI 设置，专供研发验证对照）：
     - `P2PREMOTE_AUTO_BW_LEGACY=1`：一键回退到改前行为（固定 `MaintainResolution` + 无推送反压 + 禁用 ALR 退出短探针），便于在同一台物理机与同一网络 profile 上 1:1 跑 `idle_scroll_test` / `TestLossRelay.ps1` 验证真实提升收益。
4. **双端 ABI 与运行时同步发布约束**
   - 改动涉及 `third_party/minirtc/` 时，Windows 与 Linux 构建需分别重新生成 `p2premote_minirtc.dll` / `libp2premote_minirtc.so`；本机测试与交付时务必通过 `p2premote_service.exe --upgrade` 同步更新系统服务运行时目录下的 DLL 与可执行文件。

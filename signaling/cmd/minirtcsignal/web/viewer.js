"use strict";

const workspace = document.querySelector("#workspace");
const desktop = document.querySelector("#desktop");
const desktopInput = document.querySelector("#desktop-input");
const form = document.querySelector("#connect");
const codeField = document.querySelector("#code");
const start = document.querySelector("#start");
const sessionTools = document.querySelector("#session-tools");
const toolbarControls = document.querySelector("#toolbar-controls");
const toolbarToggle = document.querySelector("#toolbar-toggle");
const controlCenter = document.querySelector("#control-center");
const qualityPanel = document.querySelector("#quality-panel");
const qualityControls = document.querySelector("#quality-controls");
const qualityMode = document.querySelector("#quality-mode");
const customQuality = document.querySelector("#custom-quality");
const customBitrate = document.querySelector("#custom-bitrate");
const customValue = document.querySelector("#custom-bitrate-value");
const frameRate = document.querySelector("#frame-rate");
const videoColor = document.querySelector("#video-color");
const qualityStatus = document.querySelector("#quality-status");
const fullscreen = document.querySelector("#fullscreen");
const disconnect = document.querySelector("#disconnect");
const network = document.querySelector("#network");
const status = document.querySelector("#status");
const serviceHosted = typeof lanAccessProof === "function";
const connectionApproval = document.querySelector('meta[name="p2premote-lan-approval"]')?.content === "trust";
if (connectionApproval) {
    codeField.required = false;
    codeField.hidden = true;
    for (const label of codeField.labels) label.hidden = true;
    start.textContent = "连接或接管";
} else if (serviceHosted) {
    codeField.minLength = 6;
    codeField.maxLength = 32;
}

const host = "host";
const viewer = "viewer-web";
const input = Object.freeze({
    move: 1, press: 2, release: 3, wheel: 4, keyDown: 5, keyUp: 6, reset: 7, heartbeat: 8,
});

// The desktop media protocol in proto/input_protocol.cpp uses little-endian fields.
const mediaVersion = 5;
const mediaKind = { capabilities: 1, request: 2, reply: 3 };
const maxDimension = 4096;
const maxPixels = 4096 * 2160;
const bitratePresets = { automatic: 30, original: 30, ultra: 14, high: 8 };
const defaultQuality = { mode: "automatic", mbps: 14, fps: 60, color: 1 };

// The native input protocol uses Windows set-1 scan codes.
const keys = {
    Escape: 0x01, Backspace: 0x0e, Tab: 0x0f, Enter: 0x1c, ControlLeft: 0x1d,
    ShiftLeft: 0x2a, Backslash: 0x2b, ShiftRight: 0x36, AltLeft: 0x38, Space: 0x39,
    CapsLock: 0x3a, F11: 0x57, F12: 0x58, ControlRight: 0x11d, AltRight: 0x138,
    Home: 0x147, ArrowUp: 0x148, PageUp: 0x149, ArrowLeft: 0x14b, ArrowRight: 0x14d,
    End: 0x14f, ArrowDown: 0x150, PageDown: 0x151, Insert: 0x152, Delete: 0x153,
    MetaLeft: 0x15b, MetaRight: 0x15c, Backquote: 0x29, Minus: 0x0c, Equal: 0x0d,
    BracketLeft: 0x1a, BracketRight: 0x1b, Semicolon: 0x27, Quote: 0x28,
    Comma: 0x33, Period: 0x34, Slash: 0x35,
};
for (const [row, first] of [["QWERTYUIOP", 0x10], ["ASDFGHJKL", 0x1e], ["ZXCVBNM", 0x2c]]) {
    [...row].forEach((key, offset) => { keys["Key" + key] = first + offset; });
}
for (let index = 0; index < 10; ++index) {
    keys["Digit" + ((index + 1) % 10)] = 0x02 + index;
    keys["F" + (index + 1)] = 0x3b + index;
}

let active;

function signal(session, type, fields = {}) {
    if (session.socket.readyState !== WebSocket.OPEN) return;
    session.socket.send(JSON.stringify({
        type, user_id: viewer, remote_user_id: host, transmission_id: host, ...fields,
    }));
}

function sendInput(kind, value = 0, x = 0, y = 0) {
    const session = active;
    const channel = session?.control;
    if (channel?.readyState !== "open") return;
    if (kind === input.move && channel.bufferedAmount > 4096) return;
    const packet = new DataView(new ArrayBuffer(20));
    packet.setUint8(0, 3);
    packet.setUint8(1, kind);
    packet.setUint16(2, value, true);
    packet.setUint16(4, x, true);
    packet.setUint16(6, y, true);
    packet.setUint32(8, ++session.sequence, true);
    packet.setBigUint64(12, BigInt(Math.floor(performance.now())), true);
    channel.send(packet.buffer);
}

function stop(session, reason) {
    if (!session || active !== session) return;
    sendInput(input.reset);
    session.clipboard?.close();
    active = undefined;
    clearTimeout(session.timeout);
    clearTimeout(session.mediaPending?.timer);
    clearInterval(session.heartbeat);
    clearInterval(session.stats);
    signal(session, "disconnect_peer");
    session.peer.close();
    session.socket.close();
    desktop.srcObject = null;
    desktop.hidden = true;
    desktopInput.hidden = true;
    desktopInput.value = "";
    sessionTools.hidden = true;
    setQualityPanelOpen(false);
    if (document.fullscreenElement === workspace) document.exitFullscreen().catch(() => {});
    form.hidden = false;
    start.disabled = false;
    status.textContent = reason;
}

function setToolbarExpanded(expanded) {
    const label = expanded ? "收起工具栏" : "展开工具栏";
    toolbarControls.hidden = !expanded;
    toolbarToggle.setAttribute("aria-expanded", String(expanded));
    toolbarToggle.setAttribute("aria-label", label);
    toolbarToggle.title = label;
    if (!expanded) setQualityPanelOpen(false);
}

function setQualityPanelOpen(open) {
    qualityPanel.hidden = !open;
    controlCenter.setAttribute("aria-expanded", String(open));
}

function sendMediaCapabilities(session) {
    const codecs = RTCRtpReceiver.getCapabilities("video")?.codecs ?? [];
    session.acceptsH264 = codecs.some(codec => codec.mimeType.toLowerCase() === "video/h264");
    const count = Number(session.acceptsH264);
    const packet = new DataView(new ArrayBuffer(8 + count * 10));
    packet.setUint8(0, mediaVersion);
    packet.setUint8(1, mediaKind.capabilities);
    packet.setUint8(2, count);
    if (count) {
        packet.setUint8(8, 1); // H.264 SDR 4:2:0
        packet.setUint8(9, 60);
        packet.setUint16(10, maxDimension, true);
        packet.setUint16(12, maxDimension, true);
        packet.setUint32(14, maxPixels, true);
    }
    session.control.send(packet.buffer);
}

function renderMediaSettings(session) {
    const desired = session.mediaPending?.desired ?? session.mediaApplied ?? defaultQuality;
    const supported = session.mediaFps ?? new Set();
    qualityControls.disabled = !supported.size || Boolean(session.mediaPending);
    qualityMode.value = desired.mode;
    frameRate.value = String(desired.fps);
    videoColor.value = String(desired.color);
    customBitrate.value = desired.mbps;
    customValue.value = desired.mbps + " Mbps";
    customQuality.hidden = desired.mode !== "custom";
    for (const option of frameRate.options) option.disabled = !supported.has(Number(option.value));
    videoColor.options[0].disabled = !supported.size;
}

function requestMediaSettings(session, desired) {
    if (session.control?.readyState !== "open" || session.mediaPending ||
        !session.mediaFps?.has(desired.fps) || desired.color !== 1) return;
    const bitrate = 1_000_000 * (desired.mode === "custom" ? desired.mbps : bitratePresets[desired.mode]);
    const sequence = ++session.mediaSequence;
    const packet = new DataView(new ArrayBuffer(12));
    packet.setUint8(0, mediaVersion);
    packet.setUint8(1, mediaKind.request);
    packet.setUint8(2, desired.fps);
    packet.setUint8(3, desired.color);
    packet.setUint32(4, sequence, true);
    packet.setUint32(8, bitrate, true);
    const timer = setTimeout(() => {
        if (active !== session || session.mediaPending?.sequence !== sequence) return;
        session.mediaPending = undefined;
        qualityStatus.textContent = "被控端未确认画质设置。";
        renderMediaSettings(session);
    }, 3500);
    session.mediaPending = { desired, bitrate, sequence, timer };
    qualityStatus.textContent = "正在应用…";
    renderMediaSettings(session);
    session.control.send(packet.buffer);
}

function receiveMediaSettings(session, buffer) {
    if (active !== session || !(buffer instanceof ArrayBuffer) || buffer.byteLength < 8) return;
    const packet = new DataView(buffer);
    if (packet.getUint8(0) !== mediaVersion) return;
    const kind = packet.getUint8(1);
    if (kind === mediaKind.capabilities) {
        const count = packet.getUint8(2);
        const width = packet.getUint16(4, true);
        const height = packet.getUint16(6, true);
        if (count > 8 || packet.getUint8(3) !== 0 || buffer.byteLength !== 8 + count * 10) return;
        const supported = new Set();
        if (session.acceptsH264 && width && height &&
            width <= maxDimension && height <= maxDimension && width * height <= maxPixels) {
            for (let offset = 8; offset < buffer.byteLength; offset += 10) {
                if (packet.getUint8(offset) !== 1 || width > packet.getUint16(offset + 2, true) ||
                    height > packet.getUint16(offset + 4, true) || width * height > packet.getUint32(offset + 6, true)) continue;
                const fps = packet.getUint8(offset + 1);
                if (fps >= 30) supported.add(30);
                if (fps >= 60) supported.add(60);
            }
        }
        session.mediaFps = supported;
        if (supported.size && !session.initialMediaRequested) {
            session.initialMediaRequested = true;
            requestMediaSettings(session, { ...defaultQuality, fps: supported.has(60) ? 60 : 30 });
        } else {
            renderMediaSettings(session);
        }
        return;
    }
    const pending = session.mediaPending;
    if (kind !== mediaKind.reply || buffer.byteLength !== 12 || !pending ||
        packet.getUint32(4, true) !== pending.sequence) return;
    const bitrate = packet.getUint32(8, true);
    if (packet.getUint8(2) !== pending.desired.fps || packet.getUint8(3) !== pending.desired.color ||
        (bitrate && bitrate !== pending.bitrate)) return;
    clearTimeout(pending.timer);
    session.mediaPending = undefined;
    if (bitrate) session.mediaApplied = pending.desired;
    qualityStatus.textContent = bitrate ? `${bitrate / 1_000_000} Mbps 上限 · ${pending.desired.fps} 帧` :
        "被控端未能应用画质设置。";
    renderMediaSettings(session);
}

function startDesktop(session) {
    if (active !== session || !desktop.hidden || session?.control?.readyState !== "open" || !desktop.videoWidth) return;
    clearTimeout(session.timeout);
    form.hidden = true;
    desktop.hidden = false;
    desktopInput.hidden = false;
    network.textContent = "已连接";
    setToolbarExpanded(true);
    renderMediaSettings(session);
    sessionTools.hidden = false;
    status.textContent = "";
}

async function refreshStats(session) {
    const stats = await session.peer.getStats();
    if (active !== session || desktop.hidden) return;
    const reports = [...stats.values()];
    const transport = reports.find(report => report.selectedCandidatePairId);
    const pair = stats.get(transport?.selectedCandidatePairId);
    const local = stats.get(pair?.localCandidateId);
    const remote = stats.get(pair?.remoteCandidateId);
    const video = reports.find(report => report.type === "inbound-rtp" && report.kind === "video");
    const directTypes = ["host", "prflx"];
    const direct = local?.protocol === "udp" && directTypes.includes(local.candidateType) &&
        directTypes.includes(remote?.candidateType);
    network.textContent = [
        direct ? "局域网直连" : "已连接",
        desktop.videoWidth + " × " + desktop.videoHeight,
        video?.framesPerSecond ? Math.round(video.framesPerSecond) + " fps" : "",
    ].filter(Boolean).join(" · ");
}

async function receiveSignal(session, message) {
    if (active !== session) return;
    switch (message.type) {
    case "challenge": {
        if (connectionApproval || !serviceHosted || !session.code || message.version !== 1) throw new Error("无效的局域网认证挑战。");
        const proof = lanAccessProof(session.code, message.nonce);
        session.code = "";
        session.hostProof = proof.host;
        session.socket.send(JSON.stringify({ type: "auth", nonce: proof.nonce, hmac: proof.viewer }));
        break;
    }
    case "browser_challenge":
        if (!connectionApproval || !session.browserIdentity || session.browserProofSent || session.waitingForApproval) {
            throw new Error("无效的浏览器认证挑战。");
        }
        signal(session, "browser_proof", { payload: session.browserIdentity.sign(message.payload) });
        session.browserProofSent = true;
        break;
    case "waiting":
        if (!connectionApproval || session.waitingForApproval || !/^\d{6}$/.test(message.payload)) {
            throw new Error("无效的局域网配对回复。");
        }
        session.waitingForApproval = true;
        status.textContent = message.takeover === true
            ? `请在被控端核对 ${message.payload} 并确认接管。`
            : `请在被控端核对 ${message.payload} 并确认连接。`;
        clearTimeout(session.timeout);
        session.timeout = setTimeout(() => stop(session, "等待被控端确认超时。"), 35000);
        break;
    case "accepted":
        if (!(connectionApproval ? session.waitingForApproval || session.browserProofSent
            : session.hostProof && message.hmac === session.hostProof) ||
            message.payload !== "control") {
            throw new Error("无法确认被控端授权。");
        }
        session.waitingForApproval = false;
        session.hostProof = "";
        status.textContent = "正在连接被控端…";
        clearTimeout(session.timeout);
        session.timeout = setTimeout(() => stop(session, "连接超时，请确认两台机器在同一局域网。"), 25000);
        signal(session, "join_transmission");
        break;
    case "error":
        throw new Error(message.payload === "被控码错误" ? "验证码无效。" : (message.payload || "被控端拒绝连接。"));
    case "login":
        if (message.status !== "success") throw new Error("验证码无效，或已有主控连接。");
        status.textContent = "正在连接被控端…";
        signal(session, "join_transmission");
        break;
    case "user_join_transmission":
        if (message.status !== "success") throw new Error("被控端尚未就绪。");
        break;
    case "offer":
        await session.peer.setRemoteDescription({ type: "offer", sdp: message.sdp });
        for (const candidate of session.remoteCandidates.splice(0)) {
            await session.peer.addIceCandidate(candidate);
        }
        await session.peer.setLocalDescription(await session.peer.createAnswer());
        signal(session, "answer", { sdp: session.peer.localDescription.sdp });
        break;
    case "new_candidate_mid": {
        const candidate = { candidate: message.candidate, sdpMid: message.mid, usernameFragment: message.ufrag };
        if (session.peer.remoteDescription) await session.peer.addIceCandidate(candidate);
        else session.remoteCandidates.push(candidate);
        break;
    }
    case "user_leave_transmission":
    case "ended":
        stop(session, message.payload || "被控端已结束会话。");
        break;
    }
}

form.addEventListener("submit", async event => {
    event.preventDefault();
    if (active || start.disabled) return;
    const code = codeField.value.trim();
    if (!connectionApproval && (serviceHosted ? code.length < 6 || code.length > 32 : !/^[0-9a-f]{64}$/i.test(code))) {
        status.textContent = serviceHosted ? "请输入客户端中的 6～32 位局域网验证码。" : "请输入测试服务生成的 64 位验证码。";
        return;
    }
    start.disabled = true;
    status.textContent = "正在验证连接…";
    const browserIdentity = connectionApproval ? await loadLanBrowserIdentity().catch(() => undefined) : undefined;
    let peer, socket;
    try {
        peer = new RTCPeerConnection({ iceServers: [] });
        socket = new WebSocket((location.protocol === "https:" ? "wss://" : "ws://") + location.host + "/signal");
    } catch {
        peer?.close();
        start.disabled = false;
        status.textContent = "浏览器无法建立远控连接。";
        return;
    }
    const session = { peer, socket, browserIdentity, remoteCandidates: [], sequence: 0, mediaSequence: 0 };
    if (serviceHosted) session.code = code;
    active = session;
    qualityStatus.textContent = "正在确认画质能力…";
    codeField.value = "";
    session.timeout = setTimeout(() => stop(session, "连接超时，请确认两台机器在同一局域网。"), 25000);
    if (connectionApproval) {
        socket.onopen = () => signal(session, "request_control",
            browserIdentity ? { browser_key: browserIdentity.publicKey } : {});
    } else if (!serviceHosted) {
        socket.onopen = () => signal(session, "login", { user_id: viewer + "@" + code.toLowerCase(), ice_config_version: 1 });
    }
    let receiving = Promise.resolve();
    socket.onmessage = event => {
        receiving = receiving.then(() => receiveSignal(session, JSON.parse(event.data)))
            .catch(error => stop(session, error.message));
    };
    socket.onerror = () => stop(session, "信令连接失败。");
    socket.onclose = () => stop(session, "信令连接已关闭。");

    peer.onicecandidate = ({ candidate }) => {
        if (!candidate) return;
        signal(session, "new_candidate_mid", {
            candidate: candidate.candidate, mid: candidate.sdpMid, ufrag: candidate.usernameFragment,
        });
    };
    peer.onconnectionstatechange = () => {
        if (peer.connectionState === "failed") stop(session, "WebRTC 连接失败。");
    };
    peer.ondatachannel = ({ channel }) => {
        if (active !== session) return;
        if (serviceHosted && channel.label === "plugin" && !session.clipboard) {
            session.clipboard = new LanClipboard(channel, () => session.control, desktopInput, (key, controlHeld) => {
                if (active !== session || session.control?.readyState !== "open") return;
                if (!controlHeld) sendInput(input.keyDown, keys.ControlLeft);
                sendInput(input.keyDown, keys[key]);
                sendInput(input.keyUp, keys[key]);
                if (!controlHeld) sendInput(input.keyUp, keys.ControlLeft);
            });
            return;
        }
        if (channel.label !== "ping-pong" || session.control) return;
        session.control = channel;
        channel.binaryType = "arraybuffer";
        channel.onmessage = ({ data }) => receiveMediaSettings(session, data);
        channel.onopen = () => {
            if (active !== session) return;
            sendMediaCapabilities(session);
            startDesktop(session);
        };
        channel.onclose = () => stop(session, "键鼠通道已关闭。");
    };
    peer.ontrack = ({ track }) => {
        if (active !== session || track.kind !== "video") return;
        desktop.srcObject = new MediaStream([track]);
        desktop.play().catch(() => stop(session, "浏览器无法播放视频。"));
    };
    session.heartbeat = setInterval(() => sendInput(input.heartbeat), 150);
    session.stats = setInterval(() => refreshStats(session).catch(() => {}), 800);
});

desktop.addEventListener("playing", () => startDesktop(active));
disconnect.addEventListener("click", () => stop(active, "已断开。"));
toolbarToggle.addEventListener("click", () => setToolbarExpanded(toolbarControls.hidden));
controlCenter.addEventListener("click", () => setQualityPanelOpen(qualityPanel.hidden));
document.addEventListener("pointerdown", event => {
    if (!qualityPanel.hidden && !sessionTools.contains(event.target)) setQualityPanelOpen(false);
});
qualityPanel.addEventListener("keydown", event => {
    if (event.key !== "Escape") return;
    setQualityPanelOpen(false);
    controlCenter.focus();
});
qualityControls.addEventListener("change", () => {
    if (!active) return;
    requestMediaSettings(active, {
        mode: qualityMode.value,
        mbps: Number(customBitrate.value),
        fps: Number(frameRate.value),
        color: Number(videoColor.value),
    });
});
customBitrate.addEventListener("input", () => { customValue.value = customBitrate.value + " Mbps"; });

fullscreen.hidden = !document.fullscreenEnabled;
fullscreen.addEventListener("click", async () => {
    try {
        if (document.fullscreenElement === workspace) await document.exitFullscreen();
        else await workspace.requestFullscreen();
    } catch {
        fullscreen.title = "浏览器当前无法切换全屏";
    }
});
document.addEventListener("fullscreenchange", () => {
    const label = document.fullscreenElement === workspace ? "退出全屏" : "全屏";
    fullscreen.textContent = label;
    fullscreen.title = label;
});

function position(event, clamp) {
    if (!desktop.videoWidth || !desktop.videoHeight) return;
    const rect = desktop.getBoundingClientRect();
    const scale = Math.min(rect.width / desktop.videoWidth, rect.height / desktop.videoHeight);
    const width = desktop.videoWidth * scale;
    const height = desktop.videoHeight * scale;
    if (!width || !height) return;
    const x = (event.clientX - rect.left - (rect.width - width) / 2) / width;
    const y = (event.clientY - rect.top - (rect.height - height) / 2) / height;
    if (!clamp && (x < 0 || x > 1 || y < 0 || y > 1)) return;
    return [x, y].map(value => Math.round(Math.min(1, Math.max(0, value)) * 65535));
}

function pointer(event, kind, value = 0) {
    const point = position(event, desktop.hasPointerCapture(event.pointerId));
    if (point) sendInput(kind, value, ...point);
}

desktop.addEventListener("pointermove", event => pointer(event, input.move));
desktop.addEventListener("pointerdown", event => {
    const button = [1, 3, 2][event.button];
    if (!button || !position(event, false)) return;
    active?.clipboard?.releasePendingCopy();
    active?.clipboard?.cancelPaste();
    desktopInput.focus({ preventScroll: true });
    desktop.setPointerCapture(event.pointerId);
    pointer(event, input.press, button);
    event.preventDefault();
});
desktop.addEventListener("pointerup", event => {
    const button = [1, 3, 2][event.button];
    if (button) pointer(event, input.release, button);
});
desktop.addEventListener("wheel", event => {
    const point = position(event, false);
    if (!point || !event.deltaY) return;
    sendInput(input.wheel, -Math.sign(event.deltaY) * 120, ...point);
    event.preventDefault();
}, { passive: false });
desktop.addEventListener("contextmenu", event => event.preventDefault());
desktop.addEventListener("pointercancel", () => sendInput(input.reset));
desktopInput.addEventListener("blur", () => sendInput(input.reset));
desktopInput.addEventListener("beforeinput", event => event.preventDefault());
desktopInput.addEventListener("input", () => { desktopInput.value = ""; });
window.addEventListener("blur", () => sendInput(input.reset));
window.addEventListener("pagehide", () => { if (active) stop(active, "已断开。"); });
document.addEventListener("visibilitychange", () => { if (document.hidden) sendInput(input.reset); });

for (const [type, kind] of [["keydown", input.keyDown], ["keyup", input.keyUp]]) {
    desktopInput.addEventListener(type, event => {
        if (active?.clipboard?.handleKey(event)) return;
        const scan = keys[event.code];
        if (!scan) return;
        sendInput(kind, scan);
        event.preventDefault();
    });
}

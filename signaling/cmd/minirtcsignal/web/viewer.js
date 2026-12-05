"use strict";

const workspace = document.querySelector("#workspace");
const desktop = document.querySelector("#desktop");
const form = document.querySelector("#connect");
const codeField = document.querySelector("#code");
const start = document.querySelector("#start");
const sessionTools = document.querySelector("#session-tools");
const toolbarControls = document.querySelector("#toolbar-controls");
const toolbarToggle = document.querySelector("#toolbar-toggle");
const fullscreen = document.querySelector("#fullscreen");
const disconnect = document.querySelector("#disconnect");
const network = document.querySelector("#network");
const status = document.querySelector("#status");

const host = "host";
const viewer = "viewer-web";
const input = Object.freeze({
    move: 1, press: 2, release: 3, wheel: 4, keyDown: 5, keyUp: 6, reset: 7, heartbeat: 8,
});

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
    active = undefined;
    clearTimeout(session.timeout);
    clearInterval(session.heartbeat);
    clearInterval(session.stats);
    signal(session, "disconnect_peer");
    session.peer.close();
    session.socket.close();
    desktop.srcObject = null;
    desktop.hidden = true;
    sessionTools.hidden = true;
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
}

function startDesktop(session) {
    if (active !== session || !desktop.hidden || session?.control?.readyState !== "open" || !desktop.videoWidth) return;
    clearTimeout(session.timeout);
    form.hidden = true;
    desktop.hidden = false;
    network.textContent = "已连接";
    setToolbarExpanded(true);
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
        stop(session, "被控端已结束会话。");
        break;
    }
}

form.addEventListener("submit", event => {
    event.preventDefault();
    if (active) return;
    const code = codeField.value.trim().toLowerCase();
    if (!/^[0-9a-f]{64}$/.test(code)) {
        status.textContent = "请输入测试服务生成的 64 位验证码。";
        return;
    }
    const peer = new RTCPeerConnection({ iceServers: [] });
    const socket = new WebSocket("ws://" + location.host + "/signal");
    const session = { peer, socket, remoteCandidates: [], sequence: 0 };
    active = session;
    codeField.value = "";
    start.disabled = true;
    status.textContent = "正在验证连接…";
    session.timeout = setTimeout(() => stop(session, "连接超时，请确认两台机器在同一局域网。"), 25000);
    socket.onopen = () => signal(session, "login", { user_id: viewer + "@" + code, ice_config_version: 1 });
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
        if (channel.label !== "ping-pong" || session.control) return;
        session.control = channel;
        channel.onopen = () => startDesktop(session);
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
    desktop.focus();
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
desktop.addEventListener("blur", () => sendInput(input.reset));
window.addEventListener("blur", () => sendInput(input.reset));
window.addEventListener("pagehide", () => { if (active) stop(active, "已断开。"); });
document.addEventListener("visibilitychange", () => { if (document.hidden) sendInput(input.reset); });

for (const [type, kind] of [["keydown", input.keyDown], ["keyup", input.keyUp]]) {
    desktop.addEventListener(type, event => {
        const scan = keys[event.code];
        if (!scan) return;
        sendInput(kind, scan);
        event.preventDefault();
    });
}

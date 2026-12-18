"use strict";

const workspace = document.querySelector("#workspace");
const desktop = document.querySelector("#desktop");
const desktopAudio = document.querySelector("#desktop-audio");
const soundCard = document.querySelector("#sound-card");
const desktopSound = document.querySelector("#desktop-sound");
const soundStatus = document.querySelector("#sound-status");
const relayFrame = document.querySelector("#relay-frame");
const relayCard = document.querySelector("#relay-card");
const relayBadge = document.querySelector("#relay-badge");
const relayStart = document.querySelector("#relay-start");
const relayStatus = document.querySelector("#relay-status");
const desktopStage = document.querySelector("#desktop-stage");
const form = document.querySelector("#connect");
const codeField = document.querySelector("#code");
const start = document.querySelector("#start");
const retryCodeDialog = document.querySelector("#retry-code");
const newCodeField = document.querySelector("#new-code");
const retryCodeError = document.querySelector("#retry-code-error");
const sessionTools = document.querySelector("#session-tools");
const sessionRole = document.querySelector("#session-role");
const toolbarControls = document.querySelector("#toolbar-controls");
const toolbarToggle = document.querySelector("#toolbar-toggle");
const controlCenter = document.querySelector("#control-center");
const qualityPanel = document.querySelector("#quality-panel");
const qualityControls = document.querySelector("#quality-controls");
const qualityMode = document.querySelector("#quality-mode");
const modeButtons = [...document.querySelectorAll("#quality-mode .preset-btn")];
const customQuality = document.querySelector("#custom-quality");
const customBitrate = document.querySelector("#custom-bitrate");
const customValue = document.querySelector("#custom-bitrate-value");
const frameRate = document.querySelector("#frame-rate");
const fpsButtons = [...document.querySelectorAll("#frame-rate .seg-btn")];
const videoColor = document.querySelector("#video-color");
const colorButtons = [...document.querySelectorAll("#video-color .seg-btn")];
const qualityStatus = document.querySelector("#quality-status");
const fullscreen = document.querySelector("#fullscreen");
const fullscreenLabel = fullscreen.querySelector(".btn-label") ?? fullscreen;
const disconnect = document.querySelector("#disconnect");
const network = document.querySelector("#network");
const networkPath = document.querySelector("#network-path");
const networkVideo = document.querySelector("#network-video");
const networkMetrics = document.querySelector("#network-metrics");
const showConnectionInfo = document.querySelector("#show-connection-info");
const status = document.querySelector("#status");
const lanFileControls = document.querySelector("#lan-file-controls");
const accountHosted = document.querySelector('meta[name="p2premote-account"]')?.content === "1";
const viewerRevision = document.currentScript?.dataset.revision ?? "";
const serviceHosted = accountHosted || typeof lanAccessProof === "function";
const connectionApproval = document.querySelector('meta[name="p2premote-lan-approval"]')?.content === "trust";
if (connectionApproval) {
    codeField.required = false;
    codeField.hidden = true;
    for (const label of codeField.labels) label.hidden = true;
    start.textContent = "连接或接管";
} else if (serviceHosted && !accountHosted) {
    codeField.minLength = 6;
    codeField.maxLength = 64;
}

const host = "host";
const viewer = "viewer-web";
const input = Object.freeze({
    move: 1, press: 2, release: 3, wheel: 4, keyDown: 5, keyUp: 6, reset: 7, heartbeat: 8, cursorReady: 9, audioSettings: 12,
});
const cursorMarker = 0x43; // 'C', shared with the native cursor channel.
const cursorMaxDimension = 128;

// The desktop media protocol in proto/input_protocol.cpp uses little-endian fields.
const mediaVersion = 5;
const mediaKind = {
    capabilities: 1, request: 2, reply: 3, browserRateSupport: 4,
    automaticRequest: 5, automaticReply: 6, browserFeedback: 7, browserVideoTarget: 8,
};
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
let codeRetry;

function signal(session, type, fields = {}) {
    if (session.socket.readyState !== WebSocket.OPEN) return;
    if (accountHosted && type === "disconnect_peer") {
        session.socket.send(JSON.stringify({type: "stop"}));
        return;
    }
    if (session.relayID) {
        sendRelaySignal(session, session.relayID, type, fields);
        return;
    }
    const frame = {type, user_id: viewer, remote_user_id: host, transmission_id: host, ...fields};
    session.socket.send(JSON.stringify(accountHosted ? {type: "minirtc", payload: JSON.stringify(frame)} : frame));
}

function sendInput(kind, value = 0, x = 0, y = 0) {
    const session = active;
    const channel = session?.control;
    if (channel?.readyState !== "open" || session.viewOnly) return;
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

function resetDesktopInput() {
    active?.pressedKeys?.clear();
    active?.clipboard?.resetKeys();
    sendInput(input.reset);
}

function stop(session, reason, retryingCode = false) {
    if (!session || active !== session) return;
    resetDesktopInput();
    session.fileClipboard?.close();
    session.fileClipboard = undefined;
    session.clipboard?.close();
    session.clipboard = undefined;
    resetLanFiles(session);
    session.code = "";
    session.save = undefined;
    active = undefined;
    clearTimeout(session.relay?.timeout);
    cancelRelayFrameRequest(session.relay);
    session.relay?.peer?.close();
    clearRelayFrame();
    relayCard.hidden = relayStatus.hidden = true;
    clearTimeout(session.timeout);
    clearTimeout(session.mediaPending?.timer);
    clearInterval(session.heartbeat);
    clearTimeout(session.stats);
    signal(session, "disconnect_peer");
    session.peer.close();
    session.socket.close();
    desktop.srcObject = null;
    desktopAudio.pause();
    desktopAudio.srcObject = null;
    soundCard.hidden = soundStatus.hidden = true;
    desktop.controls = false;
    desktop.style.removeProperty("cursor");
    desktopStage.hidden = true;
    network.hidden = true;
    network.dataset.path = "pending";
    networkPath.textContent = "连接中";
    networkVideo.textContent = "—";
    networkMetrics.textContent = "";
    sessionTools.hidden = true;
    sessionRole.hidden = true;
    delete qualityStatus.dataset.tone;
    qualityStatus.textContent = "";
    setQualityPanelOpen(false);
    if (document.fullscreenElement === workspace) document.exitFullscreen().catch(() => {});
    form.hidden = false;
    if (start) start.disabled = false;
    status.textContent = reason;
    if (accountHosted && !retryingCode) window.dispatchEvent(new Event("web-device-ended"));
}

function promptForConnectionCode(session, reason) {
    codeRetry = {device: session.device, save: session.save ?? session.saveOnCodeRetry};
    stop(session, reason, true);
    retryCodeDialog.querySelector("#retry-code-reason").textContent = reason;
    retryCodeError.hidden = true;
    retryCodeDialog.showModal();
}

function dismissCodeRetry() {
    codeRetry = undefined;
    newCodeField.value = "";
    retryCodeDialog.close();
    if (accountHosted) window.dispatchEvent(new Event("web-device-ended"));
}

const maxLanFile = 32 * 1024 * 1024;
const lanUploadFile = document.querySelector("#lan-upload-file");
const lanDownloadName = document.querySelector("#lan-download-name");
const lanUpload = document.querySelector("#lan-upload");
const lanDownload = document.querySelector("#lan-download");
const lanTransferCancel = document.querySelector("#lan-transfer-cancel");
const lanTransferStatus = document.querySelector("#lan-transfer-status");
const lanDownloadSave = document.querySelector("#lan-download-save");

function lanFileBusy(busy) {
    lanUpload.disabled = lanDownload.disabled = busy;
    lanTransferCancel.disabled = !busy;
}

function clearLanDownload(session) {
    if (session.downloadUrl) URL.revokeObjectURL(session.downloadUrl);
    session.downloadUrl = undefined;
    lanDownloadSave.removeAttribute("href");
    lanDownloadSave.hidden = true;
}

function resetLanFiles(session) {
    if (!lanFileControls) return;
    const transfer = session.transfer;
    session.transfer = undefined;
    session.fileToken = undefined;
    transfer?.abort();
    clearLanDownload(session);
    lanFileControls.hidden = true;
    lanFileControls.open = false;
    lanUploadFile.value = "";
    lanDownloadName.value = "";
    lanTransferStatus.textContent = "";
    lanFileBusy(false);
}

function lanTransfer(session, upload, name, file) {
    if (!session?.fileToken || !session.mediaStarted || session.transfer) return;
    if (!name || name === "." || name === ".." || /^[ ]|[ .]$/.test(name) ||
        /[<>:"/\\|?*\x00-\x1f\x7f]/.test(name) || new TextEncoder().encode(name).length > 240) {
        lanTransferStatus.textContent = "请输入有效的单个文件名，不要带路径。";
        return;
    }
    if (file && file.size > maxLanFile) {
        lanTransferStatus.textContent = "单个文件不能超过 32 MiB。";
        return;
    }
    clearLanDownload(session);
    const request = new XMLHttpRequest();
    request.open(upload ? "POST" : "GET", "/api/lan-file");
    request.setRequestHeader("X-P2P-File-Token", session.fileToken);
    request.setRequestHeader("X-P2P-File-Name", encodeURIComponent(name));
    if (upload) request.setRequestHeader("Content-Type", "application/octet-stream");
    else request.responseType = "blob";
    request.timeout = 95000;
    session.transfer = request;
    lanFileBusy(true);
    lanTransferStatus.textContent = upload ? "正在上传…" : "正在读取被控端文件…";
    const current = () => active === session && session.transfer === request;
    const finish = message => {
        if (!current()) return;
        session.transfer = undefined;
        lanFileBusy(false);
        lanTransferStatus.textContent = message;
    };
    const progress = event => {
        if (!current() || !event.lengthComputable) return;
        if (upload && event.loaded >= event.total) lanTransferStatus.textContent = "已发送，正在等待被控端保存确认…";
        else if (event.total) lanTransferStatus.textContent =
            `${upload ? "上传" : "下载"} ${Math.floor(100 * event.loaded / event.total)}%`;
    };
    if (upload) {
        request.upload.addEventListener("progress", progress);
        request.upload.addEventListener("load", () => {
            if (current()) lanTransferStatus.textContent = "已发送，正在等待被控端保存确认…";
        });
    } else {
        request.addEventListener("progress", event => {
            if (event.loaded > maxLanFile) {
                finish("单个文件不能超过 32 MiB。");
                request.abort();
            } else progress(event);
        });
    }
    request.addEventListener("load", () => {
        if (!current()) return;
        if (upload && request.status === 201) return finish("已保存到被控端。");
        if (!upload && request.status === 200 && request.response?.size <= maxLanFile &&
            request.response.size === Number((request.getResponseHeader("Content-Length") ?? -1))) {
            session.downloadUrl = URL.createObjectURL(request.response);
            lanDownloadSave.href = session.downloadUrl;
            lanDownloadSave.download = name;
            lanDownloadSave.hidden = false;
            return finish("下载完成，点「保存到本机」。");
        }
        const errors = {
            400: "文件名或请求格式无效。",
            403: "文件授权已失效，请确认被控端已解锁，必要时重新连接。",
            404: "被控端共享目录里没有这个文件，或该文件不允许下载。",
            409: upload ? "同名文件已存在，或另一个传输正在进行。" : "另一个传输正在进行。",
            412: "请在被控端创建说明中的共享目录。",
            413: "文件超过 32 MiB，或本次会话已达到上传额度。",
        };
        finish(errors[request.status] ?? "传输未完成。");
    });
    request.addEventListener("abort", () => finish(upload
        ? "已取消等待；如果文件已发完，请在被控端确认是否已保存。"
        : "已取消下载。"));
    request.addEventListener("timeout", () => finish("传输超时，未收到完成确认。"));
    request.addEventListener("error", () => finish("连接中断，未收到完成确认。"));
    try {
        request.send(file ?? null);
    } catch {
        finish("无法启动文件传输。");
    }
}
lanUpload?.addEventListener("click", () => {
    const file = lanUploadFile.files[0];
    if (file) lanTransfer(active, true, file.name, file);
    else lanTransferStatus.textContent = "请先选择一个文件。";
});
lanDownload?.addEventListener("click", () => lanTransfer(active, false, lanDownloadName.value));
lanTransferCancel?.addEventListener("click", () => active?.transfer?.abort());

const themeButtons = document.querySelectorAll("#web-theme, #session-theme");
const themeKey = "p2premote:portal-theme";
function applyTheme(dark) {
    workspace.dataset.theme = dark ? "dark" : "light";
    for (const button of themeButtons) {
        button.title = dark ? "切换到浅色模式" : "切换到深色模式";
        button.setAttribute("aria-label", button.title);
    }
}
let themePreference;
try { themePreference = localStorage.getItem(themeKey); } catch {}
applyTheme(themePreference ? themePreference === "dark" : matchMedia("(prefers-color-scheme: dark)").matches);
for (const button of themeButtons) {
    button.addEventListener("click", () => {
        applyTheme(workspace.dataset.theme !== "dark");
        try { localStorage.setItem(themeKey, workspace.dataset.theme); } catch {}
    });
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
    if (open) active?.clipboard?.setDockOpen(false);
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

function currentMediaDesired(session) {
    return session?.mediaPending?.desired ?? session?.mediaApplied ?? defaultQuality;
}

function renderMediaSettings(session) {
    const desired = currentMediaDesired(session);
    const supported = session?.mediaFps ?? new Set();
    qualityControls.disabled = !supported.size || Boolean(session?.mediaPending);
    for (const button of modeButtons) {
        button.setAttribute("aria-pressed", String(button.dataset.mode === desired.mode));
    }
    for (const button of fpsButtons) {
        const fps = Number(button.dataset.fps);
        button.disabled = !supported.has(fps);
        button.setAttribute("aria-pressed", String(fps === desired.fps));
    }
    for (const button of colorButtons) {
        const color = Number(button.dataset.color);
        button.disabled = color !== 1 || !supported.size;
        button.setAttribute("aria-pressed", String(color === desired.color));
    }
    customBitrate.value = desired.mbps;
    customValue.value = desired.mbps + " Mbps";
    customQuality.hidden = desired.mode !== "custom";
}

function requestMediaSettings(session, desired) {
    if (session.control?.readyState !== "open" || session.mediaPending ||
        !session.mediaFps?.has(desired.fps) || desired.color !== 1) return;
    const bitrate = 1_000_000 * (desired.mode === "custom" ? desired.mbps : bitratePresets[desired.mode]);
    const automatic = desired.mode === "automatic" && session.browserRateSupport;
    const sequence = ++session.mediaSequence;
    const packet = new DataView(new ArrayBuffer(12));
    packet.setUint8(0, mediaVersion);
    packet.setUint8(1, automatic ? mediaKind.automaticRequest : mediaKind.request);
    packet.setUint8(2, desired.fps);
    packet.setUint8(3, desired.color);
    packet.setUint32(4, sequence, true);
    packet.setUint32(8, bitrate, true);
    const timer = setTimeout(() => {
        if (active !== session || session.mediaPending?.sequence !== sequence) return;
        session.mediaPending = undefined;
        qualityStatus.dataset.tone = "warn";
        qualityStatus.textContent = "未收到确认";
        renderMediaSettings(session);
    }, 3500);
    session.mediaPending = { desired, bitrate, sequence, timer, automatic };
    delete qualityStatus.dataset.tone;
    qualityStatus.textContent = "应用中…";
    renderMediaSettings(session);
    session.control.send(packet.buffer);
}

function receiveMediaSettings(session, buffer) {
    if (active !== session || !(buffer instanceof ArrayBuffer) || buffer.byteLength < 8) return;
    const packet = new DataView(buffer);
    if (packet.getUint8(0) !== mediaVersion) return;
    const kind = packet.getUint8(1);
    if (kind === mediaKind.browserRateSupport && buffer.byteLength === 8) {
        session.browserRateSupport = true;
        return;
    }
    if (kind === mediaKind.browserVideoTarget && buffer.byteLength === 16 && !packet.getUint16(2, true)) {
        const bitrate = packet.getUint32(4, true);
        if (bitrate > 0 && bitrate <= 30_000_000) session.browserVideoTarget = bitrate;
        return;
    }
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
    if (!pending || kind !== (pending.automatic ? mediaKind.automaticReply : mediaKind.reply) ||
        buffer.byteLength !== 12 ||
        packet.getUint32(4, true) !== pending.sequence) return;
    const bitrate = packet.getUint32(8, true);
    if (packet.getUint8(2) !== pending.desired.fps || packet.getUint8(3) !== pending.desired.color ||
        (bitrate && bitrate !== pending.bitrate)) return;
    clearTimeout(pending.timer);
    session.mediaPending = undefined;
    if (bitrate) {
        session.mediaApplied = { ...pending.desired, bitrate };
        session.browserFeedbackEnabled = Boolean(pending.automatic);
        session.browserFeedbackSample = undefined;
        session.browserReportedRtt = undefined;
        delete qualityStatus.dataset.tone;
        const bitrateLabel = pending.automatic ? "自动" : `${bitrate / 1_000_000}M`;
        qualityStatus.textContent = `${bitrateLabel} · ${pending.desired.fps} FPS`;
    } else {
        qualityStatus.dataset.tone = "warn";
        qualityStatus.textContent = "应用失败";
    }
    renderMediaSettings(session);
}

function receiveDesktopCursor(packet) {
    if (packet.byteLength === 1) {
        desktop.style.cursor = "none";
        return;
    }
    if (packet.byteLength === 2 && packet.getUint8(1) === 0x41) {
        desktop.style.cursor = "default";
        return;
    }
    const header = 9;
    if (packet.byteLength < header) return;
    const width = packet.getUint16(1, true);
    const height = packet.getUint16(3, true);
    const hotX = packet.getUint16(5, true);
    const hotY = packet.getUint16(7, true);
    if (!width || !height || width > cursorMaxDimension || height > cursorMaxDimension ||
        hotX >= width || hotY >= height) return;

    // The native packet stores top-down, DWORD-aligned DIB masks and optional BGRA pixels.
    const stride = Math.ceil(width / 32) * 4;
    const maskSize = stride * height;
    const pixels = width * height;
    const color = packet.byteLength === header + maskSize + pixels * 4;
    if (!color && packet.byteLength !== header + maskSize * 2) return;
    const bytes = new Uint8Array(packet.buffer, packet.byteOffset, packet.byteLength);
    const colorOffset = header + maskSize;
    const maskBit = (offset, x, y) => bytes[offset + y * stride + (x >> 3)] & (0x80 >> (x & 7));
    let alpha = false;
    if (color) {
        for (let i = colorOffset + 3; i < bytes.length; i += 4) {
            if (bytes[i]) {
                alpha = true;
                break;
            }
        }
    }
    const image = new ImageData(width, height);
    const inverted = color ? null : new Uint8Array(pixels);
    let hasInvertedPixels = false;
    for (let y = 0; y < height; ++y) {
        for (let x = 0; x < width; ++x) {
            const pixel = y * width + x;
            const dst = pixel * 4;
            const masked = maskBit(header, x, y);
            if (color) {
                const src = colorOffset + dst;
                const blue = bytes[src];
                const green = bytes[src + 1];
                const red = bytes[src + 2];
                image.data[dst] = red;
                image.data[dst + 1] = green;
                image.data[dst + 2] = blue;
                image.data[dst + 3] = alpha ? bytes[src + 3] : masked && !(red || green || blue) ? 0 : 255;
            } else {
                const xor = maskBit(colorOffset, x, y);
                if (masked && !xor) continue;
                if (masked) {
                    inverted[pixel] = 1;
                    hasInvertedPixels = true;
                }
                image.data.fill(xor && !masked ? 255 : 0, dst, dst + 3);
                image.data[dst + 3] = 255;
            }
        }
    }
    // A CSS cursor cannot invert the desktop. A white outline keeps those pixels
    // (for example, the Windows text cursor) visible on both light and dark areas.
    if (hasInvertedPixels) {
        for (let y = 0; y < height; ++y) {
            for (let x = 0; x < width; ++x) {
                const i = y * width + x;
                if (!image.data[i * 4 + 3] && ((x > 0 && inverted[i - 1]) || (x + 1 < width && inverted[i + 1]) ||
                    (y > 0 && inverted[i - width]) || (y + 1 < height && inverted[i + width]))) {
                    image.data.fill(255, i * 4, i * 4 + 4);
                }
            }
        }
    }
    const canvas = document.createElement("canvas");
    canvas.width = width;
    canvas.height = height;
    const context = canvas.getContext("2d");
    if (!context) return;
    context.putImageData(image, 0, 0);
    desktop.style.cursor = `url("${canvas.toDataURL()}") ${hotX} ${hotY}, default`;
}

function receiveControl(session, buffer) {
    if (active !== session || !(buffer instanceof ArrayBuffer) || !buffer.byteLength) return;
    const packet = new DataView(buffer);
    if (packet.getUint8(0) === cursorMarker) {
        if (session.mediaStarted && !session.viewOnly) receiveDesktopCursor(packet);
        return;
    }
    receiveMediaSettings(session, buffer);
}

function sendRelayMessage(session, type, payload = "") {
    if (active === session && session.socket.readyState === WebSocket.OPEN) {
        session.socket.send(JSON.stringify({type, payload}));
    }
}

function sendRelaySignal(session, id, type, fields) {
    const payload = JSON.stringify({type, ...fields});
    sendRelayMessage(session, "relay_signal", id + "\n" + payload);
}

function renderRelayStatus(session, message) {
    const show = Boolean(session?.canRelay && session.mediaStarted);
    relayCard.hidden = !show;
    if (!show) {
        relayStatus.hidden = true;
        return;
    }
    if (session.relay) {
        relayStart.disabled = true;
        relayStart.dataset.state = "busy";
        relayStart.textContent = "正在切换…";
        relayBadge.dataset.state = "switching";
        relayBadge.textContent = session.relay.mode === "relay" ? "切换中转" : "切回直连";
    } else if (session.usingRelay) {
        relayStart.disabled = false;
        relayStart.dataset.state = "active";
        relayStart.textContent = "停止中转";
        relayBadge.dataset.state = "relay";
        relayBadge.textContent = "中转中";
    } else {
        relayStart.disabled = false;
        relayStart.dataset.state = "idle";
        relayStart.textContent = "启动中转";
        relayBadge.dataset.state = "direct";
        relayBadge.textContent = "直连";
    }
    relayStatus.hidden = !message;
    if (message !== undefined) relayStatus.textContent = message;
}

function clearRelayFrame() {
    relayFrame.hidden = true;
    relayFrame.width = relayFrame.height = 0;
}

function cancelRelayFrameRequest(relay) {
    const request = relay?.display?.frameRequest;
    if (request !== undefined) desktop.cancelVideoFrameCallback(request);
}

function abortRelay(session, tellHost, reason, stage) {
    const relay = session.relay;
    if (!relay) return;
    session.relay = undefined;
    if (tellHost && relay.id) sendRelayMessage(session, "relay_cancel", stage ? relay.id + "\n" + stage : relay.id);
    clearTimeout(relay.timeout);
    cancelRelayFrameRequest(relay);
    relay.peer?.close();
    if (relay.previousPathLost) {
        stop(session, relay.previousPathLost);
        return;
    }
    const fallback = relay.mode === "direct"
        ? "直连建立失败，继续使用 TURN 中转。"
        : "中转建立失败，继续使用当前连接。";
    if (relay.display) {
        const previous = relay.display.previous;
        desktop.srcObject = previous;
        clearRelayFrame();
        desktop.play().catch(() => {
            if (active !== session || session.relay || desktop.srcObject !== previous) return;
            desktop.controls = true;
            setQualityPanelOpen(true);
            renderRelayStatus(session, "旧链路仍在连接。请点画面上的播放按钮继续。");
        });
    }
    renderRelayStatus(session, reason ?? fallback);
}

function primaryPathLost(session, reason) {
    // After the commit request, the host can close the old peer before its
    // acknowledgement crosses the signaling connection.
    if (session.relay?.committing) {
        session.relay.previousPathLost = reason;
    } else {
        stop(session, reason);
    }
}

function candidatePathKind(stats) {
    const reports = [...stats.values()];
    const video = reports.find(report => report.type === "inbound-rtp" && report.kind === "video");
    const transport = stats.get(video?.transportId) ?? reports.find(report => report.selectedCandidatePairId);
    const pair = stats.get(transport?.selectedCandidatePairId);
    const local = stats.get(pair?.localCandidateId)?.candidateType;
    const remote = stats.get(pair?.remoteCandidateId)?.candidateType;
    if (local === "relay" || remote === "relay") return "relay";
    if (local && remote) return "direct";
    return "";
}

function syncDesktopAudio(session) {
    const track = session.audioTrack;
    soundCard.hidden = !session.mediaStarted || session.viewOnly || !track || track.readyState === "ended";
    soundStatus.hidden = true;
    if (soundCard.hidden) {
        desktopAudio.pause();
        desktopAudio.srcObject = null;
        return;
    }
    if (desktopAudio.srcObject?.getAudioTracks()[0] !== track) {
        desktopAudio.srcObject = new MediaStream([track]);
        track.addEventListener("ended", () => {
            if (active === session && session.audioTrack === track) syncDesktopAudio(session);
        }, {once: true});
    }
    const enabled = session.soundEnabled !== false;
    desktopSound.checked = enabled;
    sendInput(input.audioSettings, enabled ? 1 : 0);
    if (!enabled) {
        desktopAudio.pause();
        return;
    }
    desktopAudio.play().catch(error => {
        if (active !== session || session.audioTrack !== track || !desktopSound.checked || error.name === "AbortError") return;
        session.soundEnabled = desktopSound.checked = false;
        sendInput(input.audioSettings, 0);
        soundStatus.textContent = error.name === "NotAllowedError"
            ? "浏览器已暂停自动播放。打开声音开关即可收听。" : "声音播放失败。打开开关重试。";
        soundStatus.hidden = false;
    });
}

desktopSound.addEventListener("change", () => {
    if (!active || soundCard.hidden) return;
    active.soundEnabled = desktopSound.checked;
    syncDesktopAudio(active);
});

function previewRelayVideo(session, relay) {
    relayFrame.width = desktop.videoWidth;
    relayFrame.height = desktop.videoHeight;
    if (desktop.readyState >= HTMLMediaElement.HAVE_CURRENT_DATA && relayFrame.width && relayFrame.height) {
        relayFrame.getContext("2d")?.drawImage(desktop, 0, 0);
        relayFrame.hidden = false;
    }

    const display = relay.display = {previous: desktop.srcObject};
    desktop.srcObject = new MediaStream([relay.videoTrack]);
    display.frameRequest = desktop.requestVideoFrameCallback?.(() => {
        display.frameRequest = undefined;
        display.presented = true;
    });
    desktop.play().catch(() => {
        if (active === session && session.relay === relay && !relay.committing) {
            abortRelay(session, true, undefined, "video-playback");
        }
    });
}

async function maybeCommitRelay(session) {
    const relay = session.relay;
    if (!relay || relay.committing || !relay.videoTrack || relay.control?.readyState !== "open") return;

    const stats = await relay.peer.getStats();
    if (active !== session || session.relay !== relay ||
        relay.videoTrack.readyState !== "live" || relay.control.readyState !== "open") return;
    const video = [...stats.values()].find(report => report.type === "inbound-rtp" && report.kind === "video");
    if (candidatePathKind(stats) !== relay.mode) return;
    if (!((video?.framesReceived ?? video?.packetsReceived) > 0)) {
        relay.waitReason = video?.packetsReceived > 0 ? "video-incomplete-frame" : "video-no-packets";
        return;
    }
    if (!relay.display) {
        previewRelayVideo(session, relay);
        return;
    }
    const ready = desktop.requestVideoFrameCallback ? relay.display.presented
        : desktop.readyState >= HTMLMediaElement.HAVE_CURRENT_DATA;
    if (!ready) {
        relay.waitReason = video.framesDecoded === 0 ? "video-await-decode" : "video-await-display";
        return;
    }

    relay.committing = true;
    renderRelayStatus(session, relay.mode === "relay" ? "中转链路已就绪，正在切换…" : "直连链路已就绪，正在切换…");
    clearTimeout(relay.timeout);
    relay.timeout = setTimeout(() => { if (session.relay === relay) abortRelay(session, false); }, 6000);
    resetDesktopInput();
    sendRelayMessage(session, "relay_commit", relay.id);
}

function prepareRelay(session, id, payload, mode) {
    const relay = session.relay;
    if (!relay || relay.id || relay.mode !== mode || !/^[A-Za-z0-9_-]{22}$/.test(id)) return;
    relay.id = id;
    try {
        relay.peer = new RTCPeerConnection({
            iceServers: JSON.parse(payload),
            iceTransportPolicy: mode === "relay" ? "relay" : "all",
        });
        relay.remoteCandidates = [];
        relay.peer.onicecandidate = ({candidate}) => {
            if (candidate?.candidate && active === session && (session.relay === relay || session.relayID === id)) {
                sendRelaySignal(session, id, "new_candidate_mid", {
                    candidate: candidate.candidate, mid: candidate.sdpMid, ufrag: candidate.usernameFragment,
                });
            }
        };
        relay.peer.onconnectionstatechange = () => {
            if (active !== session || relay.peer.connectionState !== "failed") return;
            if (session.relay === relay) abortRelay(session, true, undefined, "ice-failed");
            else if (session.peer === relay.peer) {
                primaryPathLost(session, session.usingRelay ? "中转连接已断开。" : "WebRTC 连接已断开。");
            }
        };
        relay.peer.ontrack = ({track}) => {
            if (track.kind === "video" && session.relay === relay) relay.videoTrack = track;
            if (track.kind === "audio" && active === session) {
                if (session.relay === relay) relay.audioTrack = track;
                else if (session.peer === relay.peer) {
                    session.audioTrack = track;
                    syncDesktopAudio(session);
                }
            }
        };
        relay.peer.ondatachannel = ({channel}) => {
            if (session.relay === relay) {
                if (channel.label === "plugin") relay.plugin = channel;
                if (channel.label === "ping-pong" && !relay.control) {
                    relay.control = channel;
                    channel.binaryType = "arraybuffer";
                    channel.addEventListener("close", () => {
                        if (session.relay === relay) abortRelay(session, true, undefined, "control-closed");
                    });
                }
            } else if (session.peer === relay.peer && channel.label === "plugin") {
                bindClipboard(session, channel);
            }
        };
        sendRelaySignal(session, id, "join_transmission");
    } catch {
        abortRelay(session, true, undefined, "prepare");
    }
}

function applyRelay(session, id) {
    const relay = session.relay;
    if (!relay || relay.id !== id || !relay.committing) return;
    const oldPeer = session.peer;
    const switchedToRelay = relay.mode === "relay";
    clearTimeout(relay.timeout);
    session.relay = undefined;
    session.relayID = id;
    session.peer = relay.peer;
    session.control = relay.control;
    resetDesktopInput();
    session.remoteCandidates = relay.remoteCandidates;
    session.usingRelay = switchedToRelay;
    session.statsSample = undefined;
    session.browserFeedbackSample = undefined;
    session.browserVideoTarget = undefined;
    session.browserReportedRtt = undefined;
    clearTimeout(session.mediaPending?.timer);
    session.mediaPending = undefined;
    session.fileClipboard?.close();
    session.fileClipboard = undefined;
    session.clipboard?.close();
    session.clipboard = undefined;
    if (relay.plugin) bindClipboard(session, relay.plugin);
    bindControl(session, relay.control, relay.peer);
    session.audioTrack = relay.audioTrack;
    syncDesktopAudio(session);
    sendMediaCapabilities(session);
    sendInput(input.cursorReady);

    clearRelayFrame();
    oldPeer.close();
    renderRelayStatus(session, switchedToRelay ? "已切换至 TURN 中转。" : "已停止中转，切换为直连。");
}

function startDesktop(session) {
    if (active !== session || !desktopStage.hidden || session?.control?.readyState !== "open" || !desktop.videoWidth) return;
    clearTimeout(session.timeout);
    session.mediaStarted = true;
    syncDesktopAudio(session);
    form.hidden = true;
    desktopStage.tabIndex = session.viewOnly ? -1 : 0;
    desktopStage.hidden = false;
    sessionRole.hidden = !session.viewOnly;
    network.dataset.path = "pending";
    networkPath.textContent = "连接中";
    networkVideo.textContent = desktop.videoWidth && desktop.videoHeight
        ? `${desktop.videoWidth}×${desktop.videoHeight}` : "—";
    networkMetrics.textContent = "";
    network.hidden = !showConnectionInfo.checked;
    refreshStats(session);
    setToolbarExpanded(true);
    renderMediaSettings(session);
    if (session.viewOnly) {
        delete qualityStatus.dataset.tone;
        qualityStatus.textContent = "仅观看";
    }
    sessionTools.hidden = false;
    renderRelayStatus(session);
    status.textContent = "";
    if (serviceHosted) sendInput(input.cursorReady);
    if (accountHosted) {
        if (session.save) window.dispatchEvent(new CustomEvent("web-device-saved", { detail: {
            number: session.device, code: session.code, ...session.save,
        }}));
        session.code = "";
        session.save = undefined;
    }
}

function reportDelta(current, previous, field) {
    if (!current || !previous || current.id !== previous.id || !(current.timestamp > previous.timestamp) ||
        !Number.isFinite(current[field]) || !Number.isFinite(previous[field])) return undefined;
    return current[field] - previous[field];
}

function formatRtt(seconds) {
    if (!Number.isFinite(seconds) || seconds < 0) return "";
    const ms = seconds * 1000;
    return `${ms < 10 ? ms.toFixed(1) : Math.round(ms)} ms`;
}

function formatRate(bps) {
    if (!Number.isFinite(bps) || bps < 0) return "";
    if (bps >= 1_000_000) return `${(bps / 1_000_000).toFixed(1)} Mbps`;
    return `${Math.round(bps / 1000)} Kbps`;
}

function formatLoss(received, lost) {
    if (!(received >= 0) || !(lost >= 0)) return "";
    const expected = received + lost;
    if (expected <= 0) return "";
    const percent = 100 * lost / expected;
    if (percent === 0) return "0%";
    return percent < 0.1 ? "<0.1%" : `${percent.toFixed(1)}%`;
}

function updateConnectionInfo(session, stats) {
    const reports = [...stats.values()];
    const video = reports.find(report => report.type === "inbound-rtp" && report.kind === "video");
    const transport = stats.get(video?.transportId) ?? reports.find(report => report.selectedCandidatePairId);
    const pair = stats.get(transport?.selectedCandidatePairId);
    const localType = stats.get(pair?.localCandidateId)?.candidateType;
    const remoteType = stats.get(pair?.remoteCandidateId)?.candidateType;

    let pathState = "pending";
    let pathLabel = "连接中";
    if (localType === "relay" || remoteType === "relay") {
        pathState = "relay";
        pathLabel = "中转";
    } else if (localType && remoteType) {
        pathState = "direct";
        pathLabel = accountHosted ? "P2P 直连" : "局域网";
    }

    const previous = session.statsSample;
    const now = performance.now();
    const quality = desktop.getVideoPlaybackQuality?.();
    const frames = quality ? quality.totalVideoFrames - quality.droppedVideoFrames : video?.framesRendered;
    const presented = frames - previous?.frames;
    const fps = presented >= 0 && now > previous?.now ? Math.round(1000 * presented / (now - previous.now)) : undefined;

    const received = reportDelta(video, previous?.video, "packetsReceived");
    const lost = reportDelta(video, previous?.video, "packetsLost");
    const videoBytes = reportDelta(video, previous?.video, "bytesReceived");
    const pairBytes = reportDelta(pair, previous?.pair, "bytesReceived");
    const videoBps = videoBytes >= 0 ? videoBytes * 8000 / (video.timestamp - previous.video.timestamp)
        : pairBytes >= 0 ? pairBytes * 8000 / (pair.timestamp - previous.pair.timestamp) : undefined;
    session.statsSample = { pair, video, now, frames };

    const resolution = desktop.videoWidth && desktop.videoHeight
        ? `${desktop.videoWidth}×${desktop.videoHeight}` : "—";
    const videoSummary = Number.isFinite(fps) ? `${resolution} · ${fps} fps` : resolution;

    const metrics = [];
    const rtt = formatRtt(pair?.currentRoundTripTime);
    if (rtt) metrics.push(`延迟 ${rtt}`);
    const rate = formatRate(videoBps);
    if (rate) metrics.push(rate);
    const loss = formatLoss(received, Math.max(0, lost));
    if (loss) metrics.push(`丢包 ${loss}`);
    const metricsSummary = metrics.join(" · ");

    if (network.dataset.path !== pathState) network.dataset.path = pathState;
    if (networkPath.textContent !== pathLabel) networkPath.textContent = pathLabel;
    if (networkVideo.textContent !== videoSummary) networkVideo.textContent = videoSummary;
    if (networkMetrics.textContent !== metricsSummary) networkMetrics.textContent = metricsSummary;
}

function sendBrowserFeedback(session, stats) {
    const channel = session.control;
    if (!session.browserFeedbackEnabled || session.viewOnly || channel?.readyState !== "open") return;
    const reports = [...stats.values()];
    const video = reports.find(report => report.type === "inbound-rtp" && report.kind === "video");
    if (!video) return;
    const pair = stats.get(stats.get(video.transportId)?.selectedCandidatePairId) ??
        stats.get(reports.find(report => report.selectedCandidatePairId)?.selectedCandidatePairId);
    const previous = session.browserFeedbackSample;
    if (previous && video.timestamp <= previous.video.timestamp) return;
    // A partial getStats snapshot may omit the ICE pair while RTP counters
    // continue to advance. Keep the last known route identity in that case.
    const route = pair?.id ?? previous?.route;
    session.browserFeedbackSample = { video, route };
    const pathChanged = previous?.route && route && previous.route !== route;
    if (pathChanged) {
        session.browserPathGeneration = ((session.browserPathGeneration ?? 0) + 1) % 256;
    }
    if (!previous || previous.video.id !== video.id || pathChanged ||
        channel.bufferedAmount > 2048) return;
    const duration = video.timestamp - previous.video.timestamp;
    if (duration < 100 || duration > 1600) return;
    const bytes = reportDelta(video, previous.video, "bytesReceived");
    if (!(bytes >= 0)) return;
    const packets = reportDelta(video, previous.video, "packetsReceived");
    const lost = Math.max(0, reportDelta(video, previous.video, "packetsLost"));
    const retransmitted = reportDelta(video, previous.video, "retransmittedBytesReceived");
    const emitted = reportDelta(video, previous.video, "jitterBufferEmittedCount");
    const delay = reportDelta(video, previous.video, "jitterBufferDelay");
    const metric = value => Number.isFinite(value) && value >= 0 ? Math.min(65534, Math.round(value)) : 65535;
    const feedback = new DataView(new ArrayBuffer(20));
    feedback.setUint8(0, mediaVersion);
    feedback.setUint8(1, mediaKind.browserFeedback);
    session.browserFeedbackSequence = (session.browserFeedbackSequence ?? 0) + 1;
    feedback.setUint32(4, session.browserFeedbackSequence, true);
    const delivered = retransmitted > 0 ? Math.max(0, bytes - retransmitted) : bytes;
    feedback.setUint32(8, Math.min(100_000_000, Math.round(delivered * 8000 / duration)), true);
    // getStats can return the same ICE RTT for several consecutive polls.
    const rttMeasurement = pair?.responsesReceived ?? pair?.totalRoundTripTime ?? pair?.currentRoundTripTime;
    const reported = session.browserReportedRtt;
    const freshRtt = Number.isFinite(rttMeasurement) && Number.isFinite(pair?.currentRoundTripTime) &&
        (reported?.route !== route || reported?.measurement !== rttMeasurement);
    if (freshRtt) session.browserReportedRtt = { route, measurement: rttMeasurement };
    feedback.setUint16(12, metric(freshRtt ? pair.currentRoundTripTime * 1000 : NaN), true);
    feedback.setUint16(14, metric(emitted > 0 ? delay * 1000 / emitted : NaN), true);
    feedback.setUint16(16, packets >= 0 && packets + lost >= 24 ? metric(lost * 1000 / (packets + lost)) : 65535, true);
    feedback.setUint8(18, session.browserPathGeneration ?? 0);
    const localType = stats.get(pair?.localCandidateId)?.candidateType;
    const remoteType = stats.get(pair?.remoteCandidateId)?.candidateType;
    feedback.setUint8(19, localType === "relay" || remoteType === "relay" ? 2 : localType && remoteType ? 1 : 0);
    channel.send(feedback.buffer);
}

async function refreshStats(session) {
    try {
        const peer = session.peer;
        const stats = await peer.getStats();
        if (active === session && session.peer === peer) {
            sendBrowserFeedback(session, stats);
            if (!session.statsSample || performance.now() - session.statsSample.now >= 950) {
                updateConnectionInfo(session, stats);
            }
            if (session.relay) {
                await maybeCommitRelay(session);
            } else if (session.canRelay) {
                const pathKind = candidatePathKind(stats);
                if (pathKind && (pathKind === "relay") !== Boolean(session.usingRelay)) {
                    session.usingRelay = pathKind === "relay";
                    renderRelayStatus(session, session.usingRelay ? "当前已使用 TURN 中转。" : "");
                }
            }
        }
    } catch {
        // Statistics can be temporarily unavailable during ICE path changes.
    } finally {
        if (active === session) {
            session.stats = setTimeout(() => refreshStats(session), session.browserFeedbackEnabled ? 300 : 1000);
        }
    }
}

async function receiveRtcSignal(transport, message, answer, onStep) {
    if (message.type === "offer") {
        onStep?.("remote-description");
        await transport.peer.setRemoteDescription({type: "offer", sdp: message.sdp});
        onStep?.("queued-candidate");
        for (const candidate of transport.remoteCandidates.splice(0)) {
            await transport.peer.addIceCandidate(candidate);
        }
        onStep?.("create-answer");
        const description = await transport.peer.createAnswer();
        onStep?.("local-description");
        await transport.peer.setLocalDescription(description);
        answer(transport.peer.localDescription.sdp);
    } else if (message.type === "new_candidate_mid") {
        const candidate = {candidate: message.candidate, sdpMid: message.mid, usernameFragment: message.ufrag};
        if (transport.peer.remoteDescription) {
            onStep?.("remote-candidate");
            await transport.peer.addIceCandidate(candidate);
        }
        else transport.remoteCandidates.push(candidate);
    }
}

async function receiveSignal(session, message) {
    if (active !== session) return;
    switch (message.type) {
    case "relay_available":
        if (accountHosted && session.accepted && !session.viewOnly) {
            session.canRelay = true;
            renderRelayStatus(session);
        }
        break;
    case "relay_prepare":
    case "relay_direct_prepare": {
        const split = message.payload.indexOf("\n");
        if (split > 0) {
            prepareRelay(session, message.payload.slice(0, split), message.payload.slice(split + 1),
                message.type === "relay_prepare" ? "relay" : "direct");
        }
        break;
    }
    case "relay_signal": {
        const split = message.payload.indexOf("\n");
        if (split < 0) break;
        const id = message.payload.slice(0, split);
        const pending = session.relay?.id === id ? session.relay : undefined;
        const target = pending ?? (session.relayID === id ? session : undefined);
        if (!target) break;
        let stage = "signal-decode";
        try {
            await receiveRtcSignal(target, JSON.parse(message.payload.slice(split + 1)),
                sdp => sendRelaySignal(session, id, "answer", {sdp}), step => { stage = step; });
        } catch (error) {
            if (!pending) throw error;
            if (session.relay === pending) abortRelay(session, true, undefined, stage);
        }
        break;
    }
    case "relay_failed":
        if (session.relay && (!message.payload || session.relay.id === message.payload)) abortRelay(session, false);
        break;
    case "relay_commit":
        applyRelay(session, message.payload);
        break;
    case "machine_challenge": {
        if (!accountHosted || session.proofSent || !/^[A-Za-z0-9_-]{43}$/.test(message.payload)) {
            throw new Error("无效的公网认证挑战。");
        }
        const encoder = new TextEncoder();
        const key = await crypto.subtle.importKey("raw", encoder.encode(session.code), {name: "HMAC", hash: "SHA-256"}, false, ["sign"]);
        const data = encoder.encode(`p2premote:machine-access:v1\n${session.device}\n${message.payload}`);
        const mac = new Uint8Array(await crypto.subtle.sign("HMAC", key, data));
        if (active !== session) return;
        const proof = btoa(String.fromCharCode(...mac)).replaceAll("+", "-").replaceAll("/", "_").replace(/=+$/, "");
        session.proofSent = true;
        session.socket.send(JSON.stringify({type: "machine_proof", payload: `${message.payload}\n${proof}`}));
        break;
    }
    case "machine_ice":
        if (!accountHosted || !session.proofSent || session.authorizedIce) throw new Error("无效的公网中继配置。");
        session.peer.setConfiguration({iceServers: JSON.parse(message.payload)});
        session.authorizedIce = true;
        break;
    case "minirtc":
        if (!accountHosted || !session.accepted) throw new Error("媒体会话尚未授权。");
        if (!session.relayID) await receiveSignal(session, JSON.parse(message.payload));
        break;
    case "challenge": {
        if (connectionApproval || !serviceHosted || !session.code || message.version !== 1) throw new Error("无效的局域网认证挑战。");
        const proof = lanAccessProof(session.code, message.nonce, message.code_takeover === true);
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
        if (accountHosted && session.authorizedIce) {
            status.textContent = "已通过设备授权，正在建立连接…";
            break;
        }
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
        if (!(accountHosted ? session.authorizedIce && !session.accepted
            : connectionApproval ? session.waitingForApproval || session.browserProofSent
            : session.hostProof && message.hmac === session.hostProof) ||
            !(message.payload === "control" || (accountHosted && message.payload === "view"))) {
            throw new Error("无法确认被控端授权。");
        }
        session.waitingForApproval = false;
        session.accepted = true;
        session.viewOnly = message.payload === "view";
        if (lanFileControls && !accountHosted && !session.viewOnly && location.protocol === "https:" &&
            typeof message.file_token === "string" && /^[a-f0-9]{64}$/.test(message.file_token)) {
            session.fileToken = message.file_token;
            lanFileControls.hidden = false;
        }
        session.hostProof = "";
        status.textContent = "正在连接被控端…";
        clearTimeout(session.timeout);
        session.timeout = setTimeout(() => stop(session, accountHosted ? "公网媒体连接超时。" : "连接超时，请确认两台机器在同一局域网。"), 25000);
        signal(session, "join_transmission");
        break;
    case "error":
        if (!session.accepted && (accountHosted
            ? !session.authorizedIce && message.payload === "机器号或验证码不正确，或设备暂不可连接"
            : serviceHosted && !connectionApproval &&
                ["被控码错误", "连接验证码错误", "连接码错误", "本机连接码已过期"].includes(message.payload))) {
            const reason = !accountHosted && message.payload === "被控码错误" ? "连接码不正确。" : message.payload;
            promptForConnectionCode(session, reason);
            break;
        }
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
    case "new_candidate_mid":
        await receiveRtcSignal(session, message, sdp => signal(session, "answer", {sdp}));
        break;
    case "user_leave_transmission":
    case "ended":
        stop(session, message.payload || "被控端已结束会话。");
        break;
    }
}

function bindClipboard(session, channel) {
    if (!serviceHosted || session.viewOnly || session.clipboard || typeof LanClipboard !== "function") return;
    const clipboard = new LanClipboard(channel, () => session.control, desktopStage, (key, controlHeld) => {
        if (active !== session || session.control?.readyState !== "open") return;
        if (!controlHeld) sendInput(input.keyDown, keys.ControlLeft);
        sendInput(input.keyDown, keys[key]);
        sendInput(input.keyUp, keys[key]);
        if (!controlHeld) sendInput(input.keyUp, keys.ControlLeft);
    });
    session.clipboard = clipboard;
    if (typeof LanFileClipboard === "function") {
        session.fileClipboard = new LanFileClipboard({
            workspace,
            sendPacket: (type, payload) => clipboard.sendRaw("file-clipboard", type, payload),
            getChannel: () => clipboard.channel,
            showNotice: msg => clipboard.showNotice(msg),
            getLocalBaselineText: () => clipboard.lastSyncedText,
            refreshLocalBaseline: () => clipboard.refreshBaseline(),
        });
        clipboard.attachFileClipboard(session.fileClipboard);
    }
}

function bindControl(session, channel, peer) {
    const current = () => active === session && session.peer === peer;
    channel.binaryType = "arraybuffer";
    channel.onmessage = ({data}) => { if (current()) receiveControl(session, data); };
    channel.onopen = () => {
        if (!current()) return;
        if (!session.viewOnly) sendMediaCapabilities(session);
        startDesktop(session);
    };
    channel.onclose = () => { if (current()) primaryPathLost(session, "键鼠通道已关闭。"); };
}

async function connectDesktop({ device, code, save, saveOnCodeRetry }) {
    if (active || codeRetry || start?.disabled) return;
    if (start) start.disabled = true;
    status.textContent = "正在验证连接…";
    const browserIdentity = connectionApproval ? await loadLanBrowserIdentity().catch(() => undefined) : undefined;
    let peer, socket;
    try {
        peer = new RTCPeerConnection({ iceServers: [] });
        socket = new WebSocket((location.protocol === "https:" ? "wss://" : "ws://") +
            location.host + (accountHosted ? "/signal/web" : "/signal"));
    } catch {
        peer?.close();
        if (start) start.disabled = false;
        status.textContent = "浏览器无法建立远控连接。";
        if (accountHosted) window.dispatchEvent(new Event("web-device-ended"));
        return;
    }
    const session = { peer, socket, device, code, save, saveOnCodeRetry, browserIdentity, remoteCandidates: [], sequence: 0, mediaSequence: 0 };
    active = session;
    delete qualityStatus.dataset.tone;
    qualityStatus.textContent = "探测画质能力…";
    if (codeField) codeField.value = "";
    session.timeout = setTimeout(() => stop(session, accountHosted ? "公网连接超时。" : "连接超时，请确认两台机器在同一局域网。"), 25000);
    if (accountHosted) {
        socket.onopen = () => socket.send(JSON.stringify({type: "join_machine_browser", payload: device}));
    } else if (connectionApproval) {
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
        if (session.peer !== peer || !candidate?.candidate) return;
        signal(session, "new_candidate_mid", {
            candidate: candidate.candidate, mid: candidate.sdpMid, ufrag: candidate.usernameFragment,
        });
    };
    peer.onconnectionstatechange = () => {
        // A public offer can receive relay candidates after the initial ICE check.
        if (session.peer === peer && peer.connectionState === "failed" && (!accountHosted || session.mediaStarted)) {
            primaryPathLost(session, "WebRTC 连接失败。");
        }
    };
    peer.ondatachannel = ({ channel }) => {
        if (active !== session || session.peer !== peer) return;
        if (channel.label === "plugin") {
            bindClipboard(session, channel);
            return;
        }
        if (channel.label !== "ping-pong" || session.control) return;
        session.control = channel;
        bindControl(session, channel, peer);
    };
    peer.ontrack = ({ track }) => {
        if (active !== session || session.peer !== peer) return;
        if (track.kind === "audio") {
            session.audioTrack = track;
            if (session.mediaStarted) syncDesktopAudio(session);
            return;
        }
        if (track.kind !== "video") return;
        desktop.srcObject = new MediaStream([track]);
        desktop.play().catch(() => stop(session, "浏览器无法播放视频。"));
    };
    session.heartbeat = setInterval(() => sendInput(input.heartbeat), 150);
}

retryCodeDialog.addEventListener("submit", event => {
    event.preventDefault();
    if (!codeRetry) return;
    const code = accountHosted ? newCodeField.value : newCodeField.value.trim();
    if (!(accountHosted ? /^[!-~]{8,64}$/ : /^[!-~]{6,64}$/).test(code)) {
        retryCodeError.textContent = accountHosted ? "请输入 8 至 64 位连接码。" : "请输入 6 至 64 位连接码。";
        retryCodeError.hidden = false;
        newCodeField.focus();
        return;
    }
    const retry = codeRetry;
    codeRetry = undefined;
    newCodeField.value = "";
    retryCodeDialog.close();
    connectDesktop({...retry, code});
});
newCodeField.addEventListener("input", () => { retryCodeError.hidden = true; });
retryCodeDialog.addEventListener("cancel", event => {
    event.preventDefault();
    dismissCodeRetry();
});
document.querySelector("#cancel-retry-code").addEventListener("click", dismissCodeRetry);

if (accountHosted) {
    window.addEventListener("web-device-connect", event => connectDesktop(event.detail));
} else {
    form.addEventListener("submit", event => {
        event.preventDefault();
        const code = codeField.value.trim();
        if (!connectionApproval && (serviceHosted ? code.length < 6 || code.length > 64 : !/^[0-9a-f]{64}$/i.test(code))) {
            status.textContent = serviceHosted ? "请输入客户端中的 6～64 位局域网验证码。" : "请输入测试服务生成的 64 位验证码。";
            return;
        }
        connectDesktop({ code });
    });
}

desktop.addEventListener("playing", () => {
    if (desktop.controls) {
        desktop.controls = false;
        if (active?.mediaStarted) renderRelayStatus(active);
    }
    startDesktop(active);
});
disconnect.addEventListener("click", () => stop(active, "已断开。"));
toolbarToggle.addEventListener("click", () => setToolbarExpanded(toolbarControls.hidden));
controlCenter.addEventListener("click", () => {
    setQualityPanelOpen(qualityPanel.hidden);
    if (!qualityPanel.hidden && controlCenter.matches(":focus-visible")) {
        qualityPanel.querySelector("button:enabled").focus({preventScroll: true});
    }
});
function closeQualityPanel() {
    setQualityPanelOpen(false);
    controlCenter.focus({preventScroll: true});
}
document.querySelector("#close-quality").addEventListener("click", closeQualityPanel);
showConnectionInfo.addEventListener("change", () => { network.hidden = desktopStage.hidden || !showConnectionInfo.checked; });
document.addEventListener("pointerdown", event => {
    if (active && !desktopStage.contains(event.target)) active.keyboardActive = false;
    if (!qualityPanel.hidden && !sessionTools.contains(event.target)) setQualityPanelOpen(false);
});
sessionTools.addEventListener("keydown", event => {
    if (event.key === "Escape" && !qualityPanel.hidden) {
        event.preventDefault();
        closeQualityPanel();
    }
});
relayStart.addEventListener("click", () => {
    const session = active;
    if (!session?.canRelay || !session.mediaStarted || session.relay) return;
    const mode = session.usingRelay ? "direct" : "relay";
    const timeoutMs = mode === "relay" ? 18_000 : 12_000;
    session.relay = {
        mode,
        committing: false,
        timeout: setTimeout(() => {
            if (active === session) abortRelay(session, true, undefined, session.relay?.waitReason ?? "timeout");
        }, timeoutMs),
    };
    renderRelayStatus(session, mode === "relay"
        ? "正在建立中转，当前连接继续使用…"
        : "正在切回直连，当前中转保持运行…");
    sendRelayMessage(session, mode === "relay" ? "relay_start" : "relay_stop", viewerRevision);
});
qualityMode.addEventListener("click", event => {
    const button = event.target.closest(".preset-btn");
    if (!button || button.disabled || !active) return;
    const mode = button.dataset.mode;
    const current = currentMediaDesired(active);
    if (current.mode === mode) return;
    requestMediaSettings(active, { ...current, mode, mbps: Number(customBitrate.value) });
});
frameRate.addEventListener("click", event => {
    const button = event.target.closest(".seg-btn");
    if (!button || button.disabled || !active) return;
    const fps = Number(button.dataset.fps);
    const current = currentMediaDesired(active);
    if (current.fps === fps) return;
    requestMediaSettings(active, { ...current, fps });
});
videoColor.addEventListener("click", event => {
    const button = event.target.closest(".seg-btn");
    if (!button || button.disabled || !active) return;
    const color = Number(button.dataset.color);
    const current = currentMediaDesired(active);
    if (current.color === color) return;
    requestMediaSettings(active, { ...current, color });
});
customBitrate.addEventListener("input", () => {
    customValue.value = customBitrate.value + " Mbps";
});
customBitrate.addEventListener("change", () => {
    if (!active) return;
    requestMediaSettings(active, {
        ...currentMediaDesired(active),
        mode: "custom",
        mbps: Number(customBitrate.value),
    });
});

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
    fullscreenLabel.textContent = label;
    fullscreen.title = label;
    fullscreen.setAttribute("aria-label", label);
    fullscreen.setAttribute("aria-pressed", String(Boolean(document.fullscreenElement)));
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
    if (active?.viewOnly || desktop.controls) return;
    const button = [1, 3, 2][event.button];
    if (!button || !position(event, false)) return;
    active?.clipboard?.releasePendingCopy();
    active?.clipboard?.cancelPaste();
    event.preventDefault();
    desktopStage.focus({ preventScroll: true });
    desktop.setPointerCapture(event.pointerId);
    pointer(event, input.press, button);
});
desktop.addEventListener("pointerup", event => {
    const button = [1, 3, 2][event.button];
    if (button === 1 && event.isTrusted && desktop.hasPointerCapture(event.pointerId) &&
        active?.control?.readyState === "open" && !active.viewOnly) active.clipboard?.expectMenuCopy();
    if (button) pointer(event, input.release, button);
});
desktop.addEventListener("wheel", event => {
    const point = position(event, false);
    if (!point || !event.deltaY) return;
    sendInput(input.wheel, -Math.sign(event.deltaY) * 120, ...point);
    event.preventDefault();
}, { passive: false });
desktop.addEventListener("contextmenu", event => event.preventDefault());
desktop.addEventListener("pointercancel", resetDesktopInput);
desktopStage.addEventListener("focus", () => {
    // Chrome can otherwise resume composition at the previous local editor's caret.
    document.getSelection()?.removeAllRanges();
});
desktopStage.addEventListener("focusout", event => {
    // Native paste temporarily moves focus inside the stage while Ctrl is held.
    if (!desktopStage.contains(event.relatedTarget)) resetDesktopInput();
});
document.addEventListener("focusin", event => {
    if (active) active.keyboardActive = desktopStage.contains(event.target);
});
function leaveDesktop() {
    if (active) active.keyboardActive = false;
    resetDesktopInput();
}
window.addEventListener("blur", leaveDesktop);
window.addEventListener("pagehide", () => { if (active) stop(active, "已断开。"); });
document.addEventListener("visibilitychange", () => { if (document.hidden) leaveDesktop(); });

function desktopKey(event) {
    const session = active;
    if (event.defaultPrevented || session?.control?.readyState !== "open" || session.viewOnly ||
        desktopStage.hidden || desktop.controls || document.hidden || !document.hasFocus()) return;

    // Process/229 and composing events can still carry a valid physical code.
    // Never forward the local IME's composed text as a second input.
    const down = event.type === "keydown";
    const scan = keys[event.code];
    if (!scan) return;
    if (event.target === document.body) {
        // Only reclaim unowned focus after the user entered this session's stage.
        if (!down || !session.keyboardActive || document.activeElement !== document.body ||
            !qualityPanel.hidden || retryCodeDialog.open) return;
        desktopStage.focus({preventScroll: true});
    }
    if (!desktopStage.contains(document.activeElement)) return;
    if (session.clipboard?.handleKey(event)) return;
    event.preventDefault();
    const pressed = session.pressedKeys ??= new Set();
    if (down) {
        pressed.add(scan);
    } else if (!pressed.delete(scan)) {
        return;
    }
    sendInput(down ? input.keyDown : input.keyUp, scan);
}

desktopStage.addEventListener("keydown", desktopKey);
desktopStage.addEventListener("keyup", desktopKey);
window.addEventListener("keydown", event => {
    if (event.target === document.body) desktopKey(event);
});

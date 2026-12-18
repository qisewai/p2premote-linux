const clipboardTextLimit = 60 * 1024;
const pluginFrameLimit = 64 * 1024;
const clipboardChannelRetryMs = 3000;
const clipboardHandshakeTimeoutMs = 6000;
const pasteInputTimeoutMs = 500;
const copyArmTimeoutMs = 400;
const copyResultTimeoutMs = 2500;
const menuCopyWindowMs = 1500;
const clipboardDockHideDelayMs = 350;
const clipboardCopyHint = "文字已收到，可在左侧剪贴板点「复制到本机」。";
const clipboardEncoder = new TextEncoder();
const clipboardDecoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });
const clipboardPluginId = clipboardEncoder.encode("clipboard-sync");

function fitsClipboardText(text) {
    return !!text && text.length <= clipboardTextLimit && !text.includes("\0") &&
        clipboardEncoder.encode(text).length <= clipboardTextLimit;
}

function encodePluginPacket(id, type, payload = "") {
    const idBytes = id instanceof Uint8Array ? id : clipboardEncoder.encode(id);
    const tag = clipboardEncoder.encode(type);
    const body = payload instanceof Uint8Array ? payload
        : payload instanceof ArrayBuffer ? new Uint8Array(payload)
        : clipboardEncoder.encode(String(payload));
    const total = 8 + idBytes.length + tag.length + body.byteLength;
    if (total > pluginFrameLimit) return null;
    const bytes = new Uint8Array(total);
    bytes.set([1, idBytes.length, tag.length]);
    new DataView(bytes.buffer).setUint32(4, body.byteLength, true);
    bytes.set(idBytes, 8);
    bytes.set(tag, 8 + idBytes.length);
    bytes.set(body, 8 + idBytes.length + tag.length);
    return bytes.buffer;
}

function decodePluginPacket(data) {
    if (!(data instanceof ArrayBuffer) || data.byteLength < 8 || data.byteLength > pluginFrameLimit) return;
    const bytes = new Uint8Array(data);
    const typeStart = 8 + bytes[1];
    const bodyStart = typeStart + bytes[2];
    if (bytes[0] !== 1 || !bytes[1] || bytes[1] > 32 || bytes[2] < 1 || bytes[2] > 32 || bytes[3] !== 0 ||
        bodyStart + new DataView(data).getUint32(4, true) !== bytes.length) return;
    try {
        return {
            id: clipboardDecoder.decode(bytes.subarray(8, typeStart)),
            type: clipboardDecoder.decode(bytes.subarray(typeStart, bodyStart)),
            payloadBytes: bytes.subarray(bodyStart),
        };
    } catch { return; }
}

function extractClipboardFiles(dataTransfer) {
    const files = [];
    if (dataTransfer?.items) {
        for (const item of dataTransfer.items) {
            if (item.kind !== "file") continue;
            const file = item.getAsFile?.();
            if (file) files.push(file);
        }
    } else if (dataTransfer?.files?.length) {
        files.push(...dataTransfer.files);
    }
    return files;
}

// The native plugin protocol uses an eight-byte header followed by ID, type and payload.
function clipboardPacket(type, payload) {
    return encodePluginPacket(clipboardPluginId, type, payload);
}

function readClipboardPacket(data) {
    const packet = decodePluginPacket(data);
    if (!packet || packet.id !== "clipboard-sync") return;
    try {
        return { type: packet.type, payload: clipboardDecoder.decode(packet.payloadBytes) };
    } catch { return; }
}

class LanClipboard {
    constructor(channel, controlChannel, input, sendShortcut) {
        this.pluginChannel = channel;
        this.controlChannel = controlChannel;
        this.input = input;
        this.pasteTarget = input.querySelector("#paste-target");
        this.sendShortcut = sendShortcut;
        this.controls = new Set();
        this.sequence = 0;
        this.preferRemotePaste = false;
        this.fileClipboard = null;
        this.emptyCopyTimer = null;
        this.listeners = new AbortController();
        const options = { signal: this.listeners.signal };
        this.dock = document.querySelector("#file-clipboard-dock");
        this.dockPanel = document.querySelector("#file-clipboard-controls");
        this.toggleButton = document.querySelector("#file-clip-toggle");
        this.dockCount = document.querySelector("#file-clip-count");
        this.dockDot = document.querySelector("#clip-dock-dot");
        this.dockBadge = document.querySelector("#clip-dock-badge");
        this.tabsWrap = document.querySelector("#clip-tabs");
        this.filesTab = document.querySelector("#clip-tab-files");
        this.textTab = document.querySelector("#clip-tab-text");
        this.filesTabCount = document.querySelector("#file-clip-tab-count");
        this.textTabDot = document.querySelector("#text-clip-tab-dot");
        this.filesPane = document.querySelector("#file-clipboard-pane");
        this.charCount = document.querySelector("#clipboard-char-count");
        this.panel = document.querySelector("#clipboard-controls");
        this.text = document.querySelector("#clipboard-text");
        this.sendButton = document.querySelector("#clipboard-send");
        this.readButton = document.querySelector("#clipboard-read");
        this.copyButton = document.querySelector("#clipboard-copy");
        this.status = document.querySelector("#clipboard-status");
        this.notice = document.querySelector("#clipboard-notice");
        this.hideTimer = null;
        this.activeTab = "text";
        this.pendingTextHint = false;
        this.unavailable = false;
        if (this.filesTab) this.filesTab.hidden = true;
        if (this.filesPane) this.filesPane.hidden = true;
        if (this.tabsWrap) this.tabsWrap.hidden = true;
        if (this.dock) this.dock.hidden = false;
        this.bindDockEvents(options);
        this.setActiveTab("text");
        this.status.textContent = "正在连接剪贴板插件…";
        this.updateButtons();

        this.hello = setInterval(() => this.probe(), 1000);
        this.bind(channel);

        this.sendButton.addEventListener("click", () => this.request("write_text", this.text.value), options);
        this.readButton.addEventListener("click", () => this.request("read_text"), options);
        this.copyButton.addEventListener("click", () => this.copyLocal(this.text.value), options);
        this.text.addEventListener("input", () => this.updateButtons(), options);
        input.addEventListener("paste", event => {
            if (!event.isTrusted) return;
            event.preventDefault();
            this.endPasteCapture();
            if (!(this.ready || this.fileClipboard?.ready) || !this.desktopFocused()) return;
            const attempt = this.localPaste;
            if (attempt?.handled) return;
            const pastedFiles = extractClipboardFiles(event.clipboardData);
            const text = event.clipboardData?.getData("text/plain") ?? "";
            const html = event.clipboardData?.getData("text/html") ?? "";
            if (pastedFiles.length && this.fileClipboard?.ready && (!text || !html)) {
                this.finishLocalPaste(attempt);
                this.fileClipboard.offerFromPaste(pastedFiles, () => {
                    this.pasteConfirmed = true;
                    this.flushPaste();
                });
                return;
            }
            if (!text && (this.fileClipboard?.hasExplicitLocalOffer() || this.fileClipboard?.hasRemoteOffer())) {
                this.finishLocalPaste(attempt);
                this.pasteConfirmed = true;
                this.flushPaste();
                return;
            }
            if (attempt) attempt.sawPasteEvent = true;
            if (text || !attempt?.reading) this.acceptLocalPaste(attempt, text);
        }, options);
        if (window.isSecureContext && navigator.clipboard?.readText && navigator.permissions) {
            navigator.permissions.query({ name: "clipboard-read" }).then(permission => {
                if (this.listeners.signal.aborted) return;
                this.readPermission = permission;
            }).catch(() => {});
        }
    }

    bind(channel) {
        this.channel = channel;
        this.helloStarted = performance.now();
        const options = { signal: this.listeners.signal };
        channel.binaryType = "arraybuffer";
        channel.addEventListener("message", event => {
            if (channel === this.channel) this.receive(event.data);
        }, options);
        channel.addEventListener("open", () => {
            if (channel === this.channel) {
                this.probe();
                this.fileClipboard?.onChannelChange();
            }
        }, options);
        channel.addEventListener("close", () => {
            if (channel === this.channel && (this.receivedHandshake || !this.useControlChannel())) this.close();
        }, options);
        this.send("manual_hello", "1");
        this.fileClipboard?.onChannelChange();
    }

    bindDockEvents(options) {
        if (!this.dock || !this.dockPanel || !this.toggleButton) return;
        const scheduleHide = () => {
            clearTimeout(this.hideTimer);
            if (this.dockPanel.hidden) return;
            this.hideTimer = setTimeout(() => {
                const editingText = this.dock.contains(document.activeElement) &&
                    document.activeElement.matches("textarea, input");
                if (!this.dock.matches(":hover") && !this.dock.querySelector(":focus-visible") && !editingText) {
                    this.setDockOpen(false);
                }
            }, clipboardDockHideDelayMs);
        };
        this.dock.addEventListener("pointerenter", () => {
            clearTimeout(this.hideTimer);
            this.hideTimer = null;
        }, options);
        this.toggleButton.addEventListener("click", () => this.setDockOpen(this.dockPanel.hidden), options);
        this.dock.querySelector("#close-clipboard")?.addEventListener("click", () => {
            this.setDockOpen(false);
            this.toggleButton.focus({preventScroll: true});
        }, options);
        this.dock.addEventListener("pointerleave", event => {
            if (event.pointerType !== "touch") scheduleHide();
        }, options);
        this.dock.addEventListener("focusout", event => {
            if (!this.dock.contains(event.relatedTarget)) scheduleHide();
        }, options);
        this.dock.addEventListener("keydown", event => {
            if (event.key !== "Escape" || this.dockPanel.hidden) return;
            event.preventDefault();
            this.toggleButton.focus();
            this.setDockOpen(false);
        }, options);
        document.addEventListener("pointerdown", event => {
            if (!this.dockPanel.hidden && !this.dock.contains(event.target)) this.setDockOpen(false);
        }, options);
        this.filesTab?.addEventListener("click", () => this.setActiveTab("files"), options);
        this.textTab?.addEventListener("click", () => this.setActiveTab("text"), options);
        this.tabsWrap?.addEventListener("keydown", event => {
            if (!this.fileClipboard) return;
            let next;
            if (event.key === "ArrowLeft" || event.key === "ArrowRight") {
                next = this.activeTab === "files" ? "text" : "files";
            } else if (event.key === "Home") {
                next = "files";
            } else if (event.key === "End") {
                next = "text";
            }
            if (!next) return;
            event.preventDefault();
            this.setActiveTab(next);
            (next === "files" ? this.filesTab : this.textTab)?.focus();
        }, options);
    }

    setDockOpen(open) {
        clearTimeout(this.hideTimer);
        this.hideTimer = null;
        if (this.dockPanel) this.dockPanel.hidden = !open;
        if (this.toggleButton) this.toggleButton.setAttribute("aria-expanded", String(open));
        if (open && this.activeTab === "text") {
            this.pendingTextHint = false;
            this.updateDockSummary();
        }
    }

    setActiveTab(tab) {
        const target = tab === "files" && this.fileClipboard ? "files" : "text";
        this.activeTab = target;
        const filesActive = target === "files";
        if (this.filesTab) {
            this.filesTab.setAttribute("aria-selected", String(filesActive));
            this.filesTab.tabIndex = filesActive ? 0 : -1;
        }
        if (this.textTab) {
            this.textTab.setAttribute("aria-selected", String(!filesActive));
            this.textTab.tabIndex = filesActive ? -1 : 0;
        }
        if (this.filesPane) this.filesPane.hidden = !filesActive;
        if (this.panel) this.panel.hidden = filesActive;
        if (!filesActive && this.dockPanel && !this.dockPanel.hidden) {
            this.pendingTextHint = false;
        }
        this.updateDockSummary();
    }

    hintTab(tab) {
        if (this.dockPanel?.hidden) this.setActiveTab(tab);
    }

    attachFileClipboard(fileClipboard) {
        this.fileClipboard = fileClipboard;
        if (fileClipboard) {
            fileClipboard.onStateChange = info => this.onFileClipboardStateChange(info);
            if (this.filesTab) this.filesTab.hidden = false;
            if (this.tabsWrap) this.tabsWrap.hidden = false;
            this.setActiveTab("files");
            if (this.channel?.readyState === "open") {
                fileClipboard.onChannelChange();
            }
        }
        this.updateDockSummary();
    }

    onFileClipboardStateChange(info) {
        if (info?.remoteOfferArrived) {
            this.remoteClipboardChanged();
            this.hintTab("files");
        }
        this.updateDockSummary();
    }

    desktopFocused() {
        return !document.hidden && document.hasFocus() && this.input.contains(document.activeElement);
    }

    remoteClipboardChanged() {
        if (!this.desktopFocused()) return;
        // A remote copy can include formats the browser cannot mirror, or its
        // clipboard write may be denied. Keep pastes on that desktop until blur.
        this.preferRemotePaste = true;
        if (this.localPaste) this.finishLocalPaste(this.localPaste);
    }

    expectMenuCopy() {
        // Only a recent action on the focused remote desktop may trigger a read.
        if (this.ready && this.desktopFocused()) {
            this.menuCopyUntil = performance.now() + menuCopyWindowMs;
        }
    }

    onTextClipboardChanged() {
        this.remoteClipboardChanged();
        const recent = performance.now() < this.menuCopyUntil;
        this.menuCopyUntil = 0;
        if (this.pending?.autoCopy) this.finish();
        if (!this.desktopFocused() || !navigator.userActivation?.isActive) return;

        // Input and plugin traffic can arrive out of order. If Ctrl+C
        // reached the host before watch_copy, only a change notice arrives.
        const copy = this.pending;
        if (copy?.type === "watch_copy" && copy.sent && !copy.focusLost) {
            this.finish();
            if (copy.paste) {
                this.pasteConfirmed = true;
                this.flushPaste();
            }
        } else if (copy || !recent) return;
        this.request("read_text", "", { autoCopy: true });
    }

    updateDockSummary() {
        const count = this.fileClipboard?.getRemoteFileCount?.() || 0;
        const hasLocal = Boolean(this.fileClipboard?.hasLocalOffer?.());
        if (this.dockCount) {
            this.dockCount.textContent = count ? String(count) : "";
            this.dockCount.hidden = !count;
        }
        if (this.filesTabCount) {
            this.filesTabCount.textContent = count ? String(count) : "";
            this.filesTabCount.hidden = !count;
        }
        if (this.textTabDot) {
            this.textTabDot.hidden = !this.text.value;
        }
        if (this.dockDot) {
            this.dockDot.hidden = count > 0 || !(this.pendingTextHint || hasLocal);
        }
        if (this.toggleButton) {
            this.toggleButton.setAttribute("aria-label", count ? `剪贴板，${count} 个文件` : "剪贴板");
        }
        if (this.dockBadge) {
            let label = "连接中";
            let tone = "";
            if (this.fileClipboard) {
                if (this.ready && this.fileClipboard.ready) {
                    label = "已就绪";
                    tone = "ready";
                } else if (this.ready && !this.fileClipboard.ready) {
                    label = "文本就绪";
                    tone = "ready";
                } else if (!this.ready && this.fileClipboard.ready) {
                    label = "文件就绪";
                    tone = "ready";
                } else if (this.unavailable) {
                    label = "不可用";
                    tone = "warn";
                }
            } else if (this.ready) {
                label = "已就绪";
                tone = "ready";
            } else if (this.unavailable) {
                label = "不可用";
                tone = "warn";
            }
            this.dockBadge.textContent = label;
            if (tone) this.dockBadge.dataset.tone = tone;
            else delete this.dockBadge.dataset.tone;
        }
    }

    finishLocalPaste(attempt) {
        this.endPasteCapture();
        clearTimeout(this.pasteEventTimer);
        if (attempt) {
            attempt.handled = true;
            attempt.reading = false;
        }
        this.localPaste = undefined;
    }

    sendRaw(pluginId, type, payload, maxBuffered = 512 * 1024) {
        if (!this.channel || this.channel.readyState !== "open" || this.channel.bufferedAmount > maxBuffered) return false;
        const frame = encodePluginPacket(pluginId, type, payload);
        if (!frame) return false;
        try {
            this.channel.send(frame);
            return true;
        } catch { return false; }
    }

    showNotice(message) {
        clearTimeout(this.noticeTimer);
        this.notice.textContent = message;
        this.noticeTimer = setTimeout(() => { this.notice.textContent = ""; }, 3500);
    }

    async refreshBaseline() {
        if (this.readPermission?.state !== "granted" || !navigator.clipboard?.readText) return;
        try {
            const text = await navigator.clipboard.readText();
            if (fitsClipboardText(text)) this.lastSyncedText = text.replace(/\r\n/g, "\n");
        } catch {}
    }

    useControlChannel() {
        const control = this.controlChannel();
        if (this.channel !== this.pluginChannel || control?.readyState !== "open") return false;
        this.status.textContent = "正在通过控制通道重试剪贴板连接…";
        this.bind(control);
        return true;
    }

    probe() {
        if (this.ready) return;
        const elapsed = performance.now() - this.helloStarted;
        if (!this.receivedHandshake && elapsed >= clipboardChannelRetryMs && this.useControlChannel()) return;
        if (!this.receivedHandshake && elapsed >= clipboardHandshakeTimeoutMs) {
            this.status.textContent = "未收到被控端剪贴板插件的就绪回复，正在重试。";
        }
        this.send("manual_hello", "1");
    }

    send(type, payload) {
        if (this.channel.readyState !== "open" || this.channel.bufferedAmount > pluginFrameLimit) return false;
        try {
            this.channel.send(clipboardPacket(type, payload));
            return true;
        } catch { return false; }
    }

    request(type, text = "", { paste = false, autoCopy = false } = {}) {
        if (type === "write_text" && !fitsClipboardText(text)) {
            this.report("请输入 60 KiB 以内的纯文本。", paste);
            return;
        }
        if (this.pending?.autoCopy) this.finish();
        if (this.pending) return this.report("正在处理上一次剪贴板操作。", paste);
        this.menuCopyUntil = 0;
        this.sequence = this.sequence % 0xffffffff + 1;
        const id = String(this.sequence);
        if (!this.ready || !this.send(type, type === "write_text" ? id + "\n" + text : id)) {
            this.report("剪贴板暂不可用。", paste);
            return;
        }
        const request = { id, type, text, paste, autoCopy };
        request.timer = setTimeout(() => {
            if (type === "watch_copy") {
                this.releasePendingCopy();
            } else {
                this.finish();
                if (!autoCopy) this.report("剪贴板操作超时。", request.paste);
            }
        }, type === "watch_copy" ? copyArmTimeoutMs : 5000);
        this.pending = request;
        this.updateButtons();
        return true;
    }

    endPasteCapture() {
        if (this.pasteTarget.hidden) return;
        if (document.activeElement === this.pasteTarget) this.input.focus({preventScroll: true});
        this.pasteTarget.hidden = true;
        this.pasteTarget.value = "";
    }

    beginLocalPaste() {
        this.pasteKey = true;
        clearTimeout(this.pasteEventTimer);
        const attempt = { reading: this.readPermission?.state === "granted" };
        this.localPaste = attempt;
        // Only the browser's native paste needs an editable destination. Never
        // leave the IME attached to it while waiting for a plugin response.
        this.pasteTarget.hidden = false;
        this.pasteTarget.focus({preventScroll: true});
        this.pasteEventTimer = setTimeout(() => {
            this.endPasteCapture();
            this.localPaste = undefined;
            if (!attempt.handled) this.report("浏览器未收到粘贴内容。可在左侧剪贴板重试。", true);
        }, pasteInputTimeoutMs);
        if (attempt.reading) this.readLocalPaste(attempt);
    }

    async readLocalPaste(attempt) {
        let text;
        try { text = await navigator.clipboard.readText(); }
        catch { }
        attempt.reading = false;
        if (text || attempt.sawPasteEvent) this.acceptLocalPaste(attempt, text);
    }

    acceptLocalPaste(attempt, text) {
        if (attempt) {
            if (this.localPaste !== attempt || attempt.handled) return;
            attempt.handled = true;
        }
        // Both the browser paste event and readText() can win the race.
        // Re-sending identical text would discard newer or richer host formats.
        if (this.preferRemotePaste || (text && text.replace(/\r\n/g, "\n") === this.lastSyncedText)) {
            this.pasteConfirmed = true;
            this.flushPaste();
            return;
        }
        if (!text) {
            this.report("这次粘贴没有可用的纯文本。请先复制文字再试。", true);
            return;
        }
        this.request("write_text", text, { paste: true });
    }

    receive(data) {
        const raw = decodePluginPacket(data);
        if (!raw) return;
        if (raw.id === "file-clipboard") {
            this.fileClipboard?.receive(raw);
            return;
        }
        if (raw.id !== "clipboard-sync") return;
        let payload;
        try { payload = clipboardDecoder.decode(raw.payloadBytes); } catch { return; }
        const type = raw.type;
        if (type === "manual_ready" && payload === "1") {
            this.receivedHandshake = true;
            this.unavailable = false;
            this.ready = true;
            this.status.textContent = this.copySupported ? "在远控画面按 Ctrl+C 或 Ctrl+V 同步纯文本。"
                : "可以在远控画面按 Ctrl+V 粘贴纯文本。";
            this.updateButtons();
            return;
        }
        if (type === "copy_supported" && payload === "1" && this.ready) {
            this.copySupported = true;
            this.status.textContent = "在远控画面按 Ctrl+C 或 Ctrl+V 同步纯文本。";
            return;
        }
        if (type === "clipboard_changed" && !payload && this.ready) {
            this.onTextClipboardChanged();
            return;
        }
        if (type === "unavailable") {
            this.receivedHandshake = true;
            this.unavailable = true;
            const paste = this.pending?.paste;
            this.releasePendingCopy();
            this.ready = false;
            this.copySupported = false;
            this.menuCopyUntil = 0;
            this.preferRemotePaste = false;
            this.lastSyncedText = undefined;
            this.cancelPaste();
            this.finish();
            const reason = payload === "desktop_locked" ? "被控屏幕已锁定。"
                : payload === "plugin_disabled" ? "被控端剪贴板插件已停用。" : "被控端剪贴板暂不可用。";
            this.report(reason, paste);
            return;
        }
        const request = this.pending;
        if (!request || !payload.startsWith(request.id + "\n")) return;
        const value = payload.slice(request.id.length + 1);
        if (type === "copy_armed" && request.type === "watch_copy" && !value) {
            this.releasePendingCopy();
        } else if (type === "text_result" && (request.autoCopy || (request.type === "watch_copy" && request.sent)) &&
                   clipboardEncoder.encode(value).length <= clipboardTextLimit && !value.includes("\0")) {
            this.finish();
            if (request.autoCopy && (!value || !this.desktopFocused())) return;
            if (request.paste) {
                // A file, image or large selection can have an empty text result.
                this.pasteConfirmed = true;
                this.flushPaste();
            }
            if (!value) {
                if (this.fileClipboard?.hadRecentRemoteOffer(1500)) return;
                if (this.fileClipboard?.ready) {
                    clearTimeout(this.emptyCopyTimer);
                    this.fileClipboard.armRemoteOfferWait(() => {
                        clearTimeout(this.emptyCopyTimer);
                        this.emptyCopyTimer = null;
                    });
                    this.emptyCopyTimer = setTimeout(() => {
                        this.emptyCopyTimer = null;
                        this.fileClipboard?.disarmRemoteOfferWait();
                        if (!this.fileClipboard?.hadRecentRemoteOffer(1500)) {
                            this.report("被控端没有复制可同步的纯文本。", true);
                        }
                    }, 180);
                    return;
                }
                this.report("被控端没有复制可同步的纯文本。", true);
                return;
            }
            this.text.value = value;
            this.updateButtons();
            if (request.focusLost) {
                this.pendingTextHint = true;
                this.hintTab("text");
                this.updateDockSummary();
                this.report(clipboardCopyHint, true);
            } else {
                this.copyLocal(value, true);
            }
        } else if (type === "text_written" && request.type === "write_text" && !value) {
            this.finish();
            this.fileClipboard?.clearExplicitFlag();
            this.lastSyncedText = request.text.replace(/\r\n/g, "\n");
            this.status.textContent = "已写入被控端剪贴板。";
            this.pasteConfirmed = request.paste;
            this.flushPaste();
        } else if (type === "text_result" && request.type === "read_text" && clipboardEncoder.encode(value).length <= clipboardTextLimit) {
            this.finish();
            this.setActiveTab("text");
            this.text.value = value;
            this.updateButtons();
            this.text.focus();
            this.text.select();
            this.status.textContent = value ? "文字已选中，按 Ctrl+C 复制。" : "被控端剪贴板没有可读取的纯文本。";
        } else if (type === "text_error") {
            if (request.type === "watch_copy") {
                this.releasePendingCopy();
                this.finish();
                this.report("自动读取被控端剪贴板失败。", true);
                return;
            }
            this.finish();
            if (!request.autoCopy) this.report(request.type === "read_text" ? "读取被控端剪贴板失败。" : "写入被控端剪贴板失败。", request.paste);
        }
    }

    handleKey(event) {
        this.endPasteCapture();
        const down = event.type === "keydown";
        if (down) this.menuCopyUntil = 0;
        if (event.code === "ControlLeft" || event.code === "ControlRight") {
            if (down) this.controls.add(event.code);
            else this.controls.delete(event.code);
            return false;
        }
        if (event.code === "KeyC" && this.copyKey) {
            if (!down) this.copyKey = false;
            event.preventDefault();
            return true;
        }
        if (event.code === "KeyV" && this.pasteKey) {
            if (!down) {
                this.pasteKey = false;
                this.flushPaste();
            } else event.preventDefault();
            return true;
        }
        const shortcut = down && event.ctrlKey && !event.altKey && !event.shiftKey && !event.metaKey;
        const paste = shortcut && event.code === "KeyV";
        const anyReady = this.ready || this.fileClipboard?.ready;
        if (shortcut && event.isTrusted && (event.code === "KeyC" || event.code === "KeyX")) {
            this.remoteClipboardChanged();
            if (event.code === "KeyX" || !this.copySupported) this.expectMenuCopy();
        }
        if (paste && event.isTrusted && anyReady) {
            const copy = this.pending?.type === "watch_copy" ? this.pending : undefined;
            if (copy?.focusLost) this.finish();
            else if (copy || this.preferRemotePaste || this.localWrite?.fromRemote) {
                this.pasteKey = true;
                if (copy) copy.paste = true;
                else this.pasteConfirmed = true;
                event.preventDefault();
                return true;
            }
        }
        if (down) this.releasePendingCopy();
        if (shortcut && event.code === "KeyC" && event.isTrusted && !event.repeat && this.copySupported) {
            this.cancelPaste();
            if (this.pending?.type === "watch_copy" || this.pending?.autoCopy) this.finish();
            if (!this.pending && this.request("watch_copy")) {
                this.copyKey = true;
                event.preventDefault();
                return true;
            }
        }
        if (paste) {
            if (!anyReady) {
                if (!event.repeat) this.report(this.status.textContent, true);
                return false;
            }
            this.beginLocalPaste();
            return true;
        } else if (down) this.cancelPaste();
        return false;
    }

    flushPaste() {
        if (this.pasteConfirmed && !this.pasteKey && this.desktopFocused()) {
            this.pasteConfirmed = false;
            this.sendShortcut("KeyV", this.controls.size > 0);
        }
    }

    copyRemote() {
        if (this.desktopFocused()) {
            this.sendShortcut("KeyC", this.controls.size > 0);
        }
    }

    releasePendingCopy() {
        const request = this.pending;
        if (request?.type !== "watch_copy" || request.sent) return;
        // The key must not overtake later input. Keep the request alive for
        // the result even if we had to send the key before copy_armed arrived.
        clearTimeout(request.timer);
        request.sent = true;
        request.timer = setTimeout(() => {
            this.finish();
            this.report("被控端没有复制新的纯文本。", true);
        }, copyResultTimeoutMs);
        this.copyRemote();
    }

    async copyLocal(value, fromRemote = false) {
        const write = { fromRemote };
        this.localWrite = write;
        const copied = (!fromRemote || this.desktopFocused()) && await this.writeLocalText(value);
        if (this.localWrite !== write) return;
        this.localWrite = undefined;
        if (copied) {
            if (fromRemote) this.lastSyncedText = value.replace(/\r\n/g, "\n");
            this.pendingTextHint = false;
        } else if (fromRemote) {
            this.pendingTextHint = true;
            this.hintTab("text");
        }
        this.updateDockSummary();
        const failure = fromRemote ? clipboardCopyHint : "浏览器未能写入剪贴板，可以选中文字后按 Ctrl+C。";
        this.report(copied ? "已复制到本机剪贴板。" : failure, true);
    }

    async writeLocalText(value) {
        if (!value || !document.hasFocus() || document.hidden || !navigator.userActivation?.isActive) return false;
        if (navigator.clipboard) {
            try {
                await navigator.clipboard.writeText(value);
                return true;
            } catch { return false; }
        }
        // LAN HTTP pages can write during a browser copy gesture.
        let copied = false;
        const onCopy = event => {
            if (!event.isTrusted || !event.clipboardData) return;
            event.clipboardData.setData("text/plain", value);
            event.preventDefault();
            copied = true;
        };
        document.addEventListener("copy", onCopy, { once: true });
        try { return document.execCommand("copy") && copied; }
        catch { return false; }
        finally { document.removeEventListener("copy", onCopy); }
    }

    cancelPaste() {
        this.endPasteCapture();
        clearTimeout(this.pasteEventTimer);
        this.localPaste = undefined;
        this.pasteConfirmed = false;
        if (this.pending) this.pending.paste = false;
    }

    resetKeys() {
        this.controls.clear();
        this.menuCopyUntil = 0;
        if (this.pending?.autoCopy) this.finish();
        this.preferRemotePaste = false;
        this.copyKey = false;
        if (this.pending?.type === "watch_copy") {
            if (this.pending.sent) this.pending.focusLost = true;
            else this.finish();
        }
        if (this.localWrite) this.localWrite.fromRemote = false;
        this.pasteKey = false;
        this.cancelPaste();
    }

    finish() {
        clearTimeout(this.pending?.timer);
        this.pending = undefined;
        this.updateButtons();
    }

    updateButtons() {
        this.readButton.disabled = this.sendButton.disabled = !this.ready || !!this.pending;
        this.copyButton.disabled = !this.text.value;
        if (this.charCount) {
            const value = this.text.value;
            const len = value.length;
            const bytes = len ? clipboardEncoder.encode(value).length : 0;
            if (!len) {
                this.charCount.textContent = "0 字符";
                delete this.charCount.dataset.tone;
            } else if (len > clipboardTextLimit || bytes > clipboardTextLimit || value.includes("\0")) {
                this.charCount.textContent = `${len} 字符 · 超出 60 KiB`;
                this.charCount.dataset.tone = "warn";
            } else if (bytes >= 1024) {
                this.charCount.textContent = `${len} 字符 · ${(bytes / 1024).toFixed(1)} KiB`;
                delete this.charCount.dataset.tone;
            } else {
                this.charCount.textContent = `${len} 字符`;
                delete this.charCount.dataset.tone;
            }
        }
        this.updateDockSummary();
    }

    report(message, paste) {
        this.status.textContent = message;
        if (paste) this.showNotice(message);
    }

    close() {
        this.listeners.abort();
        this.ready = false;
        this.unavailable = false;
        this.pendingTextHint = false;
        this.fileClipboard = null;
        clearTimeout(this.emptyCopyTimer);
        this.emptyCopyTimer = null;
        this.localWrite = undefined;
        this.lastSyncedText = undefined;
        this.resetKeys();
        this.text.value = "";
        this.finish();
        clearInterval(this.hello);
        clearTimeout(this.noticeTimer);
        clearTimeout(this.hideTimer);
        this.hideTimer = null;
        this.notice.textContent = this.status.textContent = "";
        if (this.dockBadge) {
            this.dockBadge.textContent = "";
            delete this.dockBadge.dataset.tone;
        }
        if (this.dock) {
            this.setDockOpen(false);
            this.dock.hidden = true;
        }
        if (this.panel) this.panel.hidden = true;
    }
}

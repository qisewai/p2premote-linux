const clipboardTextLimit = 60 * 1024;
const pluginFrameLimit = 64 * 1024;
const clipboardChannelRetryMs = 3000;
const clipboardHandshakeTimeoutMs = 6000;
const pasteInputTimeoutMs = 500;
const copyArmTimeoutMs = 400;
const copyResultTimeoutMs = 2500;
const clipboardCopyHint = "文字已收到，可在剪贴板面板点「复制到本机」。";
const clipboardEncoder = new TextEncoder();
const clipboardDecoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });
const clipboardPluginId = clipboardEncoder.encode("clipboard-sync");

function fitsClipboardText(text) {
    return !!text && text.length <= clipboardTextLimit && !text.includes("\0") &&
        clipboardEncoder.encode(text).length <= clipboardTextLimit;
}

// The native plugin protocol uses an eight-byte header followed by ID, type and payload.
function clipboardPacket(type, payload) {
    const tag = clipboardEncoder.encode(type);
    const body = clipboardEncoder.encode(payload);
    const bytes = new Uint8Array(8 + clipboardPluginId.length + tag.length + body.length);
    bytes.set([1, clipboardPluginId.length, tag.length]);
    new DataView(bytes.buffer).setUint32(4, body.length, true);
    bytes.set(clipboardPluginId, 8);
    bytes.set(tag, 8 + clipboardPluginId.length);
    bytes.set(body, 8 + clipboardPluginId.length + tag.length);
    return bytes.buffer;
}

function readClipboardPacket(data) {
    if (!(data instanceof ArrayBuffer) || data.byteLength < 8 || data.byteLength > pluginFrameLimit) return;
    const bytes = new Uint8Array(data);
    const typeStart = 8 + bytes[1];
    const bodyStart = typeStart + bytes[2];
    if (bytes[0] !== 1 || bytes[1] !== clipboardPluginId.length || bytes[2] < 1 || bytes[2] > 32 || bytes[3] !== 0 ||
        bodyStart + new DataView(data).getUint32(4, true) !== bytes.length ||
        !clipboardPluginId.every((byte, index) => bytes[8 + index] === byte)) return;
    try {
        return { type: clipboardDecoder.decode(bytes.subarray(typeStart, bodyStart)),
            payload: clipboardDecoder.decode(bytes.subarray(bodyStart)) };
    } catch { return; }
}

class LanClipboard {
    constructor(channel, controlChannel, input, sendShortcut) {
        this.pluginChannel = channel;
        this.controlChannel = controlChannel;
        this.input = input;
        this.sendShortcut = sendShortcut;
        this.controls = new Set();
        this.sequence = 0;
        this.listeners = new AbortController();
        const options = { signal: this.listeners.signal };
        this.panel = document.querySelector("#clipboard-controls");
        this.text = document.querySelector("#clipboard-text");
        this.sendButton = document.querySelector("#clipboard-send");
        this.readButton = document.querySelector("#clipboard-read");
        this.copyButton = document.querySelector("#clipboard-copy");
        this.status = document.querySelector("#clipboard-status");
        this.notice = document.querySelector("#clipboard-notice");
        this.panel.hidden = false;
        this.status.textContent = "正在连接剪贴板插件…";
        this.updateButtons();

        this.hello = setInterval(() => this.probe(), 1000);
        this.bind(channel);

        this.sendButton.addEventListener("click", () => this.request("write_text", this.text.value), options);
        this.readButton.addEventListener("click", () => this.request("read_text"), options);
        this.copyButton.addEventListener("click", () => this.copyLocal(this.text.value), options);
        this.text.addEventListener("input", () => this.updateButtons(), options);
        input.addEventListener("paste", event => {
            if (!event.isTrusted || !this.ready) return;
            event.preventDefault();
            const attempt = this.localPaste;
            if (attempt?.handled) return;
            const text = event.clipboardData?.getData("text/plain");
            if (attempt) attempt.sawPasteEvent = true;
            if (text || !attempt?.reading) this.acceptLocalPaste(attempt, text);
        }, options);
        input.addEventListener("focus", () => this.syncLocalOnFocus(), options);
        input.addEventListener("blur", () => this.resetKeys(), options);
        window.addEventListener("focus", () => this.syncLocalOnFocus(), options);
        window.addEventListener("blur", () => this.resetKeys(), options);
        document.addEventListener("visibilitychange", () => { if (document.hidden) this.resetKeys(); }, options);
        if (window.isSecureContext && navigator.clipboard?.readText && navigator.permissions) {
            navigator.permissions.query({ name: "clipboard-read" }).then(permission => {
                if (this.listeners.signal.aborted) return;
                this.readPermission = permission;
                this.syncLocalOnFocus();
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
            if (channel === this.channel) this.probe();
        }, options);
        channel.addEventListener("close", () => {
            if (channel === this.channel && (this.receivedHandshake || !this.useControlChannel())) this.close();
        }, options);
        this.send("manual_hello", "1");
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

    request(type, text = "", { paste = false, focusSync = false } = {}) {
        if (type === "write_text" && !fitsClipboardText(text)) {
            if (!focusSync) this.report("请输入 60 KiB 以内的纯文本。", paste);
            return;
        }
        if (this.pending?.focusSync && !focusSync) {
            if (type === "write_text" && this.pending.text === text) {
                this.pending.focusSync = false;
                this.pending.paste = paste;
                this.updateButtons();
                return true;
            }
            this.finish();
        }
        if (this.pending) return this.report("正在处理上一次剪贴板操作。", paste);
        this.sequence = this.sequence % 0xffffffff + 1;
        const id = String(this.sequence);
        if (!this.ready || !this.send(type, type === "write_text" ? id + "\n" + text : id)) {
            if (!focusSync) this.report("剪贴板暂不可用。", paste);
            return;
        }
        const request = { id, type, text, paste, focusSync };
        request.timer = setTimeout(() => {
            if (type === "watch_copy") {
                this.releasePendingCopy();
                if (request.paste) this.report("未能确认复制，已取消粘贴。", true);
            } else {
                this.finish();
                if (!request.focusSync) this.report("剪贴板操作超时。", request.paste);
            }
        }, type === "watch_copy" ? copyArmTimeoutMs : 5000);
        this.pending = request;
        this.updateButtons();
        return true;
    }

    async syncLocalOnFocus() {
        if (this.readPermission?.state !== "granted" || !this.ready || this.pending || this.focusRead ||
            this.localPaste || this.localWrite || document.hidden || !document.hasFocus() ||
            document.activeElement !== this.input) return;
        const read = {};
        this.focusRead = read;
        let text;
        try { text = await navigator.clipboard.readText(); }
        catch { }
        if (this.focusRead !== read) return;
        this.focusRead = undefined;
        if (!this.pending && fitsClipboardText(text) && text.replace(/\r\n/g, "\n") !== this.lastSyncedText) {
            this.request("write_text", text, { focusSync: true });
        }
    }

    beginLocalPaste() {
        this.focusRead = undefined;
        this.pasteKey = true;
        clearTimeout(this.pasteEventTimer);
        const attempt = { reading: this.readPermission?.state === "granted" };
        this.localPaste = attempt;
        this.pasteEventTimer = setTimeout(() => {
            this.localPaste = undefined;
            if (!attempt.handled) this.report("浏览器未收到粘贴内容。可在控制中心的剪贴板面板重试。", true);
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
        if (!text) {
            this.report("这次粘贴没有可用的纯文本。请先复制文字再试。", true);
            return;
        }
        this.focusRead = undefined;
        this.request("write_text", text, { paste: true });
    }

    receive(data) {
        const packet = readClipboardPacket(data);
        if (!packet) return;
        const { type, payload } = packet;
        if (type === "manual_ready" && payload === "1") {
            this.receivedHandshake = true;
            const wasReady = this.ready;
            this.ready = true;
            this.status.textContent = this.copySupported ? "在远控画面按 Ctrl+C 或 Ctrl+V 同步纯文本。"
                : "可以在远控画面按 Ctrl+V 粘贴纯文本。";
            this.updateButtons();
            if (!wasReady) this.syncLocalOnFocus();
            return;
        }
        if (type === "copy_supported" && payload === "1" && this.ready) {
            this.copySupported = true;
            this.status.textContent = "在远控画面按 Ctrl+C 或 Ctrl+V 同步纯文本。";
            return;
        }
        if (type === "unavailable") {
            this.receivedHandshake = true;
            const paste = this.pending?.paste;
            this.releasePendingCopy();
            this.ready = false;
            this.copySupported = false;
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
        if (type === "copy_armed" && request.type === "watch_copy" && !request.armed && !value) {
            clearTimeout(request.timer);
            request.armed = true;
            request.timer = setTimeout(() => {
                this.finish();
                this.report("被控端没有复制新的纯文本。", true);
            }, copyResultTimeoutMs);
            this.copyRemote();
        } else if (type === "text_result" && request.type === "watch_copy" && request.armed &&
                   clipboardEncoder.encode(value).length <= clipboardTextLimit && !value.includes("\0")) {
            this.finish();
            if (!value) {
                this.report("被控端没有复制可同步的纯文本。", true);
                return;
            }
            if (request.paste) {
                // The text is already in the Windows clipboard, so paste there directly.
                this.pasteConfirmed = true;
                this.flushPaste();
            }
            this.text.value = value;
            this.updateButtons();
            if (request.focusLost) this.report(clipboardCopyHint, true);
            else this.copyLocal(value, true);
        } else if (type === "text_written" && request.type === "write_text" && !value) {
            this.finish();
            this.lastSyncedText = request.text.replace(/\r\n/g, "\n");
            if (request.focusSync) return;
            this.status.textContent = "已写入被控端剪贴板。";
            this.pasteConfirmed = request.paste;
            this.flushPaste();
        } else if (type === "text_result" && request.type === "read_text" && clipboardEncoder.encode(value).length <= clipboardTextLimit) {
            this.finish();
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
            if (!request.focusSync) {
                this.report(request.type === "read_text" ? "读取被控端剪贴板失败。" : "写入被控端剪贴板失败。", request.paste);
            }
        }
    }

    handleKey(event) {
        const down = event.type === "keydown";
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
        if (paste && event.isTrusted && this.ready) {
            const copy = this.pending?.type === "watch_copy" ? this.pending : undefined;
            if (copy?.focusLost) this.finish();
            else if (copy || this.localWrite?.fromRemote) {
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
            if (this.pending?.type === "watch_copy") this.finish();
            if ((!this.pending || this.pending.focusSync) && this.request("watch_copy")) {
                this.copyKey = true;
                event.preventDefault();
                return true;
            }
        }
        if (paste) {
            if (!this.ready) {
                if (!event.repeat) this.report(this.status.textContent, true);
                return false;
            }
            this.beginLocalPaste();
            return true;
        } else if (down) this.cancelPaste();
        return false;
    }

    flushPaste() {
        if (this.pasteConfirmed && !this.pasteKey && document.activeElement === this.input && !document.hidden) {
            this.pasteConfirmed = false;
            this.sendShortcut("KeyV", this.controls.size > 0);
        }
    }

    copyRemote() {
        if (document.activeElement === this.input && document.hasFocus() && !document.hidden) {
            this.sendShortcut("KeyC", this.controls.size > 0);
        }
    }

    releasePendingCopy() {
        if (this.pending?.type !== "watch_copy" || this.pending.armed) return;
        this.finish();
        this.copyRemote();
    }

    async copyLocal(value, fromRemote = false) {
        const write = { fromRemote };
        this.localWrite = write;
        const copied = (!fromRemote || document.activeElement === this.input) && await this.writeLocalText(value);
        if (this.localWrite !== write) return;
        this.localWrite = undefined;
        if (copied && fromRemote) this.lastSyncedText = value.replace(/\r\n/g, "\n");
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
        clearTimeout(this.pasteEventTimer);
        this.localPaste = undefined;
        this.focusRead = undefined;
        this.pasteConfirmed = false;
        if (this.pending) this.pending.paste = false;
    }

    resetKeys() {
        this.controls.clear();
        this.copyKey = false;
        if (this.pending?.type === "watch_copy") {
            if (this.pending.armed) this.pending.focusLost = true;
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
        this.readButton.disabled = this.sendButton.disabled = !this.ready || (!!this.pending && !this.pending.focusSync);
        this.copyButton.disabled = !this.text.value;
    }

    report(message, paste) {
        this.status.textContent = message;
        if (!paste) return;
        clearTimeout(this.noticeTimer);
        this.notice.textContent = message;
        this.noticeTimer = setTimeout(() => { this.notice.textContent = ""; }, 3500);
    }

    close() {
        this.listeners.abort();
        this.ready = false;
        this.localWrite = undefined;
        this.lastSyncedText = undefined;
        this.resetKeys();
        this.text.value = "";
        this.finish();
        clearInterval(this.hello);
        clearTimeout(this.noticeTimer);
        this.notice.textContent = this.status.textContent = "";
        this.panel.open = false;
        this.panel.hidden = true;
    }
}

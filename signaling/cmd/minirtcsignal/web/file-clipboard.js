"use strict";

const FILE_CLIPBOARD_ID = "file-clipboard";
const FILE_CLIPBOARD_MAX_ENTRIES = 512;
const FILE_CLIPBOARD_MAX_MANIFEST = 60 * 1024;
const FILE_CLIPBOARD_CHUNK_BYTES = 56 * 1024;
const FILE_CLIPBOARD_READ_WINDOW = 512 * 1024;
const FILE_CLIPBOARD_MAX_READ_WINDOW = 24 * FILE_CLIPBOARD_CHUNK_BYTES;
const FILE_CLIPBOARD_MAX_DOWNLOAD_BYTES = 512 * 1024 * 1024;
const FILE_CLIPBOARD_MAX_IMAGE_COPY_BYTES = 20 * 1024 * 1024;
const FILE_CLIPBOARD_BUFFER_LIMIT = 256 * 1024;
const FILE_CLIPBOARD_LOW_WATERMARK = 64 * 1024;
const FILE_CLIPBOARD_READ_TIMEOUT_MS = 12000;
const FILE_CLIPBOARD_PUBLISH_TIMEOUT_MS = 2500;

const fileClipboardEncoder = new TextEncoder();
const fileClipboardDecoder = new TextDecoder("utf-8", { fatal: true, ignoreBOM: true });

const WINDOWS_RESERVED_STEMS = new Set([
    "CON", "PRN", "AUX", "NUL", "CONIN$", "CONOUT$",
]);

const MIME_EXTENSIONS = Object.freeze({
    "image/png": "png",
    "image/jpeg": "jpg",
    "image/webp": "webp",
    "image/gif": "gif",
    "image/bmp": "bmp",
    "image/avif": "avif",
    "text/plain": "txt",
    "application/json": "json",
});

const IMAGE_EXTENSIONS = new Set(["png", "jpg", "jpeg", "webp", "gif", "bmp", "avif"]);
const ARCHIVE_EXTENSIONS = new Set(["zip", "7z", "rar", "tar", "gz", "bz2", "xz"]);
const DOC_EXTENSIONS = new Set([
    "pdf", "txt", "md", "doc", "docx", "xls", "xlsx", "ppt", "pptx", "csv", "json", "xml", "log",
]);

function packUint32(value) {
    const bytes = new Uint8Array(4);
    new DataView(bytes.buffer).setUint32(0, value >>> 0, true);
    return bytes;
}

function unpackUint32(bytes) {
    if (!(bytes instanceof Uint8Array) || bytes.byteLength !== 4) return undefined;
    return new DataView(bytes.buffer, bytes.byteOffset, 4).getUint32(0, true);
}

function packRead(id, offer, index, offset, size) {
    const bytes = new Uint8Array(24);
    const view = new DataView(bytes.buffer);
    view.setUint32(0, id >>> 0, true);
    view.setUint32(4, offer >>> 0, true);
    view.setUint32(8, index >>> 0, true);
    view.setBigInt64(12, BigInt(offset), true);
    view.setUint32(20, size >>> 0, true);
    return bytes;
}

function unpackRead(bytes) {
    if (!(bytes instanceof Uint8Array) || bytes.byteLength !== 24) return undefined;
    const view = new DataView(bytes.buffer, bytes.byteOffset, 24);
    const offsetBig = view.getBigInt64(12, true);
    if (offsetBig < 0n || offsetBig > BigInt(Number.MAX_SAFE_INTEGER)) return undefined;
    return {
        id: view.getUint32(0, true),
        offer: view.getUint32(4, true),
        index: view.getUint32(8, true),
        offset: Number(offsetBig),
        size: view.getUint32(20, true),
    };
}

function packData(id, offset, chunkBytes) {
    const payload = chunkBytes instanceof Uint8Array ? chunkBytes : new Uint8Array(chunkBytes);
    const bytes = new Uint8Array(8 + payload.byteLength);
    const view = new DataView(bytes.buffer);
    view.setUint32(0, id >>> 0, true);
    view.setUint32(4, offset >>> 0, true);
    bytes.set(payload, 8);
    return bytes;
}

function unpackData(bytes) {
    if (!(bytes instanceof Uint8Array) || bytes.byteLength <= 8) return undefined;
    const view = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
    return {
        id: view.getUint32(0, true),
        offset: view.getUint32(4, true),
        data: bytes.subarray(8),
    };
}

function formatByteSize(bytes) {
    if (!Number.isFinite(bytes) || bytes < 0) return "0 B";
    if (bytes < 1024) return `${bytes} B`;
    if (bytes < 1024 * 1024) return `${(bytes / 1024).toFixed(1)} KiB`;
    if (bytes < 1024 * 1024 * 1024) return `${(bytes / (1024 * 1024)).toFixed(1)} MiB`;
    return `${(bytes / (1024 * 1024 * 1024)).toFixed(2)} GiB`;
}

function isImageFilename(name) {
    if (typeof name !== "string") return false;
    const dot = name.lastIndexOf(".");
    if (dot < 0 || dot + 1 >= name.length) return false;
    return IMAGE_EXTENSIONS.has(name.slice(dot + 1).toLowerCase());
}

function fileTypeTag(filename) {
    if (isImageFilename(filename)) return { label: "IMG", tone: "image" };
    if (typeof filename === "string") {
        const dot = filename.lastIndexOf(".");
        if (dot > 0 && dot + 1 < filename.length) {
            const ext = filename.slice(dot + 1).toLowerCase();
            if (/^[a-z0-9]{1,4}$/.test(ext)) {
                const tone = ARCHIVE_EXTENSIONS.has(ext) ? "archive"
                    : DOC_EXTENSIONS.has(ext) ? "doc" : "file";
                return { label: ext.toUpperCase(), tone };
            }
        }
    }
    return { label: "FILE", tone: "file" };
}

function isReservedWindowsStem(stem) {
    const upper = stem.toUpperCase();
    if (WINDOWS_RESERVED_STEMS.has(upper)) return true;
    return stem.length === 4 &&
        (upper.startsWith("COM") || upper.startsWith("LPT")) &&
        /^[0-9\u00b9\u00b2\u00b3]$/.test(stem[3]);
}

function sanitizeWindowsSegment(segment, fallbackName) {
    let cleaned = String(segment ?? "")
        .replace(/[\x00-\x1f\x7f<>:"/\\|?*]/g, "_")
        .replace(/[. ]+$/g, "");
    if (!cleaned || cleaned === "." || cleaned === "..") {
        cleaned = fallbackName || "item";
    }
    const dot = cleaned.indexOf(".");
    const rawStem = dot >= 0 ? cleaned.slice(0, dot) : cleaned;
    const trimmedStem = rawStem.replace(/ +$/g, "");
    if (!trimmedStem) {
        cleaned = fallbackName || "item";
    } else if (isReservedWindowsStem(trimmedStem)) {
        cleaned = "_" + cleaned;
    }
    if (cleaned.length > 180) {
        const extDot = cleaned.lastIndexOf(".");
        if (extDot > 0 && cleaned.length - extDot <= 16) {
            const ext = cleaned.slice(extDot);
            cleaned = cleaned.slice(0, 180 - ext.length) + ext;
        } else {
            cleaned = cleaned.slice(0, 180);
        }
        cleaned = cleaned.replace(/[. ]+$/g, "") || "item";
    }
    return cleaned;
}

function defaultPasteFilename(file, index, date = new Date()) {
    const pad = n => String(n).padStart(2, "0");
    const stamp = `${date.getFullYear()}${pad(date.getMonth() + 1)}${pad(date.getDate())}-` +
        `${pad(date.getHours())}${pad(date.getMinutes())}${pad(date.getSeconds())}`;
    const ext = MIME_EXTENSIONS[String(file?.type || "").toLowerCase()] || "bin";
    const suffix = index > 0 ? `-${index + 1}` : "";
    return `clipboard-${stamp}${suffix}.${ext}`;
}

function deduplicateLeaf(parentPrefix, leaf, seenLower, isDir) {
    const join = name => (parentPrefix ? `${parentPrefix}\\${name}` : name);
    let candidate = join(leaf);
    if (!seenLower.has(candidate.toLowerCase())) return leaf;
    const extDot = !isDir ? leaf.lastIndexOf(".") : -1;
    const stem = extDot > 0 ? leaf.slice(0, extDot) : leaf;
    const ext = extDot > 0 ? leaf.slice(extDot) : "";
    for (let n = 2; n < 1024; ++n) {
        const nextLeaf = `${stem} (${n})${ext}`;
        candidate = join(nextLeaf);
        if (!seenLower.has(candidate.toLowerCase())) return nextLeaf;
    }
    return undefined;
}

function buildFileClipboardManifest(items, offerId = 1, now = new Date()) {
    if (!Array.isArray(items) || !items.length) {
        return { error: "没有可发送的文件或文件夹。" };
    }
    const files = [];
    const sources = [];
    const dirPathsLower = new Set();
    const allPathsLower = new Set();
    let totalBytes = 0;

    const pushEntry = (winPath, size, isDir, file) => {
        if (files.length >= FILE_CLIPBOARD_MAX_ENTRIES) {
            return { error: "clipboard_too_large" };
        }
        if (winPath.length >= 260) {
            return { error: "文件路径过长，无法写入被控端文件剪贴板。" };
        }
        const key = winPath.toLowerCase();
        if (isDir && dirPathsLower.has(key)) return;
        if (allPathsLower.has(key)) {
            return { error: "file_list_unreadable" };
        }
        allPathsLower.add(key);
        if (isDir) dirPathsLower.add(key);
        files.push([winPath, isDir ? 0 : size, Boolean(isDir)]);
        sources.push({ name: winPath, size: isDir ? 0 : size, dir: Boolean(isDir), file: isDir ? null : file });
        if (!isDir) totalBytes += size;
        return null;
    };

    for (let i = 0; i < items.length; ++i) {
        const entry = items[i];
        const isDir = Boolean(entry?.isDir);
        const file = entry?.file ?? null;
        if (!isDir && (!file || typeof file.size !== "number" || file.size < 0)) {
            return { error: "file_list_unreadable" };
        }
        let rawPath = typeof entry.relativePath === "string" && entry.relativePath.trim()
            ? entry.relativePath : (file?.webkitRelativePath || file?.name || "");
        if (!rawPath) rawPath = defaultPasteFilename(file, i, now);
        const rawSegments = rawPath.replace(/\\/g, "/").split("/").filter(seg => seg && seg !== "." && seg !== "..");
        if (!rawSegments.length) {
            rawSegments.push(defaultPasteFilename(file, i, now));
        }

        const segments = rawSegments.map((seg, idx) => {
            const fallback = idx + 1 === rawSegments.length && !isDir ? defaultPasteFilename(file, i, now) : "folder";
            return sanitizeWindowsSegment(seg, fallback);
        });

        let prefix = "";
        for (let idx = 0; idx < segments.length - 1; ++idx) {
            const seg = segments[idx];
            const dirPath = prefix ? `${prefix}\\${seg}` : seg;
            if (!dirPathsLower.has(dirPath.toLowerCase())) {
                if (allPathsLower.has(dirPath.toLowerCase())) {
                    const uniqueSeg = deduplicateLeaf(prefix, seg, allPathsLower, true);
                    if (!uniqueSeg) return { error: "file_list_unreadable" };
                    segments[idx] = uniqueSeg;
                }
                const nextDirPath = prefix ? `${prefix}\\${segments[idx]}` : segments[idx];
                const err = pushEntry(nextDirPath, 0, true, null);
                if (err) return err;
                prefix = nextDirPath;
            } else {
                prefix = dirPath;
            }
        }

        const leaf = deduplicateLeaf(prefix, segments[segments.length - 1], allPathsLower, isDir);
        if (!leaf) return { error: "file_list_unreadable" };
        const fullPath = prefix ? `${prefix}\\${leaf}` : leaf;
        if (isDir && dirPathsLower.has(fullPath.toLowerCase())) continue;
        const err = pushEntry(fullPath, isDir ? 0 : file.size, isDir, file);
        if (err) return err;
    }

    if (!files.length) return { error: "没有可发送的文件或文件夹。" };
    const payload = JSON.stringify({ id: offerId, files });
    if (fileClipboardEncoder.encode(payload).byteLength > FILE_CLIPBOARD_MAX_MANIFEST) {
        return { error: "clipboard_too_large" };
    }
    return { files, sources, totalBytes, payload };
}

async function readDirectoryChildren(dirEntry) {
    const reader = dirEntry.createReader();
    const out = [];
    while (true) {
        const batch = await new Promise((resolve, reject) => reader.readEntries(resolve, reject));
        if (!batch.length) break;
        out.push(...batch);
    }
    return out;
}

async function walkFileSystemEntry(entry, prefix, results) {
    const rel = prefix ? `${prefix}/${entry.name}` : entry.name;
    if (entry.isFile) {
        const file = await new Promise((resolve, reject) => entry.file(resolve, reject));
        results.push({ relativePath: rel, file, isDir: false });
    } else if (entry.isDirectory) {
        const children = await readDirectoryChildren(entry);
        if (!children.length) {
            results.push({ relativePath: rel, file: null, isDir: true });
            return;
        }
        results.push({ relativePath: rel, file: null, isDir: true });
        for (const child of children) {
            await walkFileSystemEntry(child, rel, results);
        }
    }
}

async function collectDroppedEntries(dataTransfer) {
    const items = [];
    const dtItems = dataTransfer?.items ? [...dataTransfer.items] : [];
    const entries = [];
    for (const item of dtItems) {
        if (item.kind !== "file") continue;
        const entry = typeof item.webkitGetAsEntry === "function" ? item.webkitGetAsEntry() : null;
        if (entry) {
            entries.push(entry);
        } else {
            const file = item.getAsFile?.();
            if (file) items.push({ relativePath: file.name, file, isDir: false });
        }
    }
    if (entries.length) {
        for (const entry of entries) {
            await walkFileSystemEntry(entry, "", items);
        }
        return items;
    }
    if (!items.length && dataTransfer?.files?.length) {
        for (const file of dataTransfer.files) {
            items.push({ relativePath: file.webkitRelativePath || file.name, file, isDir: false });
        }
    }
    return items;
}

class LanFileClipboard {
    constructor({ workspace, sendPacket, getChannel, showNotice, getLocalBaselineText, refreshLocalBaseline, onStateChange }) {
        this.workspace = workspace;
        this.sendPacket = sendPacket;
        this.getChannel = getChannel;
        this.showNotice = showNotice;
        this.getLocalBaselineText = getLocalBaselineText;
        this.refreshLocalBaseline = refreshLocalBaseline;
        this.onStateChange = onStateChange || null;

        this.ready = false;
        this.helloTimer = null;
        this.helloAttempts = 0;
        this.localOfferSeq = 0;
        this.localOffer = null;
        this.pendingPublish = null;
        this.lastHostReadId = 0;
        this.cancelledHostReads = new Set();
        this.activeHostReads = new Map();

        this.remoteOfferId = 0;
        this.remoteOffer = null;
        this.lastRemoteOfferAt = 0;
        this.remoteWatchCallback = null;
        this.nextReadId = 0;
        this.incomingDownload = null;
        this.dragDepth = 0;
        this.closed = false;

        this.listeners = new AbortController();
        const sig = { signal: this.listeners.signal };

        this.status = document.querySelector("#file-clip-status");
        this.pickButton = document.querySelector("#file-clip-pick");
        this.pickDirButton = document.querySelector("#file-clip-pick-dir");
        this.clearButton = document.querySelector("#file-clip-clear");
        this.fileInput = document.querySelector("#file-clip-input");
        this.dirInput = document.querySelector("#file-clip-dir-input");
        this.localBox = document.querySelector("#file-clip-local");
        this.localSummary = document.querySelector("#file-clip-local-summary");
        this.progressWrap = document.querySelector("#file-clip-progress-wrap");
        this.progressLabel = document.querySelector("#file-clip-progress-label");
        this.progressBar = document.querySelector("#file-clip-progress");
        this.cancelButton = document.querySelector("#file-clip-cancel");
        this.remoteBox = document.querySelector("#file-clip-remote");
        this.remoteSummary = document.querySelector("#file-clip-remote-summary");
        this.copyImageButton = document.querySelector("#file-clip-copy-image");
        this.downloadAllButton = document.querySelector("#file-clip-download-all");
        this.remoteList = document.querySelector("#file-clip-list");
        this.emptyBox = document.querySelector("#file-clip-empty");
        this.dropOverlay = document.querySelector("#file-drop-overlay");

        this.setStatus("正在连接文件剪贴板…");
        this.bindEvents(sig);
        this.updateUi();
    }

    bindEvents(sig) {
        this.pickButton?.addEventListener("click", () => {
            if (this.ready) this.fileInput?.click();
        }, sig);
        this.pickDirButton?.addEventListener("click", () => {
            if (this.ready) this.dirInput?.click();
        }, sig);
        this.fileInput?.addEventListener("change", () => {
            const list = [...(this.fileInput.files || [])];
            this.fileInput.value = "";
            if (!list.length) return;
            this.offerFromPicker(list.map(file => ({ relativePath: file.name, file, isDir: false })));
        }, sig);
        this.dirInput?.addEventListener("change", () => {
            const list = [...(this.dirInput.files || [])];
            this.dirInput.value = "";
            if (!list.length) return;
            this.offerFromPicker(list.map(file => ({ relativePath: file.webkitRelativePath || file.name, file, isDir: false })));
        }, sig);
        this.clearButton?.addEventListener("click", () => this.clearLocalOffer(true), sig);
        this.cancelButton?.addEventListener("click", () => this.cancelDownload(true), sig);
        this.downloadAllButton?.addEventListener("click", () => this.downloadAll(), sig);
        this.copyImageButton?.addEventListener("click", () => this.copyImageToLocal(), sig);

        if (this.workspace) {
            const hasFiles = event => {
                const types = event.dataTransfer?.types;
                return Boolean(types && Array.prototype.includes.call(types, "Files"));
            };
            this.workspace.addEventListener("dragenter", event => {
                if (!hasFiles(event)) return;
                event.preventDefault();
                this.dragDepth += 1;
                if (this.dropOverlay && this.ready) this.dropOverlay.hidden = false;
            }, sig);
            this.workspace.addEventListener("dragover", event => {
                if (!hasFiles(event)) return;
                event.preventDefault();
                if (event.dataTransfer) event.dataTransfer.dropEffect = this.ready ? "copy" : "none";
                if (this.dropOverlay && this.ready && this.dragDepth === 0) {
                    this.dragDepth = 1;
                    this.dropOverlay.hidden = false;
                }
            }, sig);
            this.workspace.addEventListener("dragleave", event => {
                if (this.dragDepth <= 0) return;
                if (!event.relatedTarget || !this.workspace.contains(event.relatedTarget)) {
                    this.dragDepth = 0;
                    if (this.dropOverlay) this.dropOverlay.hidden = true;
                } else {
                    this.dragDepth = Math.max(0, this.dragDepth - 1);
                    if (this.dragDepth === 0 && this.dropOverlay) this.dropOverlay.hidden = true;
                }
            }, sig);
            this.workspace.addEventListener("drop", event => {
                this.hideDropOverlay();
                if (!hasFiles(event)) return;
                event.preventDefault();
                event.stopPropagation();
                if (!this.ready) {
                    const msg = "被控端文件剪贴板未就绪，暂时无法拖入文件。";
                    this.setStatus(msg);
                    this.showNotice?.(msg);
                    return;
                }
                const collected = collectDroppedEntries(event.dataTransfer);
                collected.then(items => {
                    if (this.closed || !items.length) return;
                    this.offerFromDrop(items);
                }).catch(() => {
                    const msg = "无法读取拖入的文件或文件夹。";
                    this.setStatus(msg);
                    this.showNotice?.(msg);
                });
            }, sig);
        }

        window.addEventListener("blur", () => this.hideDropOverlay(), sig);
        window.addEventListener("dragend", () => this.hideDropOverlay(), sig);
    }

    hideDropOverlay() {
        this.dragDepth = 0;
        if (this.dropOverlay) this.dropOverlay.hidden = true;
    }

    onChannelChange() {
        this.ready = false;
        this.helloAttempts = 0;
        clearInterval(this.helloTimer);
        this.helloTimer = null;
        this.probe();
    }

    probe() {
        if (this.closed || this.ready) return;
        const channel = this.getChannel?.();
        if (channel?.readyState !== "open") return;
        this.send("hello", "2");
        if (!this.helloTimer) {
            this.helloTimer = setInterval(() => {
                if (this.closed || this.ready) {
                    clearInterval(this.helloTimer);
                    this.helloTimer = null;
                    return;
                }
                this.helloAttempts += 1;
                if (this.helloAttempts >= 12) {
                    clearInterval(this.helloTimer);
                    this.helloTimer = null;
                    if (!this.ready) this.setStatus("支持拖放文件/图片、在远控内按 Ctrl+V 粘贴或接收被控端复制的文件。");
                    return;
                }
                this.send("hello", "2");
            }, 1000);
        }
    }

    send(type, payload) {
        if (this.closed) return false;
        return this.sendPacket(type, payload);
    }

    setStatus(text) {
        if (this.status) this.status.textContent = text;
    }

    hasExplicitLocalOffer() {
        return Boolean(this.localOffer?.explicit);
    }

    hasRemoteOffer() {
        return Boolean(this.remoteOffer?.files?.length);
    }

    getRemoteFileCount() {
        return this.remoteOffer?.files?.filter(item => !item.dir).length || 0;
    }

    hasLocalOffer() {
        return Boolean(this.localOffer);
    }

    hadRecentRemoteOffer(withinMs = 1500) {
        return this.lastRemoteOfferAt > 0 && (performance.now() - this.lastRemoteOfferAt) <= withinMs;
    }

    clearExplicitFlag() {
        if (this.localOffer) this.localOffer.explicit = false;
    }

    armRemoteOfferWait(callback) {
        this.remoteWatchCallback = callback;
    }

    disarmRemoteOfferWait() {
        this.remoteWatchCallback = null;
    }

    offerFromPicker(items) {
        this.refreshLocalBaseline?.();
        this.publishItems(items, { fromPaste: false });
    }

    offerFromDrop(items) {
        this.refreshLocalBaseline?.();
        this.publishItems(items, { fromPaste: false });
    }

    offerFromPaste(files, onPublished) {
        const items = [...files].map(file => ({ relativePath: file.name, file, isDir: false }));
        return this.publishItems(items, { fromPaste: true, onPublished });
    }

    publishItems(items, { fromPaste = false, onPublished } = {}) {
        if (!this.ready) {
            const msg = "被控端文件剪贴板未就绪。";
            this.setStatus(msg);
            this.showNotice?.(msg);
            return false;
        }
        const offerId = ++this.localOfferSeq;
        const manifest = buildFileClipboardManifest(items, offerId);
        if (manifest.error) {
            const messages = {
                clipboard_too_large: "文件数量或清单超过上限（最多 512 项），可改用局域网文件传输。",
                file_list_unreadable: "无法读取选中的文件清单。",
            };
            const text = messages[manifest.error] || manifest.error;
            this.setStatus(text);
            this.showNotice?.(text);
            return false;
        }
        this.cancelHostReads();
        this.cancelPendingPublish(false);
        const fileCount = manifest.sources.filter(item => !item.dir).length;
        const dirCount = manifest.sources.length - fileCount;
        const kindLabel = fileCount === 1 && dirCount === 0 && isImageFilename(manifest.sources[0].name) ? "图片" : "文件";

        this.localOffer = {
            id: offerId,
            sources: manifest.sources,
            totalBytes: manifest.totalBytes,
            explicit: !fromPaste,
            kindLabel,
        };
        if (!this.send("offer", manifest.payload)) {
            this.localOffer = null;
            this.updateUi();
            const msg = "发送文件清单失败，请稍后重试。";
            this.setStatus(msg);
            this.showNotice?.(msg);
            return false;
        }

        const pending = {
            id: offerId,
            fromPaste,
            onPublished,
            timer: setTimeout(() => {
                if (this.pendingPublish !== pending) return;
                this.pendingPublish = null;
                if (fromPaste) {
                    this.showNotice?.("等待被控端写入文件剪贴板超时。");
                }
                this.setStatus("已发送文件清单，等待被控端就绪后按 Ctrl+V 粘贴。");
            }, FILE_CLIPBOARD_PUBLISH_TIMEOUT_MS),
        };
        this.pendingPublish = pending;
        this.setStatus(fromPaste ? "正在写入被控端剪贴板…" : "正在写入被控端文件剪贴板…");
        this.updateUi();
        return true;
    }

    cancelPendingPublish(runCallback = false) {
        if (!this.pendingPublish) return;
        clearTimeout(this.pendingPublish.timer);
        const cb = runCallback ? this.pendingPublish.onPublished : null;
        this.pendingPublish = null;
        if (cb) cb();
    }

    clearLocalOffer(sendClear = true) {
        this.cancelPendingPublish(false);
        this.cancelHostReads();
        const prevId = this.localOffer?.id;
        this.localOffer = null;
        if (sendClear && prevId && this.ready) {
            this.send("clear", packUint32(prevId));
        }
        this.updateUi();
    }

    cancelHostReads() {
        for (const id of this.activeHostReads.keys()) {
            this.cancelledHostReads.add(id);
        }
        this.activeHostReads.clear();
    }

    async waitForChannelDrain() {
        const channel = this.getChannel?.();
        if (!channel || channel.readyState !== "open") return false;
        if (channel.bufferedAmount <= FILE_CLIPBOARD_BUFFER_LIMIT) return true;
        channel.bufferedAmountLowThreshold = FILE_CLIPBOARD_LOW_WATERMARK;
        await new Promise(resolve => {
            let done = false;
            const finish = () => {
                if (done) return;
                done = true;
                clearTimeout(timer);
                channel.removeEventListener("bufferedamountlow", finish);
                resolve();
            };
            const timer = setTimeout(finish, 20);
            channel.addEventListener("bufferedamountlow", finish, { once: true });
        });
        return !this.closed && this.ready && channel.readyState === "open";
    }

    async serveRead(payloadBytes) {
        const req = unpackRead(payloadBytes);
        if (!req || req.id <= this.lastHostReadId || req.offset < 0 || req.size === 0 || req.size > FILE_CLIPBOARD_MAX_READ_WINDOW) {
            if (req?.id) this.send("error", packUint32(req.id));
            return;
        }
        this.lastHostReadId = req.id;
        const source = this.localOffer?.id === req.offer ? this.localOffer.sources[req.index - 1] : null;
        if (!source || source.dir || !source.file || req.offset > source.size || req.size > source.size - req.offset) {
            this.send("error", packUint32(req.id));
            return;
        }

        const state = { id: req.id, size: req.size, sent: 0, name: source.name };
        this.activeHostReads.set(req.id, state);
        this.updateProgress(`正在传输到被控端：${source.name.split("\\").pop()}`, req.offset, source.size, false);
        try {
            const buffer = new Uint8Array(await source.file.slice(req.offset, req.offset + req.size).arrayBuffer());
            if (buffer.byteLength !== req.size) {
                this.send("error", packUint32(req.id));
                return;
            }
            let sent = 0;
            while (sent < req.size) {
                if (this.closed || !this.ready || this.cancelledHostReads.has(req.id) || this.localOffer?.id !== req.offer) {
                    return;
                }
                if (!(await this.waitForChannelDrain())) {
                    this.send("error", packUint32(req.id));
                    return;
                }
                if (this.closed || !this.ready || this.cancelledHostReads.has(req.id) || this.localOffer?.id !== req.offer) {
                    return;
                }
                const end = Math.min(req.size, sent + FILE_CLIPBOARD_CHUNK_BYTES);
                const ok = this.send("data", packData(req.id, sent, buffer.subarray(sent, end)));
                if (!ok) {
                    this.send("error", packUint32(req.id));
                    return;
                }
                sent = end;
                this.updateProgress(`正在传输到被控端：${source.name.split("\\").pop()}`, req.offset + sent, source.size, false);
            }
            if (req.offset + req.size >= source.size) {
                this.setStatus(`已向被控端传输「${source.name.split("\\").pop()}」。`);
                this.clearProgressSoon();
            }
        } catch {
            this.send("error", packUint32(req.id));
        } finally {
            this.activeHostReads.delete(req.id);
            this.cancelledHostReads.delete(req.id);
        }
    }

    receive({ type, payloadBytes }) {
        const text = () => fileClipboardDecoder.decode(payloadBytes);
        if (type === "ready") {
            let value = "";
            try { value = text(); } catch { return; }
            if (value !== "2") return;
            this.ready = true;
            clearInterval(this.helloTimer);
            this.helloTimer = null;
            this.setStatus("已就绪：可拖放文件/图片、在远控内按 Ctrl+V 粘贴或接收被控端复制的文件。");
            this.updateUi();
            return;
        }
        if (type === "unavailable") {
            let reasonCode = "";
            try { reasonCode = text(); } catch { reasonCode = ""; }
            this.ready = false;
            this.hideDropOverlay();
            this.cancelPendingPublish(false);
            this.cancelDownload(false);
            this.cancelHostReads();
            this.localOffer = null;
            this.remoteOffer = null;
            this.updateProgress(null);
            const reasons = {
                no_user_logged_in: "被控端当前无人登录桌面。",
                desktop_locked: "被控端桌面已锁屏，请解锁后重试。",
                plugin_disabled: "被控端已停用文件剪贴板。",
                agent_offline: "被控端用户态服务暂不可用。",
                user_logged_out: "被控端用户已注销。",
            };
            const msg = reasons[reasonCode] || "被控端文件剪贴板暂不可用。";
            this.setStatus(msg);
            if (reasonCode === "desktop_locked") this.probe();
            this.updateUi();
            return;
        }
        if (!this.ready) return;

        if (type === "problem") {
            let code = "";
            try { code = text(); } catch { return; }
            const problems = {
                external_files: "被控端剪贴板仅包含虚拟文件，请先保存到本地后再复制。",
                file_list_unreadable: "被控端无法读取所复制的文件清单。",
                clipboard_busy: "被控端剪贴板正被占用，请重试。",
                clipboard_changed: "剪贴板在写入前已发生变化，请重试。",
                publish_failed: "被控端未能写入文件剪贴板。",
                manifest_invalid: "被控端拒绝了文件清单格式。",
                clipboard_too_large: "文件数量或清单超出被控端上限（最多 512 项）。",
                source_unavailable: "被控端源文件已变更或不可读。",
                transfer_timeout: "读取文件内容超时，请重试。",
                transfer_invalid: "接收的文件数据校验失败。",
            };
            const msg = problems[code] || "文件剪贴板操作失败。";
            if (this.pendingPublish) this.cancelPendingPublish(false);
            this.setStatus(msg);
            this.showNotice?.(msg);
            return;
        }

        if (type === "published") {
            const id = unpackUint32(payloadBytes);
            if (id && this.pendingPublish?.id === id) {
                const pending = this.pendingPublish;
                this.cancelPendingPublish(true);
                if (!pending.fromPaste) {
                    const msg = `已写入被控端文件剪贴板（${this.localOffer?.sources.filter(s => !s.dir).length || 0} 个文件），按 Ctrl+V 即可粘贴。`;
                    this.setStatus(msg);
                    this.showNotice?.(msg);
                } else {
                    this.setStatus(`已将${this.localOffer?.kindLabel || "文件"}粘贴到被控端。`);
                }
            }
            return;
        }

        if (type === "offer") {
            let manifest;
            try {
                if (payloadBytes.byteLength > FILE_CLIPBOARD_MAX_MANIFEST) throw new Error("too large");
                manifest = JSON.parse(text());
            } catch {
                this.setStatus("无法解析被控端文件清单。");
                return;
            }
            if (!manifest || !Number.isInteger(manifest.id) || manifest.id <= 0 || manifest.id > 0xffffffff ||
                !Array.isArray(manifest.files) || manifest.files.length > FILE_CLIPBOARD_MAX_ENTRIES) {
                return;
            }
            if (manifest.id <= this.remoteOfferId) return;
            const parsed = [];
            let totalBytes = 0;
            for (let i = 0; i < manifest.files.length; ++i) {
                const entry = manifest.files[i];
                if (!Array.isArray(entry) || typeof entry[0] !== "string" ||
                    typeof entry[1] !== "number" || entry[1] < 0) return;
                const isDir = Boolean(entry[2]);
                parsed.push({ index: i + 1, name: entry[0], size: isDir ? 0 : entry[1], dir: isDir });
                if (!isDir) totalBytes += entry[1];
            }
            this.cancelDownload(true);
            this.remoteOfferId = manifest.id;
            this.remoteOffer = { id: manifest.id, files: parsed, totalBytes };
            this.lastRemoteOfferAt = performance.now();
            if (this.localOffer) this.localOffer.explicit = false;
            if (this.remoteWatchCallback) {
                const cb = this.remoteWatchCallback;
                this.remoteWatchCallback = null;
                cb();
            }
            const downloadable = parsed.filter(item => !item.dir);
            if (downloadable.length) {
                const notice = downloadable.length === 1 && isImageFilename(downloadable[0].name)
                    ? `被控端已复制图片「${downloadable[0].name.split("\\").pop()}」（${formatByteSize(downloadable[0].size)}），可在左侧剪贴板保存或复制。`
                    : `被控端已复制 ${downloadable.length} 个文件（${formatByteSize(totalBytes)}），可在左侧剪贴板下载。`;
                this.setStatus(notice);
                this.showNotice?.(notice);
            }
            this.updateUi({ remoteOfferArrived: downloadable.length > 0 });
            return;
        }

        if (type === "clear") {
            const id = unpackUint32(payloadBytes);
            if (id && id === this.remoteOffer?.id) {
                this.cancelDownload(true);
                this.remoteOffer = null;
                this.updateUi();
            }
            return;
        }

        if (type === "read") {
            this.serveRead(payloadBytes);
            return;
        }

        if (type === "cancel") {
            const id = unpackUint32(payloadBytes);
            if (id) this.cancelledHostReads.add(id);
            return;
        }

        if (type === "data") {
            const packet = unpackData(payloadBytes);
            const dl = this.incomingDownload;
            if (!packet || !dl || packet.id !== dl.readId) return;
            if (packet.offset !== dl.windowReceived || packet.data.byteLength > dl.windowSize - dl.windowReceived) {
                this.failDownload("接收文件数据异常，请重新复制后重试。");
                return;
            }
            dl.chunks.push(new Uint8Array(packet.data));
            dl.windowReceived += packet.data.byteLength;
            dl.fileReceived += packet.data.byteLength;
            this.resetDownloadTimer();
            this.updateProgress(dl.label, dl.fileReceived, dl.fileSize, true);
            if (dl.windowReceived === dl.windowSize) {
                dl.onWindowDone();
            }
            return;
        }

        if (type === "error") {
            const id = unpackUint32(payloadBytes);
            if (id && this.incomingDownload?.readId === id) {
                this.failDownload("被控端源文件已变更或不可读。");
            }
        }
    }

    resetDownloadTimer() {
        const dl = this.incomingDownload;
        if (!dl) return;
        clearTimeout(dl.timer);
        dl.timer = setTimeout(() => {
            if (this.incomingDownload === dl) {
                this.failDownload("读取被控端文件超时，请重试。");
            }
        }, FILE_CLIPBOARD_READ_TIMEOUT_MS);
    }

    failDownload(message) {
        const dl = this.incomingDownload;
        if (!dl) return;
        this.cancelDownload(false);
        this.setStatus(message);
        this.showNotice?.(message);
        dl.reject(new Error(message));
    }

    cancelDownload(notifyPeer) {
        const dl = this.incomingDownload;
        if (!dl) return;
        this.incomingDownload = null;
        clearTimeout(dl.timer);
        if (notifyPeer && dl.readId && this.ready) {
            this.send("cancel", packUint32(dl.readId));
        }
        this.updateProgress(null);
        this.updateUi();
        dl.reject(new Error("cancelled"));
    }

    readFileBlob(offerId, entry, label) {
        if (this.incomingDownload) return Promise.reject(new Error("已有文件正在下载。"));
        if (entry.size > FILE_CLIPBOARD_MAX_DOWNLOAD_BYTES) {
            return Promise.reject(new Error("单个文件超过 512 MiB，请改用客户端文件传输。"));
        }
        if (entry.size === 0) {
            return Promise.resolve(new Blob([], { type: "application/octet-stream" }));
        }
        return new Promise((resolve, reject) => {
            const dl = {
                offerId,
                entry,
                label,
                fileSize: entry.size,
                fileReceived: 0,
                readId: 0,
                windowSize: 0,
                windowReceived: 0,
                chunks: [],
                timer: null,
                onWindowDone: null,
                reject,
            };
            this.incomingDownload = dl;
            this.updateProgress(label, 0, entry.size, true);
            this.updateUi();

            const nextWindow = () => {
                if (this.incomingDownload !== dl || this.closed || !this.ready || this.remoteOffer?.id !== offerId) {
                    return reject(new Error("cancelled"));
                }
                if (dl.fileReceived >= dl.fileSize) {
                    const result = new Blob(dl.chunks, { type: "application/octet-stream" });
                    clearTimeout(dl.timer);
                    this.incomingDownload = null;
                    this.updateProgress(null);
                    this.updateUi();
                    resolve(result);
                    return;
                }
                const offset = dl.fileReceived;
                const size = Math.min(FILE_CLIPBOARD_READ_WINDOW, dl.fileSize - offset);
                const readId = ++this.nextReadId;
                dl.readId = readId;
                dl.windowSize = size;
                dl.windowReceived = 0;
                dl.onWindowDone = nextWindow;
                this.resetDownloadTimer();
                if (!this.send("read", packRead(readId, offerId, entry.index, offset, size))) {
                    this.failDownload("发送文件读取请求失败。");
                }
            };
            nextWindow();
        });
    }

    triggerBrowserDownload(blob, filename) {
        const leaf = filename.split(/[\\/]/).pop() || "download.bin";
        const url = URL.createObjectURL(blob);
        const anchor = document.createElement("a");
        anchor.href = url;
        anchor.download = leaf;
        anchor.hidden = true;
        document.body.append(anchor);
        anchor.click();
        setTimeout(() => {
            anchor.remove();
            URL.revokeObjectURL(url);
        }, 60_000);
    }

    async downloadEntry(entry) {
        const offerId = this.remoteOffer?.id;
        if (!offerId || !entry || entry.dir) return;
        const leaf = entry.name.split("\\").pop() || "file";
        try {
            const blob = await this.readFileBlob(offerId, entry, `正在下载：${leaf}`);
            this.triggerBrowserDownload(blob, leaf);
            this.setStatus(`已保存「${leaf}」。`);
        } catch (error) {
            if (error?.message !== "cancelled") {
                this.setStatus(error?.message || "下载失败。");
                this.showNotice?.(error?.message || "下载失败。");
            }
        }
    }

    async downloadAll() {
        const offer = this.remoteOffer;
        if (!offer) return;
        const entries = offer.files.filter(item => !item.dir);
        let done = 0;
        for (const entry of entries) {
            if (this.closed || this.remoteOffer?.id !== offer.id) return;
            const leaf = entry.name.split("\\").pop() || "file";
            try {
                const blob = await this.readFileBlob(offer.id, entry, `(${done + 1}/${entries.length}) ${leaf}`);
                this.triggerBrowserDownload(blob, leaf);
                done += 1;
            } catch (error) {
                if (error?.message !== "cancelled") {
                    this.setStatus(error?.message || "批量下载中断。");
                    this.showNotice?.(error?.message || "批量下载中断。");
                }
                return;
            }
        }
        this.setStatus(`已完成全部 ${done} 个文件下载。`);
        this.showNotice?.(`已完成全部 ${done} 个文件下载。`);
    }

    async copyImageToLocal() {
        const offer = this.remoteOffer;
        const entry = offer?.files.find(item => !item.dir);
        if (!offer || !entry || !isImageFilename(entry.name)) return;
        if (entry.size <= 0 || entry.size > FILE_CLIPBOARD_MAX_IMAGE_COPY_BYTES) {
            this.showNotice?.("图片过大，请直接点击下载。");
            return;
        }
        const leaf = entry.name.split("\\").pop() || "image.png";
        try {
            const blob = await this.readFileBlob(offer.id, entry, `正在读取图片：${leaf}`);
            const bitmap = await createImageBitmap(blob);
            const canvas = document.createElement("canvas");
            canvas.width = bitmap.width;
            canvas.height = bitmap.height;
            const ctx = canvas.getContext("2d");
            if (!ctx) throw new Error("浏览器不支持画布处理。");
            ctx.drawImage(bitmap, 0, 0);
            bitmap.close?.();
            const pngBlob = await new Promise((resolve, reject) => {
                canvas.toBlob(out => (out ? resolve(out) : reject(new Error("图片编码失败。"))), "image/png");
            });
            await navigator.clipboard.write([new ClipboardItem({ "image/png": pngBlob })]);
            this.setStatus(`图片「${leaf}」已复制到本机剪贴板。`);
            this.showNotice?.("图片已复制到本机剪贴板。");
        } catch (error) {
            if (error?.message !== "cancelled") {
                const msg = "写入图片到本机剪贴板失败，可直接点击下载保存。";
                this.setStatus(msg);
                this.showNotice?.(msg);
            }
        }
    }

    clearProgressSoon() {
        clearTimeout(this.progressResetTimer);
        this.progressResetTimer = setTimeout(() => {
            if (!this.incomingDownload && !this.activeHostReads.size) {
                this.updateProgress(null);
            }
        }, 1200);
    }

    updateProgress(label, loaded = 0, total = 0, cancellable = false) {
        if (!this.progressWrap) return;
        clearTimeout(this.progressResetTimer);
        if (!label) {
            this.progressWrap.hidden = true;
            if (this.cancelButton) this.cancelButton.hidden = true;
            return;
        }
        this.progressWrap.hidden = false;
        const pct = total > 0 ? Math.min(100, Math.round((loaded * 100) / total)) : 0;
        if (this.progressLabel) {
            this.progressLabel.textContent = total > 0 ? `${label} (${pct}%)` : label;
        }
        if (this.progressBar) {
            this.progressBar.max = 100;
            this.progressBar.value = pct;
        }
        if (this.cancelButton) this.cancelButton.hidden = !cancellable;
    }

    updateUi(info) {
        const busyDownload = Boolean(this.incomingDownload);
        if (this.pickButton) this.pickButton.disabled = !this.ready;
        if (this.pickDirButton) this.pickDirButton.disabled = !this.ready;

        if (this.clearButton) this.clearButton.hidden = !this.localOffer;
        if (this.localBox && this.localSummary) {
            if (this.localOffer) {
                const count = this.localOffer.sources.filter(item => !item.dir).length;
                const dirs = this.localOffer.sources.length - count;
                const desc = dirs > 0 ? `${count} 个文件 / ${dirs} 个文件夹` : `${count} 个文件`;
                this.localSummary.textContent = `已就绪：${desc} · ${formatByteSize(this.localOffer.totalBytes)}`;
                this.localBox.hidden = false;
            } else {
                this.localBox.hidden = true;
            }
        }

        const remoteFiles = this.remoteOffer?.files.filter(item => !item.dir) || [];
        if (this.emptyBox) this.emptyBox.hidden = remoteFiles.length > 0;
        if (this.remoteBox && this.remoteSummary && this.remoteList) {
            if (!remoteFiles.length) {
                this.remoteBox.hidden = true;
                this.remoteList.replaceChildren();
                if (this.copyImageButton) this.copyImageButton.hidden = true;
                if (this.downloadAllButton) this.downloadAllButton.hidden = true;
            } else {
                this.remoteBox.hidden = false;
                this.remoteSummary.textContent = `被控端 · ${remoteFiles.length} 项 (${formatByteSize(this.remoteOffer.totalBytes)})`;
                const singleImage = remoteFiles.length === 1 && isImageFilename(remoteFiles[0].name) &&
                    remoteFiles[0].size > 0 && remoteFiles[0].size <= FILE_CLIPBOARD_MAX_IMAGE_COPY_BYTES &&
                    window.isSecureContext && typeof ClipboardItem === "function" && Boolean(navigator.clipboard?.write);
                if (this.copyImageButton) {
                    this.copyImageButton.hidden = !singleImage;
                    this.copyImageButton.disabled = busyDownload;
                }
                if (this.downloadAllButton) {
                    this.downloadAllButton.hidden = remoteFiles.length < 2;
                    this.downloadAllButton.disabled = busyDownload;
                }
                const nodes = remoteFiles.map(entry => {
                    const li = document.createElement("li");
                    li.className = "file-clip-item";
                    const normalizedName = entry.name.replace(/\\/g, "/");
                    const slash = normalizedName.lastIndexOf("/");
                    const leaf = slash >= 0 ? normalizedName.slice(slash + 1) : normalizedName;
                    const dirPath = slash >= 0 ? normalizedName.slice(0, slash) : "";
                    const tag = fileTypeTag(leaf);
                    const badge = document.createElement("span");
                    badge.className = "file-clip-badge";
                    badge.dataset.tone = tag.tone;
                    badge.textContent = tag.label;
                    const meta = document.createElement("div");
                    meta.className = "file-clip-meta";
                    const name = document.createElement("span");
                    name.className = "file-clip-name";
                    name.textContent = leaf;
                    name.title = normalizedName;
                    const size = document.createElement("span");
                    size.className = "file-clip-size";
                    size.textContent = dirPath ? `${dirPath} · ${formatByteSize(entry.size)}` : formatByteSize(entry.size);
                    meta.append(name, size);
                    const btn = document.createElement("button");
                    btn.type = "button";
                    btn.className = "mini-action";
                    btn.textContent = entry.size > FILE_CLIPBOARD_MAX_DOWNLOAD_BYTES ? "超限" : "下载";
                    btn.disabled = busyDownload || entry.size > FILE_CLIPBOARD_MAX_DOWNLOAD_BYTES;
                    btn.addEventListener("click", () => this.downloadEntry(entry));
                    li.append(badge, meta, btn);
                    return li;
                });
                this.remoteList.replaceChildren(...nodes);
            }
        }
        this.onStateChange?.(info);
    }

    close() {
        this.closed = true;
        this.listeners.abort();
        clearInterval(this.helloTimer);
        clearTimeout(this.progressResetTimer);
        this.helloTimer = null;
        this.ready = false;
        this.hideDropOverlay();
        this.cancelPendingPublish(false);
        this.cancelDownload(false);
        this.cancelHostReads();
        this.localOffer = null;
        this.remoteOffer = null;
        this.remoteWatchCallback = null;
        this.updateProgress(null);
        this.setStatus("");
        this.updateUi();
        this.onStateChange = null;
    }
}

if (typeof module !== "undefined" && module.exports) {
    module.exports = {
        FILE_CLIPBOARD_ID,
        FILE_CLIPBOARD_MAX_ENTRIES,
        FILE_CLIPBOARD_MAX_MANIFEST,
        FILE_CLIPBOARD_CHUNK_BYTES,
        FILE_CLIPBOARD_READ_WINDOW,
        buildFileClipboardManifest,
        packUint32,
        unpackUint32,
        packRead,
        unpackRead,
        packData,
        unpackData,
        formatByteSize,
        isImageFilename,
        fileTypeTag,
    };
}

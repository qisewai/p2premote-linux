// Optional UI smoke: use Node, OpenSSL, and a separately installed Playwright/Chromium.
// The loopback server fixtures only the host reply, not Windows filesystem or service behavior.
const assert = require("node:assert/strict");
const { execFileSync } = require("node:child_process");
const fs = require("node:fs");
const http = require("node:http");
const https = require("node:https");
const os = require("node:os");
const path = require("node:path");
const { chromium } = require("playwright");
const web = path.resolve(__dirname, "../signaling/cmd/minirtcsignal/web");
const token = "a".repeat(64);

async function checkDesktopKeyboard(page, origin) {
    await page.goto(origin + "/?account=1");
    await page.evaluate(() => {
        window.keysSent = [];
        active = {sequence: 0, control: {
            readyState: "open",
            send(bytes) {
                const packet = new DataView(bytes);
                const kind = packet.getUint8(1);
                if ([input.keyDown, input.keyUp, input.reset].includes(kind)) {
                    keysSent.push([kind, packet.getUint16(2, true)]);
                }
            },
        }};
        Object.defineProperties(desktop, {videoWidth: {value: 1280}, videoHeight: {value: 720}});
        desktopStage.hidden = false;
        form.hidden = true;
    });
    const takeKeys = () => page.evaluate(() => keysSent.splice(0));
    const clickDesktop = () => page.locator("#desktop").click();
    await page.keyboard.press("a");
    assert.deepEqual(await takeKeys(), [], "Body focus must not start keyboard control");
    // Chromium can retain a local caret after the click and route a later
    // composition back to it. Exercise the browser's IME path as well as key events.
    await page.evaluate(() => {
        const editor = document.createElement("textarea");
        editor.id = "local-editor";
        document.body.append(editor);
        editor.focus();
    });
    await page.keyboard.insertText("本机");
    await clickDesktop();
    const cdp = await page.context().newCDPSession(page);
    await cdp.send("Input.imeSetComposition", {text: "ni", selectionStart: 2, selectionEnd: 2});
    await cdp.detach();
    assert.equal(await page.locator("#local-editor").inputValue(), "本机");
    assert.equal(await page.evaluate(() => document.activeElement === desktopStage &&
        desktopStage.tagName === "DIV" && !desktopStage.isContentEditable &&
        document.querySelector("#paste-target").hidden), true);
    for (const [shift, scan] of [["ShiftLeft", 0x2a], ["ShiftRight", 0x36]]) {
        await page.keyboard.press(shift + "+Slash");
        assert.deepEqual(await takeKeys(), [[5, scan], [5, 0x35], [6, 0x35], [6, scan]]);
    }
    const prevented = await page.evaluate(() => {
        const fire = (type, code, repeat = false) => !desktopStage.dispatchEvent(new KeyboardEvent(type, {
            bubbles: true, cancelable: true, code, key: "Process", keyCode: 229, isComposing: true, repeat,
        }));
        const results = [fire("keydown", "KeyA"), fire("keydown", "KeyA", true), fire("keyup", "KeyA")];
        fire("keydown", "Unidentified");
        desktopStage.dispatchEvent(new CompositionEvent("compositionend", {data: "测试", bubbles: true}));
        return results;
    });
    assert.deepEqual(prevented, [true, true, true]);
    assert.deepEqual(await takeKeys(), [[5, 0x1e], [5, 0x1e], [6, 0x1e]]);
    await page.keyboard.down("ShiftRight");
    await page.evaluate(() => desktopStage.blur());
    await page.keyboard.up("ShiftRight");
    assert.deepEqual(await takeKeys(), [[5, 0x36], [7, 0]]);
    await page.keyboard.press("a");
    assert.deepEqual(await takeKeys(), [[5, 0x1e], [6, 0x1e]], "Recover unclaimed focus only once");
    await page.evaluate(() => {
        sessionTools.hidden = false;
        controlCenter.focus();
    });
    await page.keyboard.press("b");
    await page.evaluate(() => controlCenter.blur());
    await page.keyboard.press("c");
    assert.deepEqual(await takeKeys(), [[7, 0]], "Toolbar keys leaked to the host");
    await clickDesktop();
    await page.evaluate(() => { active.viewOnly = true; });
    await page.keyboard.press("a");
    assert.deepEqual(await takeKeys(), [], "View-only input");
    await page.evaluate(() => { active = undefined; });
}

async function checkRemotePaste(page, origin) {
    await page.goto(origin + "/?lan-service=1");
    await page.evaluate(() => {
        window.localText = "old controller text";
        window.hostWrites = [];
        window.shortcuts = [];
        Object.defineProperty(navigator, "permissions", {value: undefined});
        Object.defineProperty(navigator, "clipboard", {value: {
            readText: async () => window.localText,
            writeText: async () => { throw new Error("Clipboard write denied"); },
        }});
        const channel = Object.assign(new EventTarget(), {
            readyState: "open", bufferedAmount: 0,
            send(data) {
                const {type, payload} = readClipboardPacket(data);
                if (type === "write_text") window.hostWrites.push(payload.slice(payload.indexOf("\n") + 1));
            },
        });
        desktopStage.hidden = false;
        desktopStage.focus();
        const clipboard = new LanClipboard(channel, () => channel, desktopStage, key => window.shortcuts.push(key));
        window.resets = 0;
        active = {clipboard, sequence: 0, control: {readyState: "open", send(bytes) {
            if (new DataView(bytes).getUint8(1) === input.reset) ++window.resets;
        }}};
        // Use the mocked readText path without touching the test machine's clipboard.
        desktopStage.addEventListener("keydown", event => {
            if (event.code !== "KeyV" || !event.ctrlKey || event.defaultPrevented) return;
            window.pasteFocus = document.activeElement.id;
            event.preventDefault();
        });
        window.deliver = (type, value = "") => {
            const payload = clipboard.pending && type !== "clipboard_changed" ? clipboard.pending.id + "\n" + value : value;
            clipboard.receive(clipboardPacket(type, payload));
        };
        clipboard.receive(clipboardPacket("manual_ready", "1"));
        clipboard.receive(clipboardPacket("copy_supported", "1"));
        clipboard.readPermission = {state: "granted"};
    });
    const paste = () => page.keyboard.press("Control+v");
    await page.locator("#file-clip-toggle").click();
    assert.equal(await page.locator("#file-clipboard-controls").isVisible(), true);
    await page.locator("#close-clipboard").click();
    assert.equal(await page.locator("#file-clipboard-controls").isHidden(), true);
    assert.equal(await page.locator("#file-clip-toggle").getAttribute("aria-expanded"), "false");
    // Menu actions on the host only produce mouse input and a change notice.
    // A focus-triggered write can arrive on the plugin channel after the click.
    await page.evaluate(async () => {
        desktopStage.blur();
        desktopStage.focus();
        await new Promise(resolve => setTimeout(resolve, 0));
    });
    assert.deepEqual(await page.evaluate(() => hostWrites), [], "First click sent controller clipboard text");
    await page.evaluate(async () => {
        deliver("clipboard_changed");
        desktopStage.blur();
        window.localText = "unrelated controller text";
        desktopStage.focus();
        await new Promise(resolve => setTimeout(resolve, 0));
    });
    assert.deepEqual(await page.evaluate(() => hostWrites), [], "Refocusing overwrote a host menu copy");
    await page.keyboard.press("Control+c");
    await page.evaluate(() => {
        deliver("copy_armed");
        deliver("text_result", "new remote text");
    });
    await page.waitForFunction(() => !active.clipboard.localWrite);
    await paste();
    await paste();
    assert.deepEqual(await page.evaluate(() => hostWrites), [], "Stale controller text replaced the remote copy");
    assert.deepEqual(await page.evaluate(() => shortcuts), ["KeyC", "KeyV", "KeyV"]);
    await page.keyboard.press("Control+x");
    await paste();
    assert.deepEqual(await page.evaluate(() => hostWrites), [], "Pasting after cut replaced the remote clipboard");
    assert.deepEqual(await page.evaluate(() => shortcuts), ["KeyC", "KeyV", "KeyV", "KeyV"]);
    await page.keyboard.press("Control+c");
    await paste();
    await page.evaluate(() => {
        deliver("copy_armed");
        deliver("text_result", "");
    });
    assert.deepEqual(await page.evaluate(() => shortcuts.slice(-2)), ["KeyC", "KeyV"],
        "A quick paste of non-text data must stay on the host");
    await page.evaluate(() => {
        desktopStage.blur();
        window.localText = "new controller text";
        desktopStage.focus();
    });
    const beforeAck = await page.evaluate(() => shortcuts.length);
    const beforePasteResets = await page.evaluate(() => resets);
    await paste();
    await page.waitForFunction(() => active.clipboard.pending?.type === "write_text");
    assert.equal(await page.evaluate(() => pasteFocus), "paste-target");
    assert.equal(await page.evaluate(() => document.activeElement === desktopStage &&
        active.clipboard.pasteTarget.hidden), true);
    assert.equal(await page.evaluate(() => resets), beforePasteResets, "Paste released Ctrl prematurely");
    assert.deepEqual(await page.evaluate(() => hostWrites), ["new controller text"]);
    assert.equal(await page.evaluate(() => shortcuts.length), beforeAck);
    await page.evaluate(() => deliver("text_written"));
    assert.deepEqual(await page.evaluate(count => shortcuts.slice(count), beforeAck), ["KeyV"]);
    const beforeMenuCopy = await page.evaluate(() => shortcuts.length);
    await page.evaluate(() => {
        active.clipboard.readPermission = {state: "denied"};
        deliver("clipboard_changed");
    });
    await paste();
    assert.deepEqual(await page.evaluate(count => shortcuts.slice(count), beforeMenuCopy), ["KeyV"]);
    assert.equal(await page.evaluate(() => active.clipboard.localPaste === undefined), true);
    await page.evaluate(() => {
        desktopStage.blur();
        desktopStage.focus();
        active.clipboard.readPermission = {state: "granted"};
        navigator.clipboard.readText = () => new Promise(resolve => { window.finishRead = resolve; });
    });
    await paste();
    await page.waitForFunction(() => !!window.finishRead);
    await page.keyboard.press("Control+x");
    await page.evaluate(() => window.finishRead("stale paste read"));
    await paste();
    assert.deepEqual(await page.evaluate(() => hostWrites), ["new controller text"],
        "An earlier paste read must not overwrite a later remote cut");
    assert.equal(await page.evaluate(() => shortcuts.length), beforeMenuCopy + 2);
    await page.evaluate(() => {
        const clipboard = active.clipboard;
        clipboard.text.value = "sidebar text";
        clipboard.text.dispatchEvent(new Event("input"));
        clipboard.sendButton.click();
        deliver("text_written");
    });
    assert.deepEqual(await page.evaluate(() => hostWrites), ["new controller text", "sidebar text"]);
    assert.equal(await page.evaluate(() => shortcuts.length), beforeMenuCopy + 2, "Send must not trigger a paste");
    await page.evaluate(() => {
        navigator.clipboard.writeText = async text => { window.localText = text; };
        Object.defineProperties(desktop, {videoWidth: {value: 1280}, videoHeight: {value: 720}});
        form.hidden = true;
        desktopStage.focus();
        deliver("clipboard_changed");
    });
    assert.equal(await page.evaluate(() => !!active.clipboard.pending), false, "Unsolicited clipboard read");
    const menuCopy = async () => {
        await page.locator("#desktop").click();
        await page.evaluate(() => deliver("clipboard_changed"));
        assert.equal(await page.evaluate(() => active.clipboard.pending?.type), "read_text");
    };
    await menuCopy();
    await page.evaluate(() => deliver("text_result", "被控端菜单复制"));
    assert.equal(await page.evaluate(() => localText), "被控端菜单复制");
    assert.equal(await page.evaluate(() => document.activeElement === desktopStage), true);
    await page.evaluate(() => deliver("clipboard_changed"));
    assert.equal(await page.evaluate(() => !!active.clipboard.pending), false, "A click can trigger only one read");
    await menuCopy();
    await page.evaluate(() => {
        const id = active.clipboard.pending.id;
        desktopStage.blur();
        desktopStage.focus();
        active.clipboard.receive(clipboardPacket("text_result", id + "\nstale remote text"));
    });
    assert.equal(await page.evaluate(() => localText), "被控端菜单复制", "A late response overwrote local text after blur");
    const copies = await page.evaluate(() => shortcuts.length);
    await page.keyboard.press("Control+c");
    await page.waitForFunction(() => shortcuts.at(-1) === "KeyC");
    await page.evaluate(() => {
        deliver("copy_armed");
        deliver("text_result", "slow remote copy");
    });
    assert.equal(await page.evaluate(() => localText), "slow remote copy");
    assert.deepEqual(await page.evaluate(n => shortcuts.slice(n), copies), ["KeyC"], "Late acknowledgement duplicated Ctrl+C");
    await page.keyboard.press("Control+c");
    await page.waitForFunction(n => shortcuts.length === n + 2, copies);
    await page.evaluate(() => {
        const id = active.clipboard.pending.id;
        deliver("clipboard_changed");
        active.clipboard.receive(clipboardPacket("copy_armed", id + "\n"));
        deliver("text_result", "input arrived first");
    });
    assert.equal(await page.evaluate(() => localText), "input arrived first");
    assert.deepEqual(await page.evaluate(n => shortcuts.slice(n), copies), ["KeyC", "KeyC"]);
    // Leaving during a native paste must cancel the outstanding read and keep
    // subsequent keystrokes in the sidebar, even if the read finishes later.
    await page.evaluate(() => {
        desktopStage.blur();
        desktopStage.focus();
        window.finishRead = undefined;
    });
    await page.keyboard.down("Control");
    await page.keyboard.down("v");
    await page.waitForFunction(() => !!window.finishRead);
    await page.locator("#file-clip-toggle").click();
    await page.keyboard.up("v");
    await page.keyboard.up("Control");
    await page.locator("#clipboard-text").fill("本机");
    await page.evaluate(() => window.finishRead("discard this paste"));
    await page.keyboard.press("a");
    assert.equal(await page.locator("#clipboard-text").inputValue(), "本机a");
    assert.equal(await page.evaluate(() => active.clipboard.pasteTarget.hidden), true);
    assert.deepEqual(await page.evaluate(() => hostWrites), ["new controller text", "sidebar text"]);
    await page.evaluate(() => active.clipboard.close());
}

async function checkConnectionCodeRetry(page, origin) {
    const unavailable = "机器号或验证码不正确，或设备暂不可连接";
    const attempts = [];
    await page.routeWebSocket(/\/signal\/web$/, socket => {
        socket.onMessage(message => {
            const event = JSON.parse(message);
            if (event.type !== "join_machine_browser") return;
            attempts.push(event.payload);
            if (attempts.length < 3) socket.send(JSON.stringify({type: "error", payload: unavailable}));
        });
    });
    await page.goto(origin + "/?account=1");
    await page.evaluate(() => {
        window.savedDevices = [];
        window.endedConnections = 0;
        window.addEventListener("web-device-saved", event => window.savedDevices.push(event.detail));
        window.addEventListener("web-device-ended", () => ++window.endedConnections);
        window.dispatchEvent(new CustomEvent("web-device-connect", {detail: {
            device: "123456789", code: "old-code",
            saveOnCodeRetry: {replaceOnly: true},
        }}));
    });

    const prompt = page.getByRole("dialog", {name: "重新输入连接码"});
    const code = prompt.getByLabel("被控端当前的连接码");
    const reconnect = prompt.getByRole("button", {name: "重新连接"});
    await prompt.getByText(unavailable).waitFor();
    await code.fill("short");
    await reconnect.click();
    await prompt.getByRole("alert").waitFor();
    assert.deepEqual(attempts, ["123456789"]);
    await code.fill("wrong-code");
    await reconnect.click();
    await prompt.getByText(unavailable).waitFor();
    assert.equal(await code.inputValue(), "");
    assert.equal(await page.evaluate(() => window.endedConnections), 0);
    assert.deepEqual(await page.evaluate(() => window.savedDevices), []);
    await code.fill("current-code");
    await code.press("Enter");
    await prompt.waitFor({state: "hidden"});
    await page.waitForFunction(() => active?.code === "current-code" && active.socket.readyState === WebSocket.OPEN);
    await page.evaluate(() => {
        Object.defineProperty(desktop, "videoWidth", {value: 1280});
        active.control = {readyState: "open", send() {}};
        startDesktop(active);
    });
    assert.deepEqual(attempts, ["123456789", "123456789", "123456789"]);
    assert.deepEqual(await page.evaluate(() => window.savedDevices), [
        {number: "123456789", code: "current-code", replaceOnly: true},
    ]);

    await page.routeWebSocket(/\/signal$/, socket => {
        socket.send(JSON.stringify({type: "error", payload: "本机连接码已过期"}));
    });
    await page.goto(origin + "/?lan-service=1");
    await page.locator("#code").fill("expired-code");
    await page.locator("#start").click();
    await prompt.getByText("本机连接码已过期").waitFor();
    await page.keyboard.press("Escape");
    await prompt.waitFor({state: "hidden"});
    assert.equal(await page.evaluate(() => active === undefined && codeRetry === undefined), true);
    assert.equal(await page.locator("#start").isEnabled(), true);
}

async function main() {
    const temp = fs.mkdtempSync(path.join(os.tmpdir(), "p2p-browser-smoke-"));
    let browser, secure, plain, origin;
    let observedUpload = false, holdUpload = false, uploadPaused, finishUpload, fixtureError;
    const serve = async (request, response) => {
        const url = new URL(request.url, origin);
        if (url.pathname === "/api/lan-file") {
            assert.equal(request.headers["x-p2p-file-token"], token);
            assert.equal(decodeURIComponent(request.headers["x-p2p-file-name"]), "测试.txt");
            if (request.method === "POST") {
                assert.equal(request.headers.origin, origin);
                assert.equal(request.headers["content-type"], "application/octet-stream");
                assert.equal(request.headers["content-length"], "5");
                const chunks = [];
                for await (const chunk of request) chunks.push(chunk);
                assert.equal(Buffer.concat(chunks).toString(), "hello");
                observedUpload = true;
                if (holdUpload) {
                    await new Promise(resolve => { finishUpload = resolve; uploadPaused(); });
                }
                response.writeHead(201, {"content-length": "0"}).end();
            } else {
                assert.equal(request.method, "GET");
                response.writeHead(200, {"content-type": "application/octet-stream", "content-length": "5"}).end("world");
            }
            return;
        }
        const names = {
            "/": ["index.html", "text/html; charset=utf-8"],
            "/lan-auth.js": ["lan-auth.js", "application/javascript; charset=utf-8"],
            "/clipboard-sync.js": ["clipboard-sync.js", "application/javascript; charset=utf-8"],
            "/viewer.js": ["viewer.js", "application/javascript; charset=utf-8"],
            "/viewer.css": ["viewer.css", "text/css; charset=utf-8"],
        };
        if (!names[url.pathname]) return response.writeHead(404).end();
        const [name, contentType] = names[url.pathname];
        let body = fs.readFileSync(path.join(web, name), "utf8");
        if (url.searchParams.has("account") && name === "index.html") {
            body = body.replace("</head>", '<meta name="p2premote-account" content="1"></head>');
        }
        if (url.searchParams.has("lan-service") && name === "index.html") {
            body = body.replace('<script src="/viewer.js"',
                '<script src="/lan-auth.js" defer></script><script src="/clipboard-sync.js" defer></script><script src="/viewer.js"');
        }
        response.writeHead(200, {"content-type": contentType, "content-security-policy":
            "default-src 'self'; connect-src 'self'; object-src 'none'; base-uri 'none'"}).end(body);
    };
    const handler = (req, res) => serve(req, res).catch(error => {
        fixtureError = error;
        res.writeHead(500).end();
        uploadPaused?.();
    });
    const listen = server => new Promise((resolve, reject) => {
        server.once("error", reject).listen(0, "127.0.0.1", () => resolve(server.address().port));
    });
    try {
        const key = path.join(temp, "key.pem"), cert = path.join(temp, "cert.pem");
        execFileSync("openssl", ["req", "-x509", "-newkey", "rsa:2048", "-nodes", "-days", "1",
            "-subj", "/CN=127.0.0.1", "-keyout", key, "-out", cert], {stdio: "ignore"});
        secure = https.createServer({key: fs.readFileSync(key), cert: fs.readFileSync(cert)}, handler);
        plain = http.createServer(handler);
        origin = `https://127.0.0.1:${await listen(secure)}`;
        const plainOrigin = `http://127.0.0.1:${await listen(plain)}`;
        browser = await chromium.launch({executablePath: process.env.PLAYWRIGHT_CHROMIUM_EXECUTABLE || undefined});
        const page = await browser.newPage({ignoreHTTPSErrors: true});
        page.setDefaultTimeout(8000);
        // Supply the same accepted message the authorized WSS connection would
        // send, without replacing the real browser HTTP requests with interception.
        const authorize = () => page.evaluate(async grant => {
            active = {
                socket: {readyState: WebSocket.CLOSED, close() {}},
                peer: {close() {}},
                hostProof: "test-proof", authorizedIce: true, mediaStarted: true,
            };
            await receiveSignal(active, {type: "accepted", payload: "control", hmac: "test-proof", file_token: grant});
            sessionTools.hidden = false;
        }, token);
        await page.goto(origin);
        assert.equal(await page.locator("#lan-file-controls").isHidden(), true);
        await authorize();
        await page.locator("#control-center").click();
        const workspace = page.locator("#workspace");
        const theme = await workspace.getAttribute("data-theme");
        assert.ok(["light", "dark"].includes(theme));
        await page.locator("#session-theme").click();
        assert.notEqual(await workspace.getAttribute("data-theme"), theme);
        await page.keyboard.press("Escape");
        assert.equal(await page.locator("#quality-panel").isHidden(), true);
        assert.equal(await page.locator("#control-center").getAttribute("aria-expanded"), "false");
        await page.locator("#toolbar-toggle").click();
        assert.equal(await page.locator("#toolbar-controls").isHidden(), true);
        await page.locator("#toolbar-toggle").click();
        await page.locator("#control-center").click();
        await page.locator("#session-theme").click();
        assert.equal(await workspace.getAttribute("data-theme"), theme);
        await page.locator("#lan-file-controls summary").click();
        await page.locator("#lan-upload-file").setInputFiles({
            name: "测试.txt", mimeType: "text/plain", buffer: Buffer.from("hello"),
        });
        await page.locator("#lan-upload").click();
        await page.getByText("已保存到被控端。").waitFor();
        assert.equal(observedUpload, true);

        await page.locator("#lan-download-name").fill("测试.txt");
        await page.locator("#lan-download").click();
        await page.getByText("下载完成，点「保存到本机」。").waitFor();
        const saved = page.waitForEvent("download", {timeout: 8000});
        await page.locator("#lan-download-save").click();
        const download = await saved;
        assert.equal(download.suggestedFilename(), "测试.txt");
        assert.equal(fs.readFileSync(await download.path(), "utf8"), "world");

        holdUpload = true;
        const paused = new Promise(resolve => { uploadPaused = resolve; });
        await page.locator("#lan-upload").click();
        await paused;
        if (fixtureError) throw fixtureError;
        assert.notEqual(await page.locator("#lan-transfer-status").textContent(), "已保存到被控端。");
        await page.locator("#disconnect").click();
        assert.equal(await page.locator("#lan-file-controls").isHidden(), true);
        assert.equal(await page.evaluate(() => active === undefined), true);
        finishUpload();

        for (const address of [plainOrigin, origin + "/?account=1"]) {
            await page.goto(address);
            await authorize();
            assert.equal(await page.locator("#lan-file-controls").isHidden(), true);
        }
        await page.goto(origin + "/?account=1");
        await page.evaluate(() => {
            let timestamp = 0;
            window.mediaRequests = [];
            Object.defineProperty(desktop, "videoWidth", {value: 1280});
            active = {
                mediaFps: new Set([60]), mediaSequence: 0,
                control: {readyState: "open", bufferedAmount: 0, send(bytes) {
                    const packet = new DataView(bytes);
                    if (packet.getUint8(0) === 5) mediaRequests.push([packet.getUint8(1), packet.getUint32(8, true)]);
                }},
                socket: {readyState: WebSocket.CLOSED, close() {}},
                peer: {close() {}, getStats() {
                    timestamp += 300;
                    return Promise.resolve(new Map([["video", {
                        id: "video", type: "inbound-rtp", kind: "video", timestamp,
                        bytesReceived: timestamp * 150, packetsReceived: timestamp / 5, packetsLost: 0,
                    }]]));
                }},
            };
            startDesktop(active);
            requestMediaSettings(active, defaultQuality);
        });
        assert.equal(await page.locator('[data-mode="automatic"]').count(), 0);
        assert.deepEqual(await page.evaluate(() => window.mediaRequests), [[2, 14000000]]);
        await page.locator("#disconnect").click();
        assert.equal(await page.evaluate(() => active === undefined), true);
        const handoff = await page.evaluate(() => {
            const control = {};
            const peer = {close() {}};
            const relay = {committing: true, peer: {close() {}}};
            const session = {
                peer, control, relay,
                socket: {readyState: WebSocket.CLOSED, close() {}},
            };
            active = session;
            bindControl(session, control, peer);
            control.onclose();
            const waitingForConfirmation = active === session && session.relay === relay;
            if (waitingForConfirmation) abortRelay(session, false);
            return {waitingForConfirmation, stoppedAfterAbort: active === undefined};
        });
        assert.deepEqual(handoff, {waitingForConfirmation: true, stoppedAfterAbort: true});
        const relayClick = await page.evaluate(() => {
            const requests = [];
            const session = {
                canRelay: true, mediaStarted: true,
                peer: {close() {}},
                socket: {readyState: WebSocket.OPEN, close() {}, send(message) {
                    requests.push(JSON.parse(message).type);
                }},
            };
            active = session;
            renderRelayStatus(session);
            relayStart.click();
            if (session.relay) session.relay.id = "a".repeat(22);
            relayStart.dispatchEvent(new MouseEvent("click", {bubbles: true}));
            const result = {keptPending: Boolean(session.relay), disabled: relayStart.disabled, requests: [...requests]};
            stop(session);
            return result;
        });
        assert.deepEqual(relayClick, {keptPending: true, disabled: true, requests: ["relay_start"]});
        await page.goto(origin + "/?account=1");
        const mediaGate = await page.evaluate(async () => {
            const requests = [];
            const makeSource = color => {
                const canvas = document.createElement("canvas");
                canvas.width = canvas.height = 16;
                const context = canvas.getContext("2d");
                const stream = canvas.captureStream(30);
                const repaint = setInterval(() => {
                    context.fillStyle = color;
                    context.fillRect(0, 0, 16, 16);
                }, 40);
                return {stream, repaint};
            };
            const old = makeSource("red"), next = makeSource("lime");
            desktopStage.hidden = false;
            desktop.srcObject = old.stream;
            await desktop.play();
            const video = {type: "inbound-rtp", kind: "video", transportId: "transport", framesReceived: 0};
            const stats = new Map([
                ["video", video],
                ["transport", {selectedCandidatePairId: "pair"}],
                ["pair", {localCandidateId: "local", remoteCandidateId: "remote"}],
                ["local", {candidateType: "relay"}],
                ["remote", {candidateType: "srflx"}],
            ]);
            const relay = {
                id: "a".repeat(22), mode: "relay", videoTrack: next.stream.getVideoTracks()[0],
                control: {readyState: "open", send() {}},
                peer: {getStats: async () => stats, close() {}},
            };
            const session = {
                canRelay: true, mediaStarted: true, relay, peer: {close() {}},
                socket: {readyState: WebSocket.OPEN, close() {}, send(message) {
                    requests.push(JSON.parse(message).type);
                }},
            };
            active = session;
            await maybeCommitRelay(session);
            const beforeVideo = requests.length;
            const frameCallback = desktop.requestVideoFrameCallback.bind(desktop);
            let present;
            desktop.requestVideoFrameCallback = callback => frameCallback((...args) => {
                present = () => callback(...args);
            });
            video.framesReceived = 1;
            await maybeCommitRelay(session);
            const beforePreview = requests.length;
            await new Promise(resolve => setTimeout(resolve, 3000));
            await maybeCommitRelay(session);
            const previewStillPending = session.relay === relay && !relay.committing && requests.length === 0;
            delete desktop.requestVideoFrameCallback;
            present();
            await maybeCommitRelay(session);
            await maybeCommitRelay(session);
            applyRelay(session, relay.id);
            const output = document.createElement("canvas").getContext("2d");
            output.drawImage(desktop, 0, 0);
            const [red, green] = output.getImageData(0, 0, 1, 1).data;
            const result = {beforeVideo, beforePreview, previewStillPending, requests: [...requests],
                presentedNewVideo: green > 200 && red < 40, overlayHidden: relayFrame.hidden};
            stop(session);
            for (const source of [old, next]) {
                clearInterval(source.repaint);
                source.stream.getTracks().forEach(track => track.stop());
            }
            return result;
        });
        assert.deepEqual(mediaGate, {beforeVideo: 0, beforePreview: 0, previewStillPending: true, requests: ["relay_commit"],
            presentedNewVideo: true, overlayHidden: true});
        const sound = await page.evaluate(async () => {
            const context = new AudioContext();
            const audioTrack = context.createMediaStreamDestination().stream.getAudioTracks()[0];
            const settings = [];
            const session = active = {
                mediaStarted: true, sequence: 0, audioTrack, peer: {close() {}},
                socket: {readyState: WebSocket.CLOSED, close() {}},
                control: {readyState: "open", send(data) {
                    const packet = new DataView(data);
                    if (packet.getUint8(1) === input.audioSettings) settings.push(packet.getUint16(2, true));
                }},
            };
            desktopAudio.play = () => Promise.reject(new DOMException("User gesture required", "NotAllowedError"));
            syncDesktopAudio(session);
            await Promise.resolve();
            const blocked = active === session && !desktopSound.checked && !soundStatus.hidden;
            delete desktopAudio.play;
            desktopSound.click();
            const enabled = desktopSound.checked && desktopAudio.srcObject?.getAudioTracks()[0] === audioTrack;
            desktopSound.click();
            const muted = desktopAudio.paused;
            session.viewOnly = true;
            syncDesktopAudio(session);
            const viewOnly = soundCard.hidden && !desktopAudio.srcObject;
            stop(session);
            audioTrack.stop();
            await context.close();
            return {blocked, enabled, muted, viewOnly, settings};
        });
        assert.deepEqual(sound, {blocked: true, enabled: true, muted: true, viewOnly: true, settings: [1, 0, 1, 0]});
        console.log("PASS blocked autoplay leaves video connected and the speaker switch retries and mutes audio");
        await checkConnectionCodeRetry(page, origin);
        await checkDesktopKeyboard(page, origin);
        console.log("PASS physical keys during IME composition, both Shift keys, focus recovery and view-only mode");
        await checkRemotePaste(page, origin);
        console.log("PASS host menu copy across focus changes, shortcuts, and explicit clipboard sends");
        console.log("PASS LAN browser transfers, manual bitrate, and LAN and account connection code retry");
        console.log("PASS closing the old control channel waits for the relay commit result");
        console.log("PASS a repeated click leaves the relay switch pending");
        console.log("PASS the relay commits only after the player presents pixels from the new source");
    } catch (error) {
        throw fixtureError || error;
    } finally {
        finishUpload?.();
        try { await browser?.close(); } finally {
            secure?.closeAllConnections();
            plain?.closeAllConnections();
            secure?.close();
            plain?.close();
            fs.rmSync(temp, {recursive: true, force: true});
        }
    }
}

main().catch(error => { console.error(error); process.exitCode = 1; });

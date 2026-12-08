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
            "/viewer.js": ["viewer.js", "application/javascript; charset=utf-8"],
            "/viewer.css": ["viewer.css", "text/css; charset=utf-8"],
        };
        if (!names[url.pathname]) return response.writeHead(404).end();
        const [name, contentType] = names[url.pathname];
        let body = fs.readFileSync(path.join(web, name), "utf8");
        if (url.searchParams.has("account") && name === "index.html") {
            body = body.replace("</head>", '<meta name="p2premote-account" content="1"></head>');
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
            window.rateFeedback = [];
            Object.defineProperty(desktop, "videoWidth", {value: 1280});
            active = {
                browserFeedbackEnabled: true,
                control: {readyState: "open", bufferedAmount: 0, send(bytes) {
                    const packet = new DataView(bytes);
                    if (packet.getUint8(0) === 5 && packet.getUint8(1) === 7) rateFeedback.push(packet.getUint16(12, true));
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
        });
        await page.waitForFunction(() => window.rateFeedback.length >= 2);
        assert.deepEqual(await page.evaluate(() => window.rateFeedback.slice(0, 2)), [65535, 65535]);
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
            desktop.hidden = false;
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
        console.log("PASS LAN browser uploads, downloads, disconnect, HTTPS, account scope and feedback without an ICE pair");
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

"use strict";

(() => {
    const byId = id => document.getElementById(id);
    const login = byId("web-login");
    const signIn = byId("web-sign-in");
    const signOut = byId("web-sign-out");
    const refresh = byId("web-refresh");
    const password = byId("web-password");
    const devicesPanel = byId("web-devices");
    const downloads = byId("web-downloads");
    const list = byId("web-device-list");
    const empty = byId("web-device-empty");
    const status = byId("status");
    const connect = byId("web-connect-button");
    const code = byId("web-machine-code");
    const machine = byId("web-machine-number");
    const remember = byId("web-remember-device");
    const search = byId("web-search");
    const guide = byId("web-guide");
    const identity = byId("web-identity");
    const encoder = new TextEncoder();
    const utf8 = new TextDecoder();
    const storageKey = "p2premote:account-book-key:v1";
    const numberPattern = /^[1-9]\d{8}$/;
    const codePattern = /^[!-~]{8,64}$/;
    let username = "";
    let secret;
    let running = false;
    let connecting = false;
    let saving = Promise.resolve();
    let target;
    let sessionTimer;
    let retryDelay = 3000;
    let retryDevices = false;
    let checking = false;

    byId("web-help").addEventListener("click", () => guide.showModal());
    guide.querySelector("button").addEventListener("click", () => guide.close());

    function reveal(field, visible) {
        field.type = visible ? "text" : "password";
        const button = field.nextElementSibling;
        button.setAttribute("aria-pressed", String(visible));
        button.setAttribute("aria-label", (visible ? "隐藏" : "显示") + (field === code ? "连接码" : "密码"));
    }
    for (const field of [password, code]) {
        field.nextElementSibling.addEventListener("click", () => reveal(field, field.type === "password"));
    }
    remember.addEventListener("change", () => { byId("web-note").hidden = !remember.checked; });
    machine.addEventListener("paste", event => {
        const number = event.clipboardData?.getData("text/plain").replace(/[\s-]/g, "");
        if (numberPattern.test(number)) {
            event.preventDefault();
            machine.value = number;
            code.focus();
        }
    });

    function reportError(error) {
        status.dataset.error = "";
        status.textContent = error instanceof TypeError ? "无法连接账号服务，请检查网络后重试。" : error.message;
    }

    function filterDevices() {
        const query = search.value.trim().toLowerCase();
        const digits = query.replace(/[\s-]/g, "");
        let shown = 0;
        for (const row of list.children) {
            row.hidden = !row.querySelector("strong").textContent.toLowerCase().includes(query) &&
                !(digits && row.querySelector("small").textContent.includes(digits));
            if (!row.hidden) shown++;
        }
        empty.hidden = shown > 0;
        empty.querySelector("strong").textContent = query ? "没有匹配的设备" : "暂无已保存的设备";
        empty.querySelector("p").textContent = query ? "请换个备注或机器号试试。" : "连接时勾选保存，下次即可从这里直接连接。";
    }
    search.addEventListener("input", filterDevices);

    function base64(bytes) {
        let binary = "";
        for (let offset = 0; offset < bytes.length; offset += 8192) {
            binary += String.fromCharCode(...bytes.subarray(offset, offset + 8192));
        }
        return btoa(binary).replaceAll("+", "-").replaceAll("/", "_").replace(/=+$/, "");
    }

    function decode(value) {
        const encoded = value.replaceAll("-", "+").replaceAll("_", "/");
        return Uint8Array.from(atob(encoded), character => character.charCodeAt(0));
    }

    async function request(path, method = "GET", body) {
        const response = await fetch(`/api/v2/web/${path}`, {
            method,
            signal: AbortSignal.timeout(15000),
            headers: body === undefined ? undefined : { "Content-Type": "application/json" },
            body: body === undefined ? undefined : JSON.stringify(body),
        });
        if (response.status === 204) return;
        const data = await response.json().catch(() => ({}));
        if (!response.ok) {
            const error = new Error(data.error || "账号服务暂不可用，请稍后重试。");
            error.status = response.status;
            throw error;
        }
        return data;
    }

    function setControls() {
        signIn.disabled = running;
        signOut.disabled = refresh.disabled = connect.disabled = running || connecting;
        for (const button of list.querySelectorAll("button")) button.disabled = running || connecting;
        const signingIn = running && !login.hidden;
        signIn.setAttribute("aria-busy", String(signingIn));
        signIn.querySelector("span").textContent = signingIn ? "正在登录…" : "登录";
        refresh.setAttribute("aria-busy", String(running && !devicesPanel.hidden));
        if (target) {
            target.setAttribute("aria-busy", String(connecting));
            target.querySelector("span").textContent = connecting ? "连接中" : target === connect ? "连接设备" : "连接";
            if (!connecting) target = undefined;
        }
    }

    function showLogin() {
        clearTimeout(sessionTimer);
        retryDevices = false;
        secret?.fill(0);
        secret = undefined;
        username = "";
        byId("web-connect-machine").reset();
        byId("web-note").hidden = true;
        reveal(code, false);
        search.value = "";
        identity.textContent = "";
        identity.parentElement.hidden = true;
        try { sessionStorage.removeItem(storageKey); } catch {}
        list.replaceChildren();
        downloads.hidden = true;
        downloads.replaceChildren();
        devicesPanel.hidden = true;
        login.hidden = false;
    }

    function connectTo(device, {save, saveOnCodeRetry} = {}, button = connect) {
        delete status.dataset.error;
        target = button;
        connecting = true;
        setControls();
        window.dispatchEvent(new CustomEvent("web-device-connect", {detail: {
            device: device.number, code: device.code, save, saveOnCodeRetry,
        }}));
    }

    async function loadDownloads() {
        const session = secret;
        try {
            const response = await fetch("/api/v2/web/downloads", {redirect: "error"});
            const html = response.ok ? await response.text() : "";
            if (session !== secret || devicesPanel.hidden) return;
            if (response.status === 401) return showLogin();
            // The fragment is rendered by the account server's HTML template.
            downloads.innerHTML = html;
            downloads.hidden = !html;
        } catch {
            // An optional download server failure must not block remote control.
        }
    }

    function showDevices(devices) {
        const rows = devices.map(device => {
            const row = byId("web-device-row").content.firstElementChild.cloneNode(true);
            const name = row.querySelector("strong");
            name.textContent = name.title = device.name || "未命名设备";
            row.querySelector("small").textContent = device.number;
            const button = row.querySelector("button");
            button.setAttribute("aria-label", `连接 ${device.name || device.number}`);
            button.addEventListener("click", () => connectTo(device, {saveOnCodeRetry: {replaceOnly: true}}, button));
            return row;
        });
        list.replaceChildren(...rows);
        byId("web-count").textContent = rows.length;
        byId("web-search-field").hidden = !rows.length;
        if (!rows.length) search.value = "";
        filterDevices();
        identity.textContent = username;
        identity.parentElement.hidden = false;
        login.hidden = true;
        devicesPanel.hidden = false;
        loadDownloads();
    }

    async function deriveKey(salt) {
        if (salt.length !== 16 || !secret) throw new Error("请重新登录账号。");
        const source = await crypto.subtle.importKey("raw", secret, "PBKDF2", false, ["deriveKey"]);
        return crypto.subtle.deriveKey({name: "PBKDF2", salt, iterations: 600000, hash: "SHA-256"}, source,
            {name: "AES-GCM", length: 256}, false, ["encrypt", "decrypt"]);
    }

    function additionalData(revision) {
        return encoder.encode(`p2premote:saved-devices:v1\n${username}\n${revision}`);
    }

    async function readBook() {
        const book = await request("saved-devices");
        if (!Number.isSafeInteger(book.revision) || book.revision < 0) throw new Error("设备列表版本无效。");
        if (book.revision === 0) return {revision: 0, salt: crypto.getRandomValues(new Uint8Array(16)), devices: []};
        const salt = decode(book.salt);
        const key = await deriveKey(salt);
        let devices;
        try {
            const data = await crypto.subtle.decrypt({name: "AES-GCM", iv: decode(book.nonce), additionalData: additionalData(book.revision)}, key, decode(book.data));
            devices = JSON.parse(utf8.decode(data));
            new Uint8Array(data).fill(0);
        } catch {
            throw new Error("无法用当前账号密码解锁已保存的设备。");
        }
        if (!Array.isArray(devices) || devices.length > 100 || devices.some(device => !numberPattern.test(device.number) ||
            !codePattern.test(device.code) || typeof device.name !== "string" || device.name.length > 80)) {
            throw new Error("设备列表格式无效。");
        }
        return {revision: book.revision, salt, key, devices};
    }

    async function loadDevices() {
        running = true;
        setControls();
        try {
            showDevices((await readBook()).devices);
            retryDevices = false;
            scheduleCheck();
        } catch (error) {
            if (error.status === 401) showLogin();
            else if (secret) {
                if (devicesPanel.hidden) showDevices([]);
                retryDevices = temporaryFailure(error);
                scheduleCheck(retryDevices);
            }
            reportError(error);
        } finally {
            running = false;
            setControls();
        }
    }

    async function saveDevice({number, code, name, replaceOnly}) {
        for (let attempt = 0; attempt < 2; attempt++) {
            const book = await readBook();
            const previous = book.devices.find(entry => entry.number === number);
            if (replaceOnly && (!previous || previous.code === code)) return;
            if (!previous && book.devices.length >= 100) throw new Error("最多保存 100 台设备。");
            const devices = replaceOnly
                ? book.devices.map(entry => entry === previous ? {...entry, code} : entry)
                : [...book.devices.filter(entry => entry !== previous), {number, code, name: name || previous?.name || ""}];
            const revision = book.revision + 1;
            const nonce = crypto.getRandomValues(new Uint8Array(12));
            const key = book.key ?? await deriveKey(book.salt);
            const plain = encoder.encode(JSON.stringify(devices));
            try {
                const data = await crypto.subtle.encrypt({name: "AES-GCM", iv: nonce, additionalData: additionalData(revision)}, key, plain);
                await request("saved-devices", "POST", {revision, salt: base64(book.salt), nonce: base64(nonce), data: base64(new Uint8Array(data))});
                return;
            } catch (error) {
                if (error.status !== 409 || attempt) throw error;
            } finally {
                plain.fill(0);
            }
        }
    }

    login.addEventListener("submit", async event => {
        event.preventDefault();
        if (running) return;
        clearTimeout(sessionTimer);
        const user = byId("web-user").value.trim().toLowerCase();
        const value = password.value;
        password.value = "";
        reveal(password, false);
        status.textContent = "";
        running = true;
        setControls();
        try {
            const material = encoder.encode(`p2premote:account-book-key:v1\n${user}\n${value}`);
            try {
                await request("login", "POST", {username: user, password: value});
                secret?.fill(0);
                secret = new Uint8Array(await crypto.subtle.digest("SHA-256", material));
                username = user;
            } finally {
                material.fill(0);
            }
            try { sessionStorage.setItem(storageKey, JSON.stringify({username, secret: base64(secret)})); } catch {}
            await loadDevices();
        } catch (error) {
            reportError(error);
            password.focus();
        } finally {
            running = false;
            setControls();
        }
    });
    byId("web-connect-machine").addEventListener("submit", event => {
        event.preventDefault();
        if (running || connecting || !secret) return;
        const number = machine.value;
        const entry = {number, code: code.value, name: byId("web-machine-name").value.trim()};
        if (!numberPattern.test(number) || !codePattern.test(entry.code)) {
            reportError(new Error("请输入九位机器号和 8 至 64 位连接码。"));
            return;
        }
        code.value = "";
        reveal(code, false);
        connectTo(entry, {save: remember.checked ? {name: entry.name} : undefined});
    });
    refresh.addEventListener("click", () => { status.textContent = ""; loadDevices(); });
    signOut.addEventListener("click", async () => {
        running = true;
        setControls();
        try {
            await request("logout", "POST");
            showLogin();
            status.textContent = "";
        } catch (error) {
            reportError(error);
        } finally {
            running = false;
            setControls();
        }
    });
    window.addEventListener("web-device-saved", event => {
        saving = saveDevice(event.detail).catch(reportError);
    });
    window.addEventListener("web-device-ended", async () => {
        await saving;
        connecting = false;
        if (secret) await loadDevices();
        setControls();
    });
    function temporaryFailure(error) {
        return error instanceof TypeError || error.name === "TimeoutError" ||
            error.status === 408 || error.status === 429 || error.status >= 500;
    }

    function scheduleCheck(retry = false) {
        clearTimeout(sessionTimer);
        sessionTimer = setTimeout(checkSession, retry ? retryDelay : 5 * 60 * 1000);
        retryDelay = retry ? Math.min(60000, retryDelay * 2) : 3000;
    }

    // Only the HttpOnly cookie authenticates a request. The tab-local key
    // unlocks the device list after the server confirms the same account.
    async function checkSession() {
        if (checking) return;
        if (running) return scheduleCheck(true);
        const current = secret;
        let stored;
        if (!current) {
            try {
                stored = JSON.parse(sessionStorage.getItem(storageKey));
                if (!stored) return;
            } catch { return showLogin(); }
            running = true;
            setControls();
        }
        checking = true;
        try {
            const session = await request("session");
            if (current !== secret) return;
            if (session.username !== (current ? username : stored.username)) return showLogin();
            if (!current) {
                secret = decode(stored.secret);
                username = stored.username;
                if (secret.length !== 32) return showLogin();
            }
            if (!current || (retryDevices && !connecting && !running)) {
                status.textContent = "";
                await loadDevices();
            } else {
                scheduleCheck();
            }
        } catch (error) {
            if (current !== secret) return;
            if (!temporaryFailure(error)) return showLogin();
            if (!current) status.textContent = "账号服务暂不可用，正在自动重试…";
            scheduleCheck(true);
        } finally {
            checking = false;
            if (!current) {
                running = false;
                setControls();
            }
        }
    }
    window.addEventListener("online", checkSession);
    checkSession();
})();

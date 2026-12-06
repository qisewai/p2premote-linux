"use strict";

(() => {
    const byId = id => document.getElementById(id);
    const login = byId("web-login");
    const signIn = byId("web-sign-in");
    const signOut = byId("web-sign-out");
    const refresh = byId("web-refresh");
    const password = byId("web-password");
    const devicesPanel = byId("web-devices");
    const list = byId("web-device-list");
    const empty = byId("web-device-empty");
    const status = byId("status");
    const connect = byId("web-connect-button");
    const code = byId("web-machine-code");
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
    }

    function showLogin() {
        secret?.fill(0);
        secret = undefined;
        username = "";
        code.value = "";
        try { sessionStorage.removeItem(storageKey); } catch {}
        list.replaceChildren();
        devicesPanel.hidden = true;
        login.hidden = false;
    }

    function connectTo(device, save = false) {
        connecting = true;
        setControls();
        window.dispatchEvent(new CustomEvent("web-device-connect", {detail: {
            device: device.number, code: device.code, save: save ? {name: device.name} : undefined,
        }}));
    }

    function showDevices(devices) {
        const rows = devices.map(device => {
            const row = document.createElement("li");
            const details = document.createElement("div");
            const name = document.createElement("strong");
            name.textContent = device.name || device.number;
            details.append(name);
            if (device.name) {
                const number = document.createElement("small");
                number.textContent = device.number;
                details.append(number);
            }
            const button = document.createElement("button");
            button.type = "button";
            button.textContent = "连接";
            button.setAttribute("aria-label", `连接 ${device.name || device.number}`);
            button.addEventListener("click", () => connectTo(device));
            row.append(details, button);
            return row;
        });
        list.replaceChildren(...rows);
        empty.hidden = rows.length > 0;
        login.hidden = true;
        devicesPanel.hidden = false;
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
        } catch (error) {
            if (error.status === 401) showLogin();
            else if (secret) showDevices([]);
            status.textContent = error.message;
        } finally {
            running = false;
            setControls();
        }
    }

    async function saveDevice(device) {
        for (let attempt = 0; attempt < 2; attempt++) {
            const book = await readBook();
            const previous = book.devices.find(entry => entry.number === device.number);
            const other = book.devices.filter(entry => entry.number !== device.number);
            if (other.length >= 100) throw new Error("最多保存 100 台设备。");
            other.push({...device, name: device.name || previous?.name || ""});
            const revision = book.revision + 1;
            const nonce = crypto.getRandomValues(new Uint8Array(12));
            const key = book.key ?? await deriveKey(book.salt);
            const plain = encoder.encode(JSON.stringify(other));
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
        const user = byId("web-user").value.trim().toLowerCase();
        const value = password.value;
        password.value = "";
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
            status.textContent = error.message;
        } finally {
            running = false;
            setControls();
        }
    });
    byId("web-connect-machine").addEventListener("submit", event => {
        event.preventDefault();
        if (running || connecting || !secret) return;
        const number = byId("web-machine-number").value;
        const entry = {number, code: code.value, name: byId("web-machine-name").value.trim()};
        if (!numberPattern.test(number) || !codePattern.test(entry.code)) {
            status.textContent = "请输入九位机器号和 8 至 64 位连接码。";
            return;
        }
        code.value = "";
        connectTo(entry, byId("web-remember-device").checked);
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
            status.textContent = error.message;
        } finally {
            running = false;
            setControls();
        }
    });
    window.addEventListener("web-device-saved", event => {
        saving = saveDevice(event.detail).catch(error => { status.textContent = error.message; });
    });
    window.addEventListener("web-device-ended", async () => {
        await saving;
        connecting = false;
        if (secret) await loadDevices();
        setControls();
    });
    (async () => {
        running = true;
        setControls();
        try {
            const stored = JSON.parse(sessionStorage.getItem(storageKey));
            if (!stored) return;
            const session = await request("session");
            if (session.username !== stored.username) return showLogin();
            secret = decode(stored.secret);
            username = stored.username;
            if (secret.length !== 32) return showLogin();
            await loadDevices();
        } catch {
            showLogin();
        } finally {
            running = false;
            setControls();
        }
    })();
})();

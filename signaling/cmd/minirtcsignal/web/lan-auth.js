"use strict";

// The native LAN listener uses HMAC-SHA-256 challenge/response. Use the
// SHA-256 compression function here so the same proof works on LAN HTTP.
const lanAccessProof = (() => {
    const encoder = new TextEncoder();
    const constants = new Uint32Array([
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
        0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
        0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
        0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
        0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
        0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
    ]);
    const rotate = (x, n) => (x >>> n) | (x << (32 - n));
    const hex = bytes => Array.from(bytes, byte => byte.toString(16).padStart(2, "0")).join("");
    function sha256(input) {
        const padded = new Uint8Array(Math.ceil((input.length + 9) / 64) * 64);
        padded.set(input);
        padded[input.length] = 0x80;
        const view = new DataView(padded.buffer);
        view.setBigUint64(padded.length - 8, BigInt(input.length) * 8n);
        const hash = new Uint32Array([
            0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19,
        ]);
        const words = new Uint32Array(64);
        for (let offset = 0; offset < padded.length; offset += 64) {
            for (let i = 0; i < 16; ++i) words[i] = view.getUint32(offset + 4 * i);
            for (let i = 16; i < 64; ++i) {
                const a = words[i - 15];
                const b = words[i - 2];
                const s0 = rotate(a, 7) ^ rotate(a, 18) ^ (a >>> 3);
                const s1 = rotate(b, 17) ^ rotate(b, 19) ^ (b >>> 10);
                words[i] = words[i - 16] + s0 + words[i - 7] + s1;
            }
            let [a, b, c, d, e, f, g, h] = hash;
            for (let i = 0; i < 64; ++i) {
                const s1 = rotate(e, 6) ^ rotate(e, 11) ^ rotate(e, 25);
                const choose = (e & f) ^ (~e & g);
                const t1 = (h + s1 + choose + constants[i] + words[i]) >>> 0;
                const s0 = rotate(a, 2) ^ rotate(a, 13) ^ rotate(a, 22);
                const majority = (a & b) ^ (a & c) ^ (b & c);
                [a, b, c, d, e, f, g, h] = [(t1 + s0 + majority) >>> 0, a, b, c, (d + t1) >>> 0, e, f, g];
            }
            const state = [a, b, c, d, e, f, g, h];
            state.forEach((word, i) => { hash[i] += word; });
        }
        const digest = new DataView(new ArrayBuffer(32));
        hash.forEach((word, i) => digest.setUint32(i * 4, word));
        return new Uint8Array(digest.buffer);
    }
    function mac(key, text) {
        const bytes = encoder.encode(text);
        const inner = new Uint8Array(64 + bytes.length).fill(0x36, 0, 64);
        const outer = new Uint8Array(96).fill(0x5c, 0, 64);
        key.forEach((byte, i) => {
            inner[i] ^= byte;
            outer[i] ^= byte;
        });
        inner.set(bytes, 64);
        outer.set(sha256(inner), 64);
        return hex(sha256(outer));
    }
    return (code, hostNonce, takeover = false) => {
        if (!/^[0-9a-f]{64}$/.test(hostNonce)) throw new Error("无效的局域网认证挑战。");
        const key = sha256(encoder.encode("p2premote-lan-v1:" + code));
        const nonce = hex(crypto.getRandomValues(new Uint8Array(32)));
        const message = hostNonce + ":" + nonce;
        return { nonce, viewer: mac(key, message + (takeover ? ":viewer-takeover" : ":viewer")), host: mac(key, message + ":host") };
    };
})();

async function loadLanBrowserIdentity() {
    const db = await new Promise((resolve, reject) => {
        const open = indexedDB.open("p2premote-lan", 1);
        open.onupgradeneeded = () => open.result.createObjectStore("identity");
        open.onerror = () => reject(open.error);
        open.onblocked = () => reject(new Error("无法打开浏览器身份存储。"));
        open.onsuccess = () => resolve(open.result);
    });
    try {
        const seed = await new Promise((resolve, reject) => {
            const transaction = db.transaction("identity", "readwrite");
            const store = transaction.objectStore("identity");
            const read = store.get("browser-seed");
            let value;
            read.onsuccess = () => {
                value = read.result;
                if (!(value instanceof Uint8Array) || value.length !== 32) {
                    value = crypto.getRandomValues(new Uint8Array(32));
                    store.put(value, "browser-seed");
                }
            };
            transaction.oncomplete = () => resolve(value);
            transaction.onabort = () => reject(transaction.error);
        });
        const key = nacl.sign.keyPair.fromSeed(seed);
        const hex = bytes => Array.from(bytes, byte => byte.toString(16).padStart(2, "0")).join("");
        return {
            publicKey: hex(key.publicKey),
            sign(nonce) {
                if (typeof nonce !== "string" || !/^[0-9a-f]{64}$/.test(nonce)) {
                    throw new Error("无效的浏览器认证挑战。");
                }
                const message = new TextEncoder().encode("p2premote:lan-browser:v1\n" + nonce);
                return hex(nacl.sign.detached(message, key.secretKey));
            },
        };
    } finally {
        db.close();
    }
}

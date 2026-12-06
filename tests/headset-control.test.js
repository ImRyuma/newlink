"use strict";
const assert = require("assert");
const dgram = require("dgram");
const net = require("net");
const path = require("path");
const crypto = require("crypto");
const hc = require(path.join(__dirname, "..", "src", "service", "headset-control.js"));
const { MemoryPairing } = require(path.join(__dirname, "..", "src", "service", "headset-pairing.js"));

const HEADSET_ID = Buffer.alloc(16, 7);
const KEY = Buffer.alloc(32, 0x42);
/** A PC-side store where the fake headset is already paired. */
function paired(pcId) {
  const s = new MemoryPairing(pcId);
  s.add(HEADSET_ID.toString("hex"), "Test Headset", KEY);
  return s;
}

// A fake headset: listens for announcements, asks for the PC, accepts its control connection and answers the pairing
// messages like the headset app (stream/headset/src/control.cpp): with `key` it knows this PC, with `code` it pairs.
function fakeHeadset({ ask = true, key = KEY, code = "123456", version = hc.VERSION } = {}) {
  const udp = dgram.createSocket("udp4");
  const tcp = net.createServer();
  const got = { announces: [], messages: [], authed: false, key, tries: 3 };
  let conn = null, pcId = null, pcNonce = null, hsNonce = null;
  const ready = Promise.all([new Promise((r) => udp.bind(0, "127.0.0.1", r)), new Promise((r) => tcp.listen(0, "127.0.0.1", r))]);
  udp.on("message", (m, rinfo) => {
    if (m.length < hc.ANNOUNCE_SIZE || m.readUInt32LE(0) !== hc.PC_MAGIC) return;
    const a = { pcId: m.subarray(8, 24), flags: m.readUInt32LE(24), name: m.subarray(28, 76).toString("utf8").replace(/\0.*$/s, "") };
    got.announces.push(a);
    if (!ask) return;
    const req = Buffer.alloc(hc.REQUEST_SIZE);
    req.writeUInt32LE(hc.HEADSET_MAGIC, 0); req.writeUInt16LE(version, 4); req.writeUInt16LE(tcp.address().port, 6);
    a.pcId.copy(req, 8); HEADSET_ID.copy(req, 24); req.write("Test Headset", 40);
    udp.send(req, rinfo.port, rinfo.address);
  });
  tcp.on("connection", (c) => {
    conn = c;
    let buf = Buffer.alloc(0);
    c.on("data", (d) => {
      buf = Buffer.concat([buf, d]);
      while (buf.length >= 5 && buf.length >= 5 + buf.readUInt32LE(1)) {
        const n = buf.readUInt32LE(1);
        const m = { type: buf[0], payload: Buffer.from(buf.subarray(5, 5 + n)) };
        got.messages.push(m);
        buf = buf.subarray(5 + n);
        onMessage(m);
      }
    });
  });
  const send = (type, payload) => { const h = Buffer.alloc(5); h[0] = type; h.writeUInt32LE(payload.length, 1); conn.write(Buffer.concat([h, payload])); };
  const u32 = (...v) => { const b = Buffer.alloc(4 * v.length); v.forEach((x, i) => b.writeUInt32LE(x, 4 * i)); return b; };
  function onMessage(m) {
    const proof = (k, label) => hc.proof(k, label, pcId, HEADSET_ID, pcNonce, hsNonce);
    if (m.type === hc.T.hello) pcId = m.payload.subarray(0, 16);
    if (m.type === hc.T.auth) {
      pcNonce = m.payload.subarray(0, 16); hsNonce = crypto.randomBytes(16);
      send(hc.T.authReply, got.key ? Buffer.concat([u32(hc.AUTH.ok), hsNonce, proof(got.key, "nlc-hs")])
        : Buffer.concat([u32(hc.AUTH.unknownPc), hsNonce, Buffer.alloc(32)]));
    }
    if (m.type === hc.T.authConfirm) {
      if (proof(got.key, "nlc-pc").equals(m.payload)) got.authed = true; else conn.destroy();
    }
    if (m.type === hc.T.pairStart) {
      pcNonce = m.payload.subarray(0, 16); hsNonce = crypto.randomBytes(16);
      send(hc.T.pairChallenge, Buffer.concat([hsNonce, u32(got.tries)]));
    }
    if (m.type === hc.T.pairConfirm) {
      if (proof(code, "pair-pc").equals(m.payload.subarray(0, 32))) {
        const mask = proof(code, "pair-mask");
        got.key = Buffer.from(m.payload.subarray(32, 64).map((x, i) => x ^ mask[i]));
        got.authed = true;
        send(hc.T.pairResult, Buffer.concat([u32(hc.PAIR.paired, 0), proof(got.key, "pair-hs")]));
      } else {
        got.tries--;
        send(hc.T.pairResult, Buffer.concat([u32(hc.PAIR.wrongCode, got.tries), Buffer.alloc(32)]));
      }
    }
  }
  const close = () => { udp.close(); if (conn) conn.destroy(); tcp.close(); };
  return { ready, got, send, close, port: () => udp.address().port, connected: () => !!conn };
}

const until = async (f, ms = 3000) => { const t = Date.now(); while (!f()) { if (Date.now() - t > ms) throw new Error("timeout"); await new Promise((r) => setTimeout(r, 20)); } };

/** An nlc::Capabilities as the headset app sends it. */
function capabilities() {
  const b = Buffer.alloc(hc.CAPABILITIES_SIZE);
  const str = (o, n, v) => Buffer.from(v).copy(b, o, 0, n - 1);
  b.writeUInt16LE(1, 0); b.writeUInt16LE(1, 2); str(4, 16, "0.1.0"); str(20, 24, "Pico"); str(44, 32, "A8110");
  str(76, 32, "Pico OpenXR"); b.writeUInt16LE(1, 108); b.writeUInt16LE(1, 110); b.writeUInt32LE(42, 112);
  str(116, 32, "PICO 4 Pro"); b.writeUInt32LE(0x2833, 148); b.writeUInt32LE(2160, 152); b.writeUInt32LE(2160, 156);
  b.writeUInt32LE((1 << 1) | (1 << 2), 160);
  b.writeBigUInt64LE((1n << 0n) | (1n << 1n) | (1n << 8n) | (1n << 32n) | (1n << 33n), 164);
  b.writeUInt32LE(2, 172); b.writeFloatLE(72, 176); b.writeFloatLE(90, 180);
  return b;
}

module.exports = [
  ["broadcast addresses come from the IPv4 networks", () => {
    const a = hc.broadcastAddresses({ eth: [{ family: "IPv4", address: "10.0.0.20", netmask: "255.255.255.0", internal: false },
      { family: "IPv6", address: "fe80::1", netmask: "ffff::", internal: false }], lo: [{ family: "IPv4", address: "127.0.0.1", netmask: "255.0.0.0", internal: true }] });
    assert.deepStrictEqual(a.sort(), ["10.0.0.255", "255.255.255.255"]);
  }],
  ["announce carries the id, flags and a name cut on a character boundary", () => {
    const b = hc.encodeAnnounce(Buffer.alloc(16, 1), 3, "é".repeat(40));
    assert.strictEqual(b.length, hc.ANNOUNCE_SIZE);
    assert.strictEqual(b.readUInt32LE(24), 3);
    const name = b.subarray(28, 76).toString("utf8").replace(/\0.*$/s, "");
    assert.strictEqual(name, "é".repeat(23));   // 46 bytes + terminator fits in 48
  }],
  ["a headset that asks gets Hello, Status and an answer to Launch", async () => {
    const h = fakeHeadset();
    await h.ready;
    let flags = 0;
    const launched = [];
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", flags: () => flags, port: h.port(),
      addresses: () => ["127.0.0.1"], intervalMs: 50, launch: async (t) => { launched.push(t); flags = hc.FLAGS.steamvrRunning; return "started"; } });
    try {
      c.start();
      await until(() => h.got.authed && h.got.messages.some((m) => m.type === hc.T.status));
      const hello = h.got.messages.find((m) => m.type === hc.T.hello);
      assert.ok(hello.payload.subarray(0, 16).equals(Buffer.alloc(16, 9)));
      assert.strictEqual(hello.payload.subarray(20).toString("utf8").replace(/\0.*$/s, ""), "TEST-PC");
      h.send(hc.T.launch, Buffer.from([1, 0, 0, 0]));
      await until(() => h.got.messages.some((m) => m.type === hc.T.launchResult));
      const r = h.got.messages.find((m) => m.type === hc.T.launchResult).payload;
      assert.deepStrictEqual([r.readUInt32LE(0), r.readUInt32LE(4)], [hc.TARGET.steamvr, hc.RESULT.started]);
      assert.deepStrictEqual(launched, ["steamvr"]);
      await until(() => h.got.messages.filter((m) => m.type === hc.T.status).some((m) => m.payload.readUInt32LE(0) === 1));
      h.send(hc.T.launch, Buffer.from([9, 0, 0, 0]));   // unknown target
      await until(() => h.got.messages.filter((m) => m.type === hc.T.launchResult).length === 2);
      assert.strictEqual(h.got.messages.filter((m) => m.type === hc.T.launchResult)[1].payload.readUInt32LE(4), hc.RESULT.unsupported);
    } finally { c.stop(); h.close(); }
  }],
  ["a request for another PC is ignored", async () => {
    const h = fakeHeadset();
    await h.ready;
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    const orig = c.onRequest.bind(c);
    c.onRequest = (m, rinfo) => { Buffer.alloc(16, 5).copy(m, 8); orig(m, rinfo); };   // the headset names another PC
    try {
      c.start();
      await until(() => h.got.announces.length >= 3);
      assert.strictEqual(h.connected(), false);
    } finally { c.stop(); h.close(); }
  }],
  ["Node computes the pairing proofs like nl_auth.h (values printed by stream/tools/auth_test.cpp)", () => {
    const ids = [1, 2, 3, 4].map((v) => Buffer.alloc(16, v));
    assert.strictEqual(hc.proof(Buffer.alloc(32, 0x11), "nlp-hs", ...ids).toString("hex"),
      "bfde3ee699a7997797e647e73794f7e4ac52834523f3aa3f7599d9c00ef59e68");
    assert.strictEqual(hc.proof("123456", "pair-mask", ...ids).toString("hex"),
      "3a26c68b2cd7d0d0adf0a4fe1c40661d8257cbc924ac6643fb434db7b0217e1e");
  }],
  ["a headset that is not paired gets nothing started until the right code is typed", async () => {
    const h = fakeHeadset({ key: null });
    await h.ready;
    const store = new MemoryPairing(Buffer.alloc(16, 9));
    const launched = [], events = [], headsets = [];
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: store, name: "TEST-PC", port: h.port(),
      addresses: () => ["127.0.0.1"], intervalMs: 50, launch: async (t) => { launched.push(t); return "started"; } });
    c.on("pairing", (e) => events.push(e.state));
    c.on("headset", (e) => headsets.push(e.connected));
    try {
      c.start();
      await until(() => events.includes("code"));
      assert.strictEqual(c.pairingRequest().name, "Test Headset");
      h.send(hc.T.launch, Buffer.from([1, 0, 0, 0]));   // refused before pairing
      assert.strictEqual(c.enterCode("12345"), false);   // malformed
      assert.ok(c.enterCode("654 321"));
      await until(() => events.includes("wrong"));
      assert.strictEqual(h.got.tries, 2);
      assert.strictEqual(store.get(HEADSET_ID.toString("hex")), null);
      assert.ok(c.enterCode("123456"));
      await until(() => events.includes("paired") && headsets.includes(true));
      assert.ok(store.get(HEADSET_ID.toString("hex")).equals(h.got.key));
      assert.strictEqual(c.pairingRequest(), null);
      assert.deepStrictEqual(launched, []);
      assert.ok(!h.got.messages.some((m) => m.type === hc.T.launchResult));
      h.send(hc.T.launch, Buffer.from([1, 0, 0, 0]));
      await until(() => launched.length === 1);
    } finally { c.stop(); h.close(); }
  }],
  ["a headset that forgot this PC is asked to pair again", async () => {
    const h = fakeHeadset({ key: null });
    await h.ready;
    const store = paired(Buffer.alloc(16, 9));
    const events = [];
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: store, name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    c.on("pairing", (e) => events.push(e.state));
    try {
      c.start();
      await until(() => events.includes("code"));
      assert.strictEqual(store.get(HEADSET_ID.toString("hex")), null);
    } finally { c.stop(); h.close(); }
  }],
  ["a headset with another key is refused", async () => {
    const h = fakeHeadset({ key: Buffer.alloc(32, 1) });
    await h.ready;
    const headsets = [];
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    c.on("headset", (e) => headsets.push(e.connected));
    try {
      c.start();
      await until(() => h.got.messages.some((m) => m.type === hc.T.auth));
      await new Promise((r) => setTimeout(r, 200));
      assert.deepStrictEqual(headsets, []);
      assert.ok(!h.got.messages.some((m) => m.type === hc.T.authConfirm));
    } finally { c.stop(); h.close(); }
  }],
  ["an older headset app is not connected", async () => {
    const h = fakeHeadset({ version: 1 });
    await h.ready;
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    try {
      c.start();
      await until(() => h.got.announces.length >= 3);
      assert.strictEqual(h.connected(), false);
    } finally { c.stop(); h.close(); }
  }],
  ["the pairing file keeps the headsets in the format the driver reads", () => {
    const fs = require("fs"), os = require("os");
    const { PairingStore } = require(path.join(__dirname, "..", "src", "service", "headset-pairing.js"));
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "nl-pairing-"));
    try {
      const file = path.join(dir, "pairing.txt");
      const s = new PairingStore({ file, pcId: Buffer.alloc(16, 0xab) });
      s.add("07".repeat(16), "PICO 4\nPro", KEY, new Date("2026-11-29T10:00:00Z"));
      const lines = fs.readFileSync(file, "utf8").split("\r\n");
      assert.strictEqual(lines[1], "pc " + "ab".repeat(16));
      assert.strictEqual(lines[2], "headset " + "07".repeat(16) + " " + "42".repeat(32) + " 2026-11-29T10:00:00.000Z PICO 4 Pro");
      const again = new PairingStore({ file, pcId: Buffer.alloc(16, 0xab) });
      assert.deepStrictEqual(again.list(), [{ id: "07".repeat(16), since: "2026-11-29T10:00:00.000Z", name: "PICO 4 Pro" }]);
      assert.ok(again.get("07".repeat(16)).equals(KEY));
      assert.strictEqual(again.remove("07".repeat(16)), true);
      assert.strictEqual(new PairingStore({ file, pcId: Buffer.alloc(16, 0xab) }).list().length, 0);
    } finally { fs.rmSync(dir, { recursive: true, force: true }); }
  }],
  ["decodes the headset app's capabilities (nlc::Capabilities layout)", () => {
    const b = capabilities();
    const c = hc.decodeCapabilities(b);
    assert.strictEqual(c.appVersion, "0.1.0");
    assert.strictEqual(c.manufacturer, "Pico");
    assert.strictEqual(c.model, "A8110");
    assert.deepStrictEqual(c.runtime, { name: "Pico OpenXR", version: "1.1.42" });
    assert.strictEqual(c.system, "PICO 4 Pro");
    assert.deepStrictEqual(c.recommended, { width: 2160, height: 2160 });
    assert.deepStrictEqual(c.codecs, ["h264", "hevc"]);
    assert.deepStrictEqual(c.features, ["handTracking", "eyeGaze", "picoLayerSettings", "edgeWarp", "colorModes"]);
    assert.deepStrictEqual(c.refreshRates, [72, 90]);
    assert.strictEqual(c.wifi, null);
    b.writeUInt32LE(5745, 208); b.writeInt32LE(-48, 212); b.writeUInt32LE(1201, 216);
    assert.deepStrictEqual(hc.decodeCapabilities(b).wifi, { mhz: 5745, rssiDbm: -48, linkMbps: 1201 });
    assert.strictEqual(hc.decodeCapabilities(b.subarray(0, 100)), null);
    assert.ok(hc.decodeCapabilities(Buffer.concat([b, Buffer.alloc(40)])));   // a later version appends fields
  }],
  ["capabilities sent by the headset reach the app", async () => {
    const h = fakeHeadset();
    await h.ready;
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    const got = [];
    c.on("capabilities", (e) => got.push(e));
    try {
      c.start();
      await until(() => h.got.authed);
      h.send(hc.T.capabilities, capabilities());
      await until(() => got.length === 1);
      assert.strictEqual(got[0].capabilities.system, "PICO 4 Pro");
      assert.match(got[0].headsetId, /^[0-9a-f]{32}$/);
    } finally { c.stop(); h.close(); }
  }],
  ["decodes and delivers the headset's telemetry (nlc::Telemetry layout)", async () => {
    const b = Buffer.alloc(hc.TELEMETRY_SIZE);
    b.writeUInt16LE(1, 0); b.writeInt8(76, 2); b.writeInt8(1, 3); b.writeInt16LE(312, 4); b.writeInt8(2, 6); b[7] = 1;
    b.writeUInt32LE(5180, 8); b.writeInt32LE(-52, 12); b.writeUInt32LE(1201, 16); b.writeUInt32LE(864, 20);
    b.writeFloatLE(90, 24); b.writeFloatLE(88.6, 28); b.writeFloatLE(3.214, 32); b.writeFloatLE(81.25, 36); b.writeFloatLE(4.5, 40);
    b.writeUInt32LE(90, 44); b.writeUInt32LE(2, 48);
    const t = hc.decodeTelemetry(b);
    assert.deepStrictEqual(t.battery, { percent: 76, charging: true, tempC: 31.2 });
    assert.strictEqual(t.thermalStatus, 2);
    assert.deepStrictEqual(t.wifi, { mhz: 5180, band: "5 GHz", rssiDbm: -52, txMbps: 1201, rxMbps: 864 });
    assert.strictEqual(t.fpsShown, 88.6);
    assert.strictEqual(t.framesReplaced, 2);
    const unknown = Buffer.alloc(hc.TELEMETRY_SIZE);
    unknown.writeUInt16LE(1, 0); unknown.writeInt8(-1, 2); unknown.writeInt8(-1, 3); unknown.writeInt16LE(-1, 4); unknown.writeInt8(-1, 6);
    const u = hc.decodeTelemetry(unknown);
    assert.deepStrictEqual(u.battery, { percent: null, charging: null, tempC: null });
    assert.strictEqual(u.thermalStatus, null);
    assert.strictEqual(u.wifi, null);
    assert.strictEqual(hc.decodeTelemetry(Buffer.alloc(10)), null);

    const h = fakeHeadset();
    await h.ready;
    const c = new hc.HeadsetControl({ pcId: Buffer.alloc(16, 9), pairing: paired(Buffer.alloc(16, 9)), name: "TEST-PC", port: h.port(), addresses: () => ["127.0.0.1"], intervalMs: 50 });
    const got = [];
    c.on("telemetry", (e) => got.push(e));
    try {
      c.start();
      await until(() => h.got.authed);
      h.send(hc.T.telemetry, b);
      await until(() => got.length === 1);
      assert.strictEqual(got[0].telemetry.battery.percent, 76);
    } finally { c.stop(); h.close(); }
  }],
];

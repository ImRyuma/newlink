"use strict";
// PC side of the NewLink control channel (layouts in stream/src/nl_control.h, which this file must match): lets the
// NewLink headset app's panel find this PC, reconnect to it and ask it to start SteamVR.
//   - Broadcasts a PcAnnounce on UDP 9946 once per second.
//   - A headset that wants this PC answers on the same socket with a ConnectRequest; the PC then connects to it over
//     TCP, sends Hello and Status, and answers Launch requests. Every connection starts from the PC, so Windows
//     Firewall needs no inbound rule.
//   - Right after Hello, the PC proves it is paired with the headset (stream/src/nl_auth.h) or asks to pair: the
//     headset shows a 6-digit code, which the user types in this app (enterCode). Nothing is started for a headset
//     before that. The keys are kept by src/service/headset-pairing.js, where the SteamVR driver reads them too.
// Not encrypted: the channel stays on the local network.
const dgram = require("dgram");
const net = require("net");
const os = require("os");
const fs = require("fs");
const path = require("path");
const crypto = require("crypto");
const { EventEmitter } = require("events");

const PC_MAGIC = 0x43504c4e;       // "NLPC"
const HEADSET_MAGIC = 0x53484c4e;  // "NLHS"
const VERSION = 2;
const ANNOUNCE_PORT = 9946;
const MAX_PAYLOAD = 4096;
const T = { keepAlive: 0, hello: 1, status: 2, launch: 3, launchResult: 4, capabilities: 5, telemetry: 6,
  auth: 7, authReply: 8, authConfirm: 9, pairStart: 10, pairChallenge: 11, pairConfirm: 12, pairResult: 13 };
const AUTH = { ok: 0, unknownPc: 1 };
const PAIR = { paired: 0, wrongCode: 1, newCode: 2 };
const FLAGS = { steamvrRunning: 1, streaming: 2 };
const TARGET = { steamvr: 1, desktop: 2 };
const RESULT = { started: 0, alreadyRunning: 1, failed: 2, unsupported: 3 };
const ANNOUNCE_SIZE = 76, REQUEST_SIZE = 72, CAPABILITIES_SIZE = 220, TELEMETRY_SIZE = 52;
// nl_control.h, Feature: OpenXR extensions (low 32 bits) and what the headset app does with the stream (high 32 bits).
const FEATURES = {
  handTracking: 0, eyeGaze: 1, faceTrackingFb: 2, faceTrackingHtc: 3, bodyTrackingFb: 4, refreshRate: 5, passthroughFb: 6,
  foveationFb: 7, picoLayerSettings: 8, fbLayerSettings: 9, performanceSettings: 10, bdController: 11, touchPlus: 12,
  bodyTrackingBd: 13, faceTrackingPico: 14, localDimming: 15, colorSpaceFb: 16,
  edgeWarp: 32, colorModes: 33, audioOut: 34, microphone: 35, sharpen: 36, saturation: 37, superResolution: 38, audioSettings: 39,
};
const CODECS = { h264: 1, hevc: 2, av1: 3 };   // nl_protocol.h, Codec

function cString(buf, start, len) {
  const b = buf.subarray(start, start + len);
  const z = b.indexOf(0);
  return b.subarray(0, z < 0 ? b.length : z).toString("utf8");
}
/** UTF-8 into a fixed field, cut on a character boundary, always zero-terminated. */
function putString(buf, start, len, s) {
  let b = Buffer.from(String(s || ""), "utf8");
  if (b.length > len - 1) {
    let n = len - 1;
    while (n > 0 && (b[n] & 0xc0) === 0x80) n--;
    b = b.subarray(0, n);
  }
  b.copy(buf, start);
}

function encodeAnnounce(pcId, flags, name) {
  const b = Buffer.alloc(ANNOUNCE_SIZE);
  b.writeUInt32LE(PC_MAGIC, 0); b.writeUInt16LE(VERSION, 4);
  pcId.copy(b, 8); b.writeUInt32LE(flags >>> 0, 24); putString(b, 28, 48, name);
  return b;
}
function decodeRequest(b) {
  if (b.length < REQUEST_SIZE || b.readUInt32LE(0) !== HEADSET_MAGIC) return null;
  return { version: b.readUInt16LE(4), controlPort: b.readUInt16LE(6), pcId: Buffer.from(b.subarray(8, 24)),
    headsetId: b.subarray(24, 40).toString("hex"), name: cString(b, 40, 32) };
}
/** nlc::Capabilities, or null when too short or of an unknown version. Fields a later version appends are ignored. */
function decodeCapabilities(b) {
  if (b.length < CAPABILITIES_SIZE || b.readUInt16LE(0) < 1) return null;
  const features = b.readBigUInt64LE(164);
  const has = (bit) => (features >> BigInt(bit)) & 1n ? true : false;
  const codecs = b.readUInt32LE(160);
  const n = Math.min(b.readUInt32LE(172), 8);
  const refreshRates = [];
  for (let i = 0; i < n; i++) refreshRates.push(Math.round(b.readFloatLE(176 + 4 * i) * 100) / 100);
  return {
    version: b.readUInt16LE(0), appVersionCode: b.readUInt16LE(2), appVersion: cString(b, 4, 16),
    manufacturer: cString(b, 20, 24), model: cString(b, 44, 32),
    runtime: { name: cString(b, 76, 32), version: [b.readUInt16LE(108), b.readUInt16LE(110), b.readUInt32LE(112)].join(".") },
    system: cString(b, 116, 32), vendorId: b.readUInt32LE(148),
    recommended: { width: b.readUInt32LE(152), height: b.readUInt32LE(156) },
    codecs: Object.keys(CODECS).filter((c) => codecs & (1 << CODECS[c])),
    features: Object.keys(FEATURES).filter((f) => has(FEATURES[f])),
    refreshRates,
    wifi: b.readUInt32LE(208) ? { mhz: b.readUInt32LE(208), rssiDbm: b.readInt32LE(212), linkMbps: b.readUInt32LE(216) } : null,
  };
}
/**
 * nlc::Telemetry: the headset's battery, thermal state and Wi-Fi link (standard Android APIs, no adb) and the stream
 * as it sees it. Unknown values are null. Null when too short or of an unknown version.
 */
function decodeTelemetry(b) {
  if (b.length < TELEMETRY_SIZE || b.readUInt16LE(0) < 1) return null;
  const known = (v) => (v < 0 ? null : v);
  const round = (v, d = 2) => (Number.isFinite(v) ? Math.round(v * 10 ** d) / 10 ** d : null);
  const mhz = b.readUInt32LE(8);
  return {
    version: b.readUInt16LE(0),
    battery: { percent: known(b.readInt8(2)), charging: b.readInt8(3) < 0 ? null : b.readInt8(3) === 1,
      tempC: b.readInt16LE(4) < 0 ? null : b.readInt16LE(4) / 10 },
    thermalStatus: known(b.readInt8(6)),
    streaming: b[7] === 1,
    wifi: mhz ? { mhz, band: mhz >= 5925 ? "6 GHz" : mhz >= 4900 ? "5 GHz" : "2.4 GHz", rssiDbm: b.readInt32LE(12) || null,
      txMbps: b.readUInt32LE(16) || null, rxMbps: b.readUInt32LE(20) || null } : null,
    displayHz: round(b.readFloatLE(24), 1) || null,
    fpsShown: round(b.readFloatLE(28), 1), decodeMs: round(b.readFloatLE(32)), networkMbps: round(b.readFloatLE(36), 1),
    slackP05Ms: round(b.readFloatLE(40)), framesReceived: b.readUInt32LE(44), framesReplaced: b.readUInt32LE(48),
  };
}
/**
 * nla::Proof (stream/src/nl_auth.h): HMAC-SHA256(key, label | pc id | headset id | PC nonce | headset nonce).
 * key: a Buffer, or the pairing code as a string.
 */
function proof(key, label, pcId, headsetId, pcNonce, headsetNonce) {
  return crypto.createHmac("sha256", typeof key === "string" ? Buffer.from(key, "ascii") : key)
    .update(label, "ascii").update(pcId).update(headsetId).update(pcNonce).update(headsetNonce).digest();
}
const sameMac = (a, b) => a.length === b.length && crypto.timingSafeEqual(a, b);

function frame(type, payload) {
  const h = Buffer.alloc(5);
  h[0] = type; h.writeUInt32LE(payload.length, 1);
  return Buffer.concat([h, payload]);
}
function u32s(...v) { const b = Buffer.alloc(4 * v.length); v.forEach((x, i) => b.writeUInt32LE(x >>> 0, 4 * i)); return b; }

/** Broadcast addresses of the PC's IPv4 networks (plus the limited broadcast address). */
function broadcastAddresses(ifaces = os.networkInterfaces()) {
  const out = new Set(["255.255.255.255"]);
  for (const list of Object.values(ifaces)) {
    for (const a of list || []) {
      if (a.family !== "IPv4" && a.family !== 4) continue;
      if (a.internal || !a.netmask) continue;
      const ip = a.address.split(".").map(Number), mask = a.netmask.split(".").map(Number);
      out.add(ip.map((x, i) => (x | (~mask[i] & 255)) & 255).join("."));
    }
  }
  return [...out];
}

/** This PC's identifier, created once (%APPDATA%\NewLink\pc-id.json). */
function loadPcId(file = path.join(process.env.APPDATA || ".", "NewLink", "pc-id.json")) {
  try {
    const id = JSON.parse(fs.readFileSync(file, "utf8")).id;
    if (/^[0-9a-f]{32}$/.test(id)) return Buffer.from(id, "hex");
  } catch (_) { /* first start */ }
  const id = crypto.randomBytes(16);
  try { fs.mkdirSync(path.dirname(file), { recursive: true }); fs.writeFileSync(file, JSON.stringify({ id: id.toString("hex") })); }
  catch (_) { /* keep it for this run */ }
  return id;
}

/**
 * o.pcId (16-byte Buffer), o.name, o.flags(): PcFlags now, o.launch(target name): Promise of a RESULT key,
 * o.pairing: the paired headsets (headset-pairing.js; kept in memory without it), o.log(entry), o.port (announce port,
 * tests), o.addresses() (broadcast targets, tests), o.intervalMs.
 * Events: "headset" ({name, headsetId, connected, address}): a paired headset connected or left; "pairing"
 * ({name, headsetId, state, tries}): a headset that is not paired asks to pair, state "code" (its code is shown, ask
 * the user for it), "wrong" (the code typed was wrong, tries left), "new-code" (too many wrong codes: the headset shows
 * another), "paired" or "ended" (it left before); "capabilities" ({name, headsetId, capabilities}) and "telemetry"
 * ({name, headsetId, telemetry}), from paired headsets only.
 */
class HeadsetControl extends EventEmitter {
  constructor(o) {
    super();
    this.o = Object.assign({ port: ANNOUNCE_PORT, intervalMs: 1000, addresses: broadcastAddresses, log: () => {}, flags: () => 0 }, o);
    if (!this.o.pairing) this.o.pairing = new (require("./headset-pairing.js").MemoryPairing)(this.o.pcId);
    this.sock = null;
    this.timer = null;
    this.peer = null;   // { socket, key, name, flags }
  }

  start() {
    if (this.sock) return;
    const s = dgram.createSocket({ type: "udp4", reuseAddr: false });
    this.sock = s;
    s.on("error", (e) => this.o.log({ kind: "control-error", where: "udp", message: e.message }));
    s.on("message", (m, rinfo) => this.onRequest(m, rinfo));
    s.bind(0, () => {
      try { s.setBroadcast(true); } catch (_) { /* closed */ }
      this.announce();
      this.timer = setInterval(() => { this.announce(); this.pushStatus(); this.keepAlive(); }, this.o.intervalMs);
    });
  }

  stop() {
    clearInterval(this.timer);
    this.timer = null;
    if (this.sock) { try { this.sock.close(); } catch (_) { /* closed */ } this.sock = null; }
    if (this.peer) this.peer.socket.destroy();
  }

  announce() {
    if (!this.sock) return;
    const b = encodeAnnounce(this.o.pcId, this.o.flags(), this.o.name);
    for (const a of this.o.addresses()) this.sock.send(b, this.o.port, a, () => {});
  }

  onRequest(m, rinfo) {
    const r = decodeRequest(m);
    if (!r || !r.pcId.equals(this.o.pcId) || !r.controlPort) return;
    if (r.version !== VERSION) {   // an older headset app cannot pair: it must be updated
      if (!this.toldVersion) this.o.log({ kind: "control-error", where: "version", message: "headset app speaks control version " + r.version + ", this PC " + VERSION });
      this.toldVersion = true;
      return;
    }
    const key = rinfo.address + ":" + r.controlPort;
    if (this.peer) return;   // one headset at a time: the stream also serves one
    const socket = net.connect({ host: rinfo.address, port: r.controlPort });
    const peer = { socket, key, name: r.name, headsetId: r.headsetId, flags: -1, buf: Buffer.alloc(0), ready: false,
      address: String(rinfo.address).replace(/^::ffff:/, ""), pcNonce: null, hsNonce: null, pairing: null };
    this.peer = peer;
    socket.setNoDelay(true);
    socket.setTimeout(10000, () => socket.destroy());   // the headset sends nothing for long only if it is gone
    socket.on("connect", () => {
      this.o.log({ kind: "control-connected", headset: r.name });
      const hello = Buffer.alloc(68);
      this.o.pcId.copy(hello, 0);
      hello.writeUInt32LE(this.o.flags() >>> 0, 16);
      putString(hello, 20, 48, this.o.name);
      socket.write(frame(T.hello, hello));
      this.pushStatus();
      // Paired: prove it. Otherwise ask to pair (the headset shows a code).
      peer.pcNonce = crypto.randomBytes(16);
      socket.write(frame(this.o.pairing.get(r.headsetId) ? T.auth : T.pairStart, peer.pcNonce));
    });
    socket.on("data", (d) => this.onData(peer, d));
    socket.on("error", () => {});
    socket.on("close", () => {
      if (this.peer === peer) this.peer = null;
      this.o.log({ kind: "control-disconnected", headset: r.name });
      if (peer.ready) this.emit("headset", { name: r.name, headsetId: r.headsetId, connected: false });
      else if (peer.pairing) this.emit("pairing", { name: r.name, headsetId: r.headsetId, state: "ended" });
    });
  }

  /** The headset waiting to be paired: {name, headsetId, state, tries}, or null. */
  pairingRequest() {
    const p = this.peer;
    return p && !p.ready && p.pairing ? Object.assign({ name: p.name, headsetId: p.headsetId }, p.pairing) : null;
  }

  /** The code the user typed for the headset waiting to be paired. False when none waits or the code is malformed. */
  enterCode(code) {
    const p = this.peer;
    code = String(code || "").replace(/\s+/g, "");
    if (!p || p.ready || !p.hsNonce || !/^\d{6}$/.test(code) || p.socket.destroyed) return false;
    const hs = Buffer.from(p.headsetId, "hex");
    p.newKey = crypto.randomBytes(32);
    const mac = proof(code, "pair-pc", this.o.pcId, hs, p.pcNonce, p.hsNonce);
    const mask = proof(code, "pair-mask", this.o.pcId, hs, p.pcNonce, p.hsNonce);
    const masked = Buffer.alloc(32);
    for (let i = 0; i < 32; i++) masked[i] = p.newKey[i] ^ mask[i];
    p.socket.write(frame(T.pairConfirm, Buffer.concat([mac, masked])));
    return true;
  }

  /** Closes the connection of this headset (hex id), if it is the one connected (after it was forgotten). */
  disconnect(headsetId) {
    if (this.peer && this.peer.headsetId === headsetId) this.peer.socket.destroy();
  }

  ready(peer) {
    peer.ready = true;
    peer.pairing = null;
    this.o.log({ kind: "control-paired-headset", headset: peer.name });
    this.emit("headset", { name: peer.name, headsetId: peer.headsetId, connected: true, address: peer.address });
  }

  setPairing(peer, state, tries) {
    peer.pairing = { state, tries };
    this.o.log({ kind: "control-pairing", headset: peer.name, state });
    this.emit("pairing", { name: peer.name, headsetId: peer.headsetId, state, tries });
  }

  onSecurity(peer, type, payload) {
    const hs = Buffer.from(peer.headsetId, "hex");
    if (type === T.authReply && payload.length >= 52 && !peer.ready) {
      const result = payload.readUInt32LE(0);
      peer.hsNonce = Buffer.from(payload.subarray(4, 20));
      const key = this.o.pairing.get(peer.headsetId);
      if (result === AUTH.unknownPc || !key) {
        // The headset forgot this PC (reinstalled app...): pair again.
        if (key) this.o.pairing.remove(peer.headsetId);
        this.o.log({ kind: "control-pairing", headset: peer.name, state: "forgotten-by-headset" });
        peer.pcNonce = crypto.randomBytes(16);
        peer.socket.write(frame(T.pairStart, peer.pcNonce));
        return;
      }
      if (!sameMac(proof(key, "nlc-hs", this.o.pcId, hs, peer.pcNonce, peer.hsNonce), payload.subarray(20, 52))) {
        this.o.log({ kind: "control-error", where: "auth", message: "the headset failed the pairing check" });
        peer.socket.destroy();
        return;
      }
      peer.socket.write(frame(T.authConfirm, proof(key, "nlc-pc", this.o.pcId, hs, peer.pcNonce, peer.hsNonce)));
      this.ready(peer);
    } else if (type === T.pairChallenge && payload.length >= 20 && !peer.ready) {
      const renewed = !!peer.hsNonce && !!peer.pairing;
      peer.hsNonce = Buffer.from(payload.subarray(0, 16));
      this.setPairing(peer, renewed ? "new-code" : "code", payload.readUInt32LE(16));
    } else if (type === T.pairResult && payload.length >= 40 && !peer.ready) {
      const result = payload.readUInt32LE(0), tries = payload.readUInt32LE(4);
      if (result === PAIR.paired && peer.newKey &&
          sameMac(proof(peer.newKey, "pair-hs", this.o.pcId, hs, peer.pcNonce, peer.hsNonce), payload.subarray(8, 40))) {
        this.o.pairing.add(peer.headsetId, peer.name, peer.newKey);
        this.emit("pairing", { name: peer.name, headsetId: peer.headsetId, state: "paired" });
        this.ready(peer);
      } else if (result === PAIR.wrongCode) {
        this.setPairing(peer, "wrong", tries);
      } else if (result === PAIR.paired) {
        this.o.log({ kind: "control-error", where: "pairing", message: "the headset's confirmation did not match" });
        peer.socket.destroy();
      }
      // PAIR.newCode: a PairChallenge follows
    }
  }

  keepAlive() {
    const p = this.peer;
    if (!p || p.socket.connecting || p.socket.destroyed) return;
    const now = Date.now();
    if (now - (p.lastSent || 0) < 2000) return;
    p.lastSent = now;
    p.socket.write(frame(T.keepAlive, Buffer.alloc(0)));
  }

  pushStatus() {
    const p = this.peer;
    if (!p || p.socket.connecting || p.socket.destroyed) return;
    const f = this.o.flags() >>> 0;
    if (f === p.flags) return;
    p.flags = f;
    p.socket.write(frame(T.status, u32s(f)));
  }

  onData(peer, d) {
    peer.buf = Buffer.concat([peer.buf, d]);
    while (peer.buf.length >= 5) {
      const n = peer.buf.readUInt32LE(1);
      if (n > MAX_PAYLOAD) { peer.socket.destroy(); return; }
      if (peer.buf.length < 5 + n) return;
      const type = peer.buf[0], payload = peer.buf.subarray(5, 5 + n);
      peer.buf = peer.buf.subarray(5 + n);
      if (type >= T.auth && type <= T.pairResult) { this.onSecurity(peer, type, payload); continue; }
      if (!peer.ready) continue;   // nothing else before the headset is paired
      if (type === T.launch && payload.length >= 4) this.onLaunch(peer, payload.readUInt32LE(0));
      if (type === T.capabilities) {
        const caps = decodeCapabilities(payload);
        if (caps) { peer.capabilities = caps; this.emit("capabilities", { name: peer.name, headsetId: peer.headsetId, capabilities: caps }); }
      }
      if (type === T.telemetry) {
        const t = decodeTelemetry(payload);
        if (t) { peer.telemetry = t; this.emit("telemetry", { name: peer.name, headsetId: peer.headsetId, telemetry: t }); }
      }
      // anything else (keep-alive, newer messages): ignored
    }
  }

  async onLaunch(peer, target) {
    const name = Object.keys(TARGET).find((k) => TARGET[k] === target);
    let result = "unsupported";
    if (name) {
      // The headset's address: the desktop streamer connects to it like the SteamVR driver does.
      const address = String(peer.socket.remoteAddress || "").replace(/^::ffff:/, "");
      try { result = (await this.o.launch(name, { address })) || "failed"; } catch (e) { result = "failed"; this.o.log({ kind: "control-error", where: "launch", message: e.message }); }
    }
    this.o.log({ kind: "control-launch", target: name || target, result });
    if (!peer.socket.destroyed) peer.socket.write(frame(T.launchResult, u32s(target, RESULT[result] !== undefined ? RESULT[result] : RESULT.failed)));
    this.pushStatus();
  }
}

module.exports = { HeadsetControl, broadcastAddresses, loadPcId, encodeAnnounce, decodeRequest, decodeCapabilities, decodeTelemetry, FEATURES, CAPABILITIES_SIZE, TELEMETRY_SIZE,
  PC_MAGIC, HEADSET_MAGIC, ANNOUNCE_PORT, VERSION, T, AUTH, PAIR, FLAGS, TARGET, RESULT, ANNOUNCE_SIZE, REQUEST_SIZE, proof };

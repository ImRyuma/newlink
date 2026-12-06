"use strict";
// Headsets paired with this PC (stream/src/nl_auth.h): one 32-byte key per NewLink headset app, made when the user
// typed the code the headset showed. Kept in %APPDATA%\NewLink\pairing.txt, which NewLink's SteamVR driver and desktop
// streamer read too (stream/src/newlink_link.cpp, LoadPairing), in this format:
//   pc <this PC's id, hex>
//   headset <headset id, hex> <key, hex> <date paired, ISO 8601> <name>
// The keys are secrets: the file stays in the user's profile.
const fs = require("fs");
const path = require("path");

const HEX32 = /^[0-9a-f]{32}$/, HEX64 = /^[0-9a-f]{64}$/;
const cleanName = (s) => String(s || "").replace(/[\r\n\t]+/g, " ").trim().slice(0, 64) || "Headset";

class PairingStore {
  /** o.file: path of pairing.txt; o.pcId: this PC's id (16-byte Buffer). */
  constructor(o) {
    this.file = o.file;
    this.pcId = o.pcId;
    this.headsets = [];
    this.load();
  }

  load() {
    this.headsets = [];
    let text = "";
    try { text = fs.readFileSync(this.file, "utf8"); } catch (_) { return; }
    for (const line of text.split(/\r?\n/)) {
      const m = /^headset\s+(\S+)\s+(\S+)\s+(\S+)\s?(.*)$/.exec(line);
      if (!m || !HEX32.test(m[1]) || !HEX64.test(m[2])) continue;
      this.headsets.push({ id: m[1], key: m[2], since: m[3], name: cleanName(m[4]) });
    }
  }

  save() {
    const lines = ["# NewLink: headsets paired with this PC. The keys are secret: do not share this file.",
      "pc " + this.pcId.toString("hex"),
      ...this.headsets.map((h) => ["headset", h.id, h.key, h.since, h.name].join(" "))];
    fs.mkdirSync(path.dirname(this.file), { recursive: true });
    const tmp = this.file + ".tmp";
    fs.writeFileSync(tmp, lines.join("\r\n") + "\r\n");
    fs.renameSync(tmp, this.file);
  }

  /** The key shared with this headset (hex id), as a Buffer, or null. */
  get(id) {
    const h = this.headsets.find((x) => x.id === id);
    return h ? Buffer.from(h.key, "hex") : null;
  }

  add(id, name, key, now = new Date()) {
    if (!HEX32.test(id) || !Buffer.isBuffer(key) || key.length !== 32) throw new Error("bad pairing");
    this.headsets = this.headsets.filter((x) => x.id !== id);
    this.headsets.push({ id, key: key.toString("hex"), since: now.toISOString(), name: cleanName(name) });
    this.save();
  }

  /** Forgets a headset; true when it was paired. */
  remove(id) {
    const n = this.headsets.length;
    this.headsets = this.headsets.filter((x) => x.id !== id);
    if (this.headsets.length === n) return false;
    this.save();
    return true;
  }

  /** Without the keys. */
  list() { return this.headsets.map(({ id, since, name }) => ({ id, since, name })); }
}

/** A store kept in memory (tests, or when the profile folder cannot be written). */
class MemoryPairing extends PairingStore {
  constructor(pcId) { super({ file: null, pcId }); }
  load() { this.headsets = this.headsets || []; }
  save() {}
}

module.exports = { PairingStore, MemoryPairing };

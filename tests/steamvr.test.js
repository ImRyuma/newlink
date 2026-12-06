"use strict";
const assert = require("assert");
const fs = require("fs");
const os = require("os");
const path = require("path");
const { vrStartup, startSteamVR, steamThinksSteamVRRuns, steamRunning, steamGameRunning, regValue, STEAM_LINK } = require("../src/service/steamvr");

module.exports = [
  ["finds SteamVR's own launcher through OpenVR's paths file", () => {
    const dir = fs.mkdtempSync(path.join(os.tmpdir(), "newlink-vr-"));
    const runtime = path.join(dir, "SteamVR");
    fs.mkdirSync(path.join(runtime, "bin", "win64"), { recursive: true });
    fs.writeFileSync(path.join(runtime, "bin", "win64", "vrstartup.exe"), "");
    fs.mkdirSync(path.join(dir, "openvr"));
    fs.writeFileSync(path.join(dir, "openvr", "openvrpaths.vrpath"), "﻿" + JSON.stringify({ runtime: [path.join(dir, "missing"), runtime] }));
    assert.strictEqual(vrStartup(dir), path.join(runtime, "bin", "win64", "vrstartup.exe"));
    assert.strictEqual(vrStartup(path.join(dir, "none")), null, "no paths file: the Steam link is used");
    fs.rmSync(dir, { recursive: true, force: true });
  }],
  ["goes through Steam by default, and directly only when asked", () => {
    const opened = [];
    const none = path.join(os.tmpdir(), "newlink-no-openvr");
    assert.strictEqual(startSteamVR({ openLink: (u) => opened.push(u), localAppData: none }), "steam");
    assert.strictEqual(startSteamVR({ mode: "direct", openLink: (u) => opened.push(u), localAppData: none }), "steam", "no launcher found: Steam");
    assert.deepStrictEqual(opened, [STEAM_LINK, STEAM_LINK]);
  }],
  ["reads Steam's running flag for SteamVR from the registry", () => {
    const reg = (value) => () => "\r\nHKEY_CURRENT_USER\\Software\\Valve\\Steam\\Apps\\250820\r\n    Running    REG_DWORD    " + value + "\r\n";
    assert.strictEqual(regValue("k", "Running", reg("0x1")), "0x1");
    assert.strictEqual(steamThinksSteamVRRuns(reg("0x1"), true), true);
    assert.strictEqual(steamThinksSteamVRRuns(reg("0x0"), true), false);
    assert.strictEqual(steamThinksSteamVRRuns(() => { throw new Error("missing key"); }, true), false);
    assert.strictEqual(steamThinksSteamVRRuns(reg("0x1"), false), false, "Steam closed: the flag is a leftover");
  }],
  ["from the headset, starts SteamVR through Steam and checks it comes up", async () => {
    const { startSteamVRUnattended } = require("../src/service/steamvr");
    const opened = [];
    const openLink = (u) => opened.push(u);
    let r = await startSteamVRUnattended({ openLink, wait: async () => true });
    assert.strictEqual(r.via, "steam");
    assert.deepStrictEqual(opened, [STEAM_LINK], "one Steam link, no offline launcher");
    opened.length = 0;
    const waits = [false, true];
    r = await startSteamVRUnattended({ openLink, wait: async () => waits.shift(), restart: async () => ({ ok: true }), gameRunning: () => false });
    assert.strictEqual(r.via, "steam");
    assert.deepStrictEqual(opened, [STEAM_LINK, STEAM_LINK], "Steam restarted, then the link again");
  }],
  ["tells whether Steam runs, and whether it runs a game other than SteamVR", () => {
    assert.strictEqual(steamRunning(() => '"steam.exe","1234","Console","1","90 000 K"\r\n'), true);
    assert.strictEqual(steamRunning(() => "INFO: No tasks are running which match the specified criteria.\r\n"), false);
    const reg = (value) => () => "\r\nHKEY_CURRENT_USER\\Software\\Valve\\Steam\r\n    RunningAppID    REG_DWORD    " + value + "\r\n";
    assert.strictEqual(steamGameRunning(reg("0x0")), false);
    assert.strictEqual(steamGameRunning(reg("0x3d3c4")), false, "250820 is SteamVR itself");
    assert.strictEqual(steamGameRunning(reg("0x104f14")), false, "OVR Toolkit (1068820) is a SteamVR companion app");
    assert.strictEqual(steamGameRunning(reg("0x6f8e6")), true);
  }],
];

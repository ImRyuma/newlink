"use strict";
// VR Performance Logger, shipped with NewLink (folder "logger" next to NewLink.exe). When the user turns recording on,
// NewLink starts it and stops it when NewLink quits; the logger itself waits for SteamVR and records each session.
// A logger installed on its own (%LOCALAPPDATA%\Programs\VRPerformanceLogger) is used when present and never stopped
// by NewLink, since NewLink did not start it.
const fs = require("fs");
const path = require("path");
const { spawn, execFile } = require("child_process");

const STOP_SCRIPT = "try { $e = [System.Threading.EventWaitHandle]::OpenExisting('Local\\VRPerformanceLogger.Stop'); [void]$e.Set(); $e.Dispose() } catch { }";

class LoggerControl {
  /** @param {object} o {appDir: folder of NewLink.exe, localAppData, isRunning: async () => boolean} */
  constructor(o) {
    this.appDir = o.appDir;
    this.localAppData = o.localAppData || process.env.LOCALAPPDATA || "";
    this.isRunning = o.isRunning;
    this.started = false;
  }

  bundledExe() { return path.join(this.appDir, "logger", "VRPerformanceLogger.exe"); }
  standaloneExe() { return path.join(this.localAppData, "Programs", "VRPerformanceLogger", "VRPerformanceLogger.exe"); }
  /** The logger to run: NewLink's own copy, else a separate install. */
  exe() { return [this.bundledExe(), this.standaloneExe()].find((p) => fs.existsSync(p)) || null; }

  /** The logger's default data folder (sessions, its log, and the options file NewLink writes). */
  dataDir() { return path.join(this.localAppData, "VRPerformanceLogger"); }

  /** The recorded sessions: one folder per day (yyyy-MM-dd), each holding one folder per session (HH-mm-ss). */
  sessionsDir() { return path.join(this.dataDir(), "sessions"); }

  /**
   * The sessions in a sessions folder, oldest first: [{id: "yyyyMMdd_HHmmss", dir}]. Also reads the layout of older
   * logger versions (sessions\yyyyMMdd_HHmmss), which the logger moves into day folders when it starts.
   */
  static listSessions(root) {
    const list = [];
    const dirs = (d) => { try { return fs.readdirSync(d, { withFileTypes: true }).filter((e) => e.isDirectory()).map((e) => e.name); } catch (_) { return []; } };
    for (const name of dirs(root)) {
      const day = /^(\d{4})-(\d{2})-(\d{2})$/.exec(name);
      if (day) {
        for (const t of dirs(path.join(root, name))) {
          const m = /^(\d{2})-(\d{2})-(\d{2})$/.exec(t);
          if (m) list.push({ id: day[1] + day[2] + day[3] + "_" + m[1] + m[2] + m[3], dir: path.join(root, name, t) });
        }
      } else if (/^\d{8}_\d{6}$/.test(name)) list.push({ id: name, dir: path.join(root, name) });
    }
    return list.sort((a, b) => (a.id < b.id ? -1 : a.id > b.id ? 1 : 0));
  }

  /** Seconds covered by one metrics row, 1 to 30 (1 when missing or invalid). */
  static sampleSec(v) {
    const n = Math.round(Number(v));
    return Number.isFinite(n) ? Math.min(30, Math.max(1, n)) : 1;
  }

  /**
   * Writes the options NewLink controls to settings.ini in the data folder. A running logger reads it within 10 s,
   * so a change applies without restarting it (and without cutting the session being recorded).
   */
  writeOptions(o) {
    const sec = LoggerControl.sampleSec(o && o.sampleSec);
    const file = path.join(this.dataDir(), "settings.ini");
    const text = "# Written by NewLink: options for the VR Performance Logger. Changes apply within 10 seconds.\n"
      + "# Seconds covered by one row of metrics.csv (1 to 30).\nsample_sec = " + sec + "\n";
    try { if (fs.readFileSync(file, "utf8") === text) return { ok: true, sampleSec: sec, unchanged: true }; } catch (_) { /* first write */ }
    fs.mkdirSync(this.dataDir(), { recursive: true });
    fs.writeFileSync(file, text);
    return { ok: true, sampleSec: sec };
  }

  /** Where NewLink leaves the headset's live values for the logger (it reads them once a second). */
  liveFile() { return path.join(this.dataDir(), "live", "newlink-headset.json"); }

  /**
   * The NewLink headset app's telemetry (headset-control.js, decodeTelemetry), written for the logger so it records
   * the headset's battery, temperature, Wi-Fi and stream on every brand without adb. Replaced in one step (write, then
   * rename) so the logger never reads half a file; the logger ignores it once it is a few seconds old.
   */
  writeHeadsetTelemetry(telemetry, model, now = Date.now()) {
    const file = this.liveFile(), tmp = file + ".tmp";
    fs.mkdirSync(path.dirname(file), { recursive: true });
    fs.writeFileSync(tmp, JSON.stringify(Object.assign({ t: now, source: "newlink-app", model: model || null }, telemetry)));
    fs.renameSync(tmp, file);
  }

  /** Starts recording unless a logger already runs (then it is left alone). */
  async start() {
    const exe = this.exe();
    if (!exe) return { ok: false, reason: "not-installed" };
    if (await this.isRunning()) return { ok: true, already: true };
    spawn(exe, [], { detached: true, stdio: "ignore", windowsHide: true, cwd: path.dirname(exe) }).unref();
    this.started = true;
    return { ok: true };
  }

  /** Stops the logger only if NewLink started it; it closes the current session first. */
  async stop() {
    if (!this.started) return { ok: true, skipped: true };
    this.started = false;
    await new Promise((resolve) => execFile("powershell.exe", ["-NoProfile", "-NonInteractive", "-Command", STOP_SCRIPT],
      { windowsHide: true, timeout: 10000 }, () => resolve()));
    return { ok: true };
  }

  /** Opens the session viewer: through the running logger, else as a viewer-only process. */
  async openViewer() {
    const exe = this.exe();
    if (!exe) return { opened: false, reason: "not-installed" };
    const args = (await this.isRunning()) ? ["--open-viewer"] : ["--viewer"];
    spawn(exe, args, { detached: true, stdio: "ignore", windowsHide: true, cwd: path.dirname(exe) }).unref();
    return { opened: true };
  }
}

module.exports = { LoggerControl };

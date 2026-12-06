"use strict";
// System check for the Diagnostics tab and the support report: what on this PC can keep NewLink from streaming well.
// Everything here only reads (processes, a few files, Windows' own reports through PowerShell); nothing is changed.
//
//  - collect(): gathers the facts (GPUs, network profiles and adapters, OpenXR layers, NewLink's own state files).
//  - checks(): turns them into findings {id, level, key, vars}: level "ok", "info", "warn" or "error", key the text's
//    translation key (locales/*.json, "app.diag.*").
//  - report(): a plain-text report the user can attach to an issue: a summary, the findings, the facts and the useful
//    part of the logs (reportLogs), with the Windows user name, the PC's name and the network names taken out.
//
// The list of software known to get in the way is NewLink's own, by category (audio processors that hold the audio
// devices, network "boosters", filters and traffic shapers, VPNs, security suites, frame limiters, overlays and hardware
// monitors, recorders that share the video encoder, animated wallpapers, peripheral suites, other streaming apps).
const fs = require("fs");
const os = require("os");

// Known software, found by process name (lower case) or by a file it installs. level: how much it tends to matter.
const KNOWN_SOFTWARE = [
  { id: "sonar", category: "audio", level: "warn", processes: ["steelseriessonar.exe"] },
  { id: "nahimic", category: "audio", level: "warn", processes: ["nahimicsvc64.exe", "nahimicservice.exe", "nahimic3.exe"] },
  { id: "rtss", category: "frames", level: "warn", processes: ["rtss.exe"] },
  { id: "nvidiaOverlay", category: "frames", level: "info", processes: ["nvidia overlay.exe", "nvidia share.exe"] },
  // Hardware monitors that poll the GPU's sensors: frequent polling is a known cause of VR stutter.
  { id: "afterburner", category: "frames", level: "info", processes: ["msiafterburner.exe"] },
  // Recorders and game streamers: while they record or keep a replay, they share the GPU's video encoder with NewLink.
  { id: "recorder", category: "encoder", level: "info", processes: ["obs64.exe", "obs32.exe", "streamlabs obs.exe", "medal.exe",
    "medalencoder.exe", "xsplit.core.exe", "bdcam.exe", "overwolf.exe"] },
  { id: "remoteDesktop", category: "encoder", level: "info", processes: ["parsecd.exe", "sunshine.exe"] },
  // Animated wallpapers keep rendering on the GPU behind the game.
  { id: "wallpaper", category: "frames", level: "info", processes: ["wallpaper32.exe", "wallpaper64.exe", "lively.exe"] },
  // Lighting and peripheral suites: reported to cause stutter in VR (their overlays and device polling).
  { id: "rgbSuite", category: "frames", level: "info", processes: ["armourycrate.service.exe", "armourycrate.usersessionhelper.exe",
    "razer synapse 3.exe", "razer synapse service.exe", "razerappengine.exe", "icue.exe"] },
  { id: "killer", category: "network", level: "warn", processes: ["killernetworkservice.exe", "killer intelligence center.exe", "xtendsoftapservice.exe"] },
  { id: "smartbyte", category: "network", level: "warn", processes: ["smartbytenetworkservice.exe", "smartbyte.exe"] },
  { id: "lenovoNetFilter", category: "network", level: "warn", files: ["C:\\Windows\\System32\\drivers\\FBNetFlt.sys"] },
  // Traffic shapers (cFosSpeed comes with many motherboards' network software, GameFirst with ASUS ROG ones).
  { id: "trafficShaper", category: "network", level: "warn", processes: ["cfosspeed.exe", "cfosspeeds.exe", "gamefirst.exe", "nlsvc.exe",
    "netlimiter.exe"] },
  { id: "vpn", category: "network", level: "info", processes: ["nordvpn-service.exe", "nordvpn.exe", "protonvpn.exe", "protonvpnservice.exe",
    "expressvpnd.exe", "expressvpn.exe", "pia-service.exe", "surfshark.service.exe", "surfshark.exe", "windscribe.exe", "mullvad-daemon.exe",
    "portmaster-core.exe"] },
  { id: "securitySuite", category: "security", level: "info", processes: ["avastsvc.exe", "avgsvc.exe", "mcshield.exe", "bdservicehost.exe",
    "ekrn.exe", "avp.exe", "nortonsvc.exe"] },
  { id: "otherStreamer", category: "vr", level: "info", processes: ["virtualdesktop.streamer.exe", "alvr dashboard.exe", "alvr_dashboard.exe",
    "virtualdesktop.service.exe", "streaming assistant.exe", "pico connect.exe", "oculusclient.exe", "ovrserver_x64.exe"] },
];

// OpenXR API layers that cause trouble in VR games (registry names, lower case).
const KNOWN_XR_LAYERS = [
  { id: "openxrToolkit", level: "warn", match: /xr_apilayer_mbucchia_toolkit|openxr-toolkit/i },
];

const VPN_ADAPTER = /tap-windows|wireguard|wintun|nordlynx|openvpn|zerotier|hamachi|tailscale|proton|surfshark|expressvpn|mullvad|windscribe|fortinet|anyconnect|globalprotect/i;
const VENDORS = { "10de": "NVIDIA", "1002": "AMD", "8086": "Intel", "1414": "Microsoft" };

// One PowerShell call for what Windows reports: display adapters, network profiles, the adapters that are up and the
// one the default route goes through, and the implicit OpenXR layers. Read-only cmdlets, no administrator rights.
const COLLECT_SCRIPT = [
  "[Console]::OutputEncoding = [Text.Encoding]::UTF8",
  "$o = [ordered]@{}",
  "$o.gpus = @(Get-CimInstance Win32_VideoController | ForEach-Object { @{ name = $_.Name; pnp = $_.PNPDeviceID; driver = $_.DriverVersion; status = $_.Status } })",
  "$o.profiles = @(Get-NetConnectionProfile -ErrorAction SilentlyContinue | ForEach-Object { @{ name = $_.Name; alias = $_.InterfaceAlias; category = [string]$_.NetworkCategory } })",
  "$o.adapters = @(Get-NetAdapter -ErrorAction SilentlyContinue | Where-Object Status -eq 'Up' | ForEach-Object { @{ name = $_.Name; desc = $_.InterfaceDescription; media = [string]$_.PhysicalMediaType; virtual = [bool]$_.Virtual; speed = [string]$_.LinkSpeed } })",
  "$o.cpu = @(Get-CimInstance Win32_Processor | ForEach-Object { @{ name = $_.Name.Trim(); cores = $_.NumberOfCores; threads = $_.NumberOfLogicalProcessors } })",
  "$o.ramGb = [math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory / 1GB, 1)",
  // Laptops: on battery the GPU slows down. BatteryStatus 2 is on mains power.
  "$o.battery = @(Get-CimInstance Win32_Battery -ErrorAction SilentlyContinue | ForEach-Object { @{ percent = $_.EstimatedChargeRemaining; onMains = ($_.BatteryStatus -eq 2) } })",
  "$p = (powercfg /getactivescheme) -join ' '",
  "$o.powerPlan = if ($p -match '\\((.+)\\)') { $Matches[1] } else { '' }",
  "$r = Get-NetRoute -DestinationPrefix 0.0.0.0/0 -ErrorAction SilentlyContinue | Sort-Object RouteMetric | Select-Object -First 1",
  "$o.route = if ($r) { $r.InterfaceAlias } else { '' }",
  // Hardware-accelerated GPU scheduling (HwSchMode 2: on) and Game Bar's background recording ("record what happened",
  // which keeps the video encoder busy while a game runs).
  "$g = Get-ItemProperty 'HKLM:\\SYSTEM\\CurrentControlSet\\Control\\GraphicsDrivers' -ErrorAction SilentlyContinue",
  "$o.hags = if ($g -and $g.HwSchMode) { [int]$g.HwSchMode } else { 0 }",
  "$d = Get-ItemProperty 'HKCU:\\Software\\Microsoft\\Windows\\CurrentVersion\\GameDVR' -ErrorAction SilentlyContinue",
  "$o.backgroundRecording = [bool]($d -and $d.AppCaptureEnabled -eq 1 -and $d.HistoricalCaptureEnabled -eq 1)",
  "$l = Get-Item 'HKLM:\\SOFTWARE\\Khronos\\OpenXR\\1\\ApiLayers\\Implicit' -ErrorAction SilentlyContinue",
  "$o.xrLayers = @(if ($l) { $l.GetValueNames() })",
  "$o | ConvertTo-Json -Depth 4 -Compress",
].join("\n");

/** GPU vendor from a PnP device id (PCI\VEN_10DE&...), or null for virtual display adapters. */
function gpuVendor(pnp) {
  const m = /VEN_([0-9A-F]{4})/i.exec(String(pnp || ""));
  return m ? VENDORS[m[1].toLowerCase()] || "other" : null;
}

/**
 * Whether a display adapter is a processor's integrated graphics, from its vendor and name: Intel's, except the Arc
 * A/B cards; AMD's "Radeon(TM) Graphics", "Radeon 610M"-style and Vega ones, not the Radeon RX / Pro cards.
 */
function isIntegrated(g) {
  const name = String((g && g.name) || "");
  if (g.vendor === "Intel") return !/\bArc\b.*\b[AB]\d{3}/i.test(name);
  if (g.vendor === "AMD") return !/\bRX\b|\bPro\b|Instinct|FirePro/i.test(name) && /Radeon.*(Graphics|\d{3}M\b|Vega)/i.test(name);
  return false;
}

/**
 * Integrated graphics working next to a dedicated card (a laptop in hybrid / Optimus mode, or a desktop with both
 * enabled): {integrated, discrete} names, or null. In a laptop's dedicated-GPU-only (MUX) mode Windows no longer
 * lists the integrated one.
 */
function hybridGpus(gpus) {
  const real = (gpus || []).filter((g) => g.vendor && g.vendor !== "Microsoft" && g.vendor !== "other" && (!g.status || g.status === "OK"));
  const igpu = real.find(isIntegrated);
  const dgpu = real.find((g) => !isIntegrated(g));
  return igpu && dgpu ? { integrated: igpu.name, discrete: dgpu.name } : null;
}

/** Software of KNOWN_SOFTWARE found running (processes: Set of lower-case image names) or installed (exists(file)). */
function findSoftware(processes, exists = fs.existsSync) {
  return KNOWN_SOFTWARE.filter((s) =>
    (s.processes || []).some((p) => processes.has(p)) || (s.files || []).some((f) => { try { return exists(f); } catch (_) { return false; } }));
}

/**
 * Gathers the facts. o: {run(file, args) -> Promise<stdout>, processes: Set, steamvr: {installed, running, driver,
 * driverActive}, driverLive: object|null, headset: {name, appVersion, telemetry}|null, exists(file)}.
 */
async function collect(o) {
  let windows = {};
  try { windows = JSON.parse((await o.run("powershell.exe", ["-NoProfile", "-NonInteractive", "-Command", COLLECT_SCRIPT])).trim() || "{}"); }
  catch (_) { windows = {}; }
  const arr = (v) => (Array.isArray(v) ? v : v ? [v] : []);
  return {
    at: new Date().toISOString(),
    os: { release: os.release(), arch: os.arch() },
    gpus: arr(windows.gpus).map((g) => ({ name: g.name, vendor: gpuVendor(g.pnp), driver: g.driver || null, status: g.status || null })),
    profiles: arr(windows.profiles),
    adapters: arr(windows.adapters),
    cpu: arr(windows.cpu),
    ramGb: windows.ramGb || null,
    battery: arr(windows.battery)[0] || null,   // null: a desktop PC
    powerPlan: windows.powerPlan || "",
    hags: windows.hags === 2,                                   // hardware-accelerated GPU scheduling on
    backgroundRecording: windows.backgroundRecording === true,  // Game Bar records the last minutes of games
    route: windows.route || "",
    xrLayers: arr(windows.xrLayers).map(String),
    software: findSoftware(o.processes || new Set(), o.exists).map((s) => s.id),
    // Which processes of each software were found (the findings name them).
    softwareProcesses: Object.fromEntries(findSoftware(o.processes || new Set(), o.exists)
      .map((s) => [s.id, (s.processes || []).filter((p) => (o.processes || new Set()).has(p))])),
    streamSettings: o.streamSettings || null,   // driver-settings.txt: what the driver streams with
    steamvrInfo: o.steamvrInfo || null,         // steamvrInfo(): version, settings that matter, other drivers
    crashes: o.crashes || null,                 // NewLink's own crash dumps
    steamvr: o.steamvr || {},
    driverLive: o.driverLive || null,
    headset: o.headset || null,
  };
}

/** Findings from collect()'s facts, most important first. ignored: ids the user chose not to be warned about. */
function checks(d, ignored = []) {
  const out = [];
  const add = (id, level, key, vars) => { if (!ignored.includes(id) || level === "ok" || level === "error") out.push({ id, level, key, vars }); };
  const sv = d.steamvr || {};

  // SteamVR and NewLink's driver.
  if (!sv.installed) add("steamvr", "error", "app.diag.steamvr.missing");
  else if (sv.driver === "off") add("steamvr", "warn", "app.diag.steamvr.driverOff");
  else if (sv.driver === "safe-mode") add("steamvr", "error", "app.diag.steamvr.safeMode");
  else if (sv.running && sv.driverActive === false) add("steamvr", "info", "app.diag.steamvr.notNewLink");
  else add("steamvr", "ok", sv.running ? "app.diag.steamvr.running" : "app.diag.steamvr.ready");

  // GPU and encoder: what the driver found when SteamVR last started (driver-live.json).
  const live = d.driverLive || {};
  if (live.error) add("encoder", "error", "app.diag.encoder.error", { error: live.error, gpu: live.gpu || "?" });
  else if (live.encoder) add("encoder", "ok", "app.diag.encoder.ok", { encoder: live.encoder, gpu: live.gpu || "?", codec: String(live.codec || "").toUpperCase() });
  else add("encoder", "info", "app.diag.encoder.unknown");
  const real = (d.gpus || []).filter((g) => g.vendor && g.vendor !== "Microsoft");
  if (!real.length) add("gpu", "warn", "app.diag.gpu.none");
  for (const g of real) add("gpu:" + g.name, g.status && g.status !== "OK" ? "info" : "ok", "app.diag.gpu.item", { name: g.name, vendor: g.vendor, driver: g.driver || "?" });
  // Hybrid graphics: SteamVR games can freeze the whole PC for minutes (seen with VRChat on a Legion laptop, gone in
  // dedicated-GPU-only mode).
  const hybrid = hybridGpus(d.gpus);
  if (hybrid) add("hybridGpu", "warn", "app.diag.gpu.hybrid", hybrid);

  // Network.
  const route = (d.adapters || []).find((a) => a.name === d.route) || null;
  if (route && VPN_ADAPTER.test(route.desc + " " + route.name)) add("vpnRoute", "warn", "app.diag.net.vpnRoute", { name: route.name });
  else if (route && /802\.11|wireless|wi-?fi/i.test(route.media + " " + route.desc)) add("pcWifi", "warn", "app.diag.net.pcWifi");
  else if (route) add("pcWired", "ok", "app.diag.net.pcWired", { name: route.name });
  const pub = (d.profiles || []).filter((p) => p.category === "Public" && (!route || p.alias === route.name));
  if (pub.length) add("publicNetwork", "info", "app.diag.net.public", { name: pub[0].name || pub[0].alias });
  const vpnUp = (d.adapters || []).filter((a) => a !== route && VPN_ADAPTER.test(a.desc + " " + a.name));
  if (vpnUp.length) add("vpnAdapter", "info", "app.diag.net.vpnAdapter", { names: vpnUp.map((a) => a.name).join(", ") });
  const wifi = d.headset && d.headset.telemetry && d.headset.telemetry.wifi;
  if (wifi && wifi.mhz) {
    if (wifi.mhz < 3000) add("headsetBand", "warn", "app.diag.net.headset24");
    else if (wifi.rssiDbm !== null && wifi.rssiDbm !== undefined && wifi.rssiDbm < -67) add("headsetSignal", "warn", "app.diag.net.headsetWeak", { dbm: wifi.rssiDbm });
    else add("headsetWifi", "ok", "app.diag.net.headsetOk", { ghz: (wifi.mhz / 1000).toFixed(1), dbm: wifi.rssiDbm });
  }

  // Software known to get in the way, and OpenXR layers.
  for (const id of d.software || []) {
    const s = KNOWN_SOFTWARE.find((x) => x.id === id);
    if (s) add("sw:" + id, s.level, "app.diag.sw." + id, { names: ((d.softwareProcesses || {})[id] || []).join(", ") });
  }
  // A laptop on battery: Windows and the GPU driver slow the GPU down.
  if (d.battery && d.battery.onMains === false) add("onBattery", "warn", "app.diag.power.battery", { percent: d.battery.percent });
  if (d.backgroundRecording) add("backgroundRecording", "warn", "app.diag.gpu.backgroundRecording");
  // Reports are mixed, but turning it off is a common fix for stutter in SteamVR: only mentioned.
  if (d.hags) add("hags", "info", "app.diag.gpu.hags");
  for (const l of KNOWN_XR_LAYERS) if ((d.xrLayers || []).some((n) => l.match.test(n))) add("xr:" + l.id, l.level, "app.diag.xr." + l.id);

  const rank = { error: 0, warn: 1, info: 2, ok: 3 };
  return out.sort((a, b) => rank[a.level] - rank[b.level]);
}

/** Replaces the Windows user name (in paths and elsewhere) and the PC's name so a shared report does not carry them. */
function scrub(text, user = os.userInfo().username, host = os.hostname()) {
  let s = String(text);
  if (user && user.length >= 2) s = s.split(user).join("<user>");
  if (host && host.length >= 3) s = s.split(host).join("<pc>");
  return s;
}

/**
 * What matters of SteamVR for support: its version (Steam's build, and the beta branch if any), the settings that
 * change how NewLink's stream looks or runs, and the other drivers it loads. o: {runtime: SteamVR's folder, config:
 * steamvr.vrsettings's folder, read(file) -> text}.
 */
function steamvrInfo(o) {
  const read = o.read || ((f) => fs.readFileSync(f, "utf8"));
  const out = { build: null, beta: null, version: null, settings: {}, drivers: {} };
  try {
    const acf = read(require("path").join(o.runtime, "..", "..", "appmanifest_250820.acf"));
    const m = /"buildid"\s+"(\d+)"/.exec(acf), b = /"BetaKey"\s+"([^"]*)"/i.exec(acf);
    out.build = m ? m[1] : null;
    out.beta = b && b[1] && b[1].toLowerCase() !== "public" ? b[1] : null;   // "public": the normal release
  } catch (_) { /* SteamVR not from Steam, or moved */ }
  try {
    const vs = JSON.parse(read(require("path").join(o.config, "steamvr.vrsettings")));
    const sv = vs.steamvr || {};
    out.version = sv.lastVersionNotice || null;   // the last version SteamVR announced: the one installed, or close
    for (const k of ["forcedDriver", "requireHmd", "activateMultipleDrivers", "enableHomeApp", "motionSmoothing",
      "supersampleManualOverride", "supersampleScale", "allowSupersampleFiltering", "preferredRefreshRate", "directMode"]) {
      if (sv[k] !== undefined) out.settings[k] = sv[k];
    }
    for (const [section, v] of Object.entries(vs)) {
      if (section.startsWith("driver_") && v && typeof v === "object" && v.enable !== undefined) out.drivers[section.slice(7)] = !!v.enable;
    }
  } catch (_) { /* no settings file yet */ }
  return out;
}

/**
 * The parts of NewLink's logs worth sending, so that the start of a session is not pushed out by its statistics.
 * vrserver: SteamVR's vrserver.txt (current session), previous: vrserver.previous.txt, session: NewLink's session.log.
 */
function reportLogs({ vrserver = "", previous = "", session = "" } = {}) {
  const lines = (t) => String(t || "").split(/\r?\n/).filter(Boolean);
  const newlink = (t) => lines(t).filter((l) => l.includes("[NewLink]"));
  const trouble = /error|fail|lost|crash|timeout|timed out|refus|denied|could not|cannot|unable|warning|dropped|skipped \d*[1-9]/i;
  const out = {};
  const cur = newlink(vrserver);
  const start = Math.max(0, cur.map((l) => /driver started/.test(l)).lastIndexOf(true));
  const run = cur.slice(start);
  out["vrserver.txt, NewLink: start of the session"] = run.slice(0, 60).join("\n");
  out["vrserver.txt, NewLink: problems in the session"] = run.filter((l) => trouble.test(l)).slice(-80).join("\n");
  out["vrserver.txt, NewLink: last lines"] = run.slice(-120).join("\n");
  // SteamVR's own errors (other drivers, the compositor), without the input-binding noise every session has; the
  // same error at every start is shown once, with how many times and when last.
  const errors = new Map();
  for (const l of lines(vrserver)) {
    if (!/\[Error\]/.test(l) || /LoadActionManifest|has no configured binding|Old connection found/.test(l)) continue;
    const text = l.slice(l.indexOf("[Error]"));
    const e = errors.get(text) || { n: 0, last: "" };
    e.n++;
    e.last = l.slice(0, l.indexOf(" [Error]"));
    errors.delete(text);
    errors.set(text, e);   // last seen last
  }
  out["vrserver.txt, SteamVR errors"] = [...errors].slice(-30).map(([text, e]) => `${e.last} ${text}${e.n > 1 ? ` (x${e.n})` : ""}`).join("\n");
  const prev = newlink(previous);
  out["vrserver.previous.txt, NewLink: problems and last lines"] = prev.filter((l) => trouble.test(l)).slice(-40)
    .concat(["..."], prev.slice(-30)).join("\n");
  // session.log: the headset's capabilities come at every connection; keep only the ones that changed.
  let lastCaps = "";
  out["NewLink session.log"] = lines(session).filter((l) => {
    if (!l.includes('"kind":"headset-capabilities"')) return true;
    const caps = l.slice(l.indexOf("{"));
    if (caps === lastCaps) return false;
    lastCaps = caps;
    return true;
  }).slice(-200).join("\n");
  return out;
}

/** A few lines on top of the report: what was streamed, from what to what. */
function summary(d, o = {}) {
  const s = d.streamSettings || {}, sv = d.steamvrInfo || {}, live = d.driverLive || {}, h = d.headset || {};
  const caps = h.capabilities || {};
  const gpus = (d.gpus || []).filter((g) => g.vendor && g.vendor !== "Microsoft").map((g) => `${g.name} (driver ${g.driver || "?"})`).join(", ");
  const route = (d.adapters || []).find((a) => a.name === d.route);
  const wifi = h.telemetry && h.telemetry.wifi;
  return [
    `NewLink: ${(o.app && o.app.version) || "?"}; headset app ${h.appVersion || "not connected"}`,
    `Headset: ${caps.system || h.name || "none"}${caps.runtime ? `, runtime ${caps.runtime.name} ${caps.runtime.version || ""}` : ""}` +
      (wifi && wifi.mhz ? `, Wi-Fi ${(wifi.mhz / 1000).toFixed(1)} GHz ${wifi.rssiDbm} dBm, link ${wifi.txMbps || "?"} Mb/s` : ""),
    `PC: ${(d.cpu || []).map((c) => c.name).join(", ") || "?"}, ${d.ramGb || "?"} GB RAM; ${gpus || "no GPU found"}` +
      (d.battery ? `; laptop ${d.battery.onMains ? "on mains power" : "ON BATTERY"} (${d.battery.percent} %)` : "") +
      (d.powerPlan ? `; power plan ${d.powerPlan}` : ""),
    `Network: ${route ? `${route.name} (${route.desc}, ${route.speed || "?"})` : "no default route"}`,
    `SteamVR: ${sv.version || "?"} (build ${sv.build || "?"}${sv.beta ? `, beta ${sv.beta}` : ""}); ` +
      `other drivers on: ${Object.entries(sv.drivers || {}).filter(([k, on]) => on && k !== "newlink").map(([k]) => k).join(", ") || "none"}`,
    `Stream: render ${s.eyeSize || "?"} px, encode ${Number(s.encodeSize) > 0 ? s.encodeSize + " px" : "full size"}` +
      (Number(s.encodeSize) > 0 ? ` (foveated ${s.foveaGaze === "1" ? "following the eyes" : "centred"}, borders ${s.warpEdgePercent || "?"} %)` : "") +
      `, ${s.codec || "?"}, ${Math.round(Number(s.bitrateKbps || 0) * 2 / 1000) || "?"} Mb/s ${s.adaptiveBitrate === "0" ? "fixed" : "adaptive"}, ${s.refreshRate || "?"} Hz` +
      `, sharpening ${s.sharpenPercent || 0} %, colours ${s.colorMode || "?"}`,
    live.encoder ? `Last stream: ${live.encoder} on ${live.gpu}, ${live.encode_px || "?"} of ${live.render_px || "?"} px, ` +
      `${live.encoded_fps} fps encoded, encode ${live.encode_ms_avg} ms (max ${live.encode_ms_max}), ${Math.round((live.sent_kbps || 0) / 1000)} Mb/s sent, ` +
      `RTT ${live.rtt_ms} ms, ${live.skipped_busy || 0} frames left out (encoder busy), ${live.skipped_network || 0} (network)` : "Last stream: none",
  ];
}

/**
 * Plain-text support report: the findings (in English, from the translation table given), the facts, the app's
 * version and the last lines of NewLink's logs. o: {app: {name, version}, en: translation table, logs: {name: text}}.
 */
function report(d, found, o = {}) {
  const en = o.en || {};
  const tr = (f) => {
    let s = en[f.key] || f.key;
    for (const [k, v] of Object.entries(f.vars || {})) s = s.split("{" + k + "}").join(String(v));
    return s;
  };
  const lines = [`${(o.app && o.app.name) || "NewLink"} ${(o.app && o.app.version) || ""} diagnostic report, ${d.at}`,
    `Windows ${d.os && d.os.release} ${d.os && d.os.arch}`, "", "Summary:", ...summary(d, o).map((l) => "  " + l), "", "Findings:"];
  for (const f of found) lines.push(`  [${f.level}] ${tr(f)}`);
  // Network names (often the box's or the place's) stay out of a shared report; their category is what matters.
  const facts = Object.assign({}, d, { profiles: (d.profiles || []).map((p) => ({ alias: p.alias, category: p.category })) });
  const networks = (d.profiles || []).map((p) => p.name).filter((n) => n && n.length >= 3 && !(d.adapters || []).some((a) => a.name === n));
  lines.push("", "Facts:", JSON.stringify(facts, null, 2));
  for (const [name, text] of Object.entries(o.logs || {})) {
    lines.push("", `--- ${name} ---`, String(text || "").split(/\r?\n/).slice(-200).join("\n") || "(nothing)");
  }
  let text = lines.join("\n") + "\n";
  for (const n of networks) text = text.split(n).join("<network>");
  return scrub(text);
}

/** The last bytes of a file as text ("" if it cannot be read): logs can be large. */
function tail(file, bytes = 64 * 1024) {
  try {
    const st = fs.statSync(file);
    const fd = fs.openSync(file, "r");
    const len = Math.min(bytes, st.size);
    const buf = Buffer.alloc(len);
    fs.readSync(fd, buf, 0, len, st.size - len);
    fs.closeSync(fd);
    return buf.toString("utf8");
  } catch (_) { return ""; }
}

module.exports = { KNOWN_SOFTWARE, COLLECT_SCRIPT, gpuVendor, isIntegrated, hybridGpus, findSoftware, collect, checks, report, scrub, tail, steamvrInfo, reportLogs, summary };

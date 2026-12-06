// Bridge between NewLink's interface and the Tauri backend: the same `window.newlink` API as Electron's preload.js,
// so the page itself is unchanged. Commands go through Tauri's invoke, events through its event system.
"use strict";
(function () {
  const tauri = window.__TAURI__;
  if (!tauri || !tauri.core) return;   // not in Tauri: demo-bridge.js takes over
  const call = (command) => (arg) => tauri.core.invoke(command, { arg: arg === undefined ? null : arg });
  window.newlink = {
    demo: false,
    getState: call("get_state"),
    setSettings: call("set_settings"),
    checkUpdate: call("check_update"),
    runChecks: call("run_checks"),
    openExternal: call("open_external"),
    // Not wired to the PICO service yet in this prototype.
    openViewer: call("not_yet"),
    launchSteamVR: call("not_yet"),
    disconnect: call("not_yet"),
    calibrateTrackers: call("not_yet"),
    returnToPico: call("not_yet"),
    on(event, cb) {
      if (!["headset", "stats", "trackers", "logger"].includes(event)) return;
      tauri.event.listen("newlink:" + event, (e) => cb(e.payload));
    },
  };
})();

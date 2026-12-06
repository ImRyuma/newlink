"use strict";
// Bridge between the interface and the main process: the page only gets these functions, no Node.js access.
const { contextBridge, ipcRenderer } = require("electron");

const call = (channel) => (arg) => ipcRenderer.invoke("newlink:" + channel, arg);
contextBridge.exposeInMainWorld("newlink", {
  demo: false,
  getState: call("get-state"),
  setSettings: call("set-settings"),
  checkUpdate: call("check-update"),
  openViewer: call("open-viewer"),
  openSessionsFolder: call("open-sessions-folder"),
  diagnostics: call("diagnostics"),
  diagnosticsReport: call("diagnostics-report"),
  performance: call("performance"),
  performanceRun: call("performance-run"),
  openExternal: call("open-external"),
  launchSteamVR: call("launch-steamvr"),
  installVrcft: call("install-vrcft"),
  viewProfile: call("view-profile"),
  renameHeadset: call("rename-headset"),
  mergeHeadsets: call("merge-headsets"),
  forgetHeadset: call("forget-headset"),
  pairCode: call("pair-code"),
  unpairHeadset: call("unpair-headset"),
  closeApp: call("close-app"),
  setStartWithWindows: call("start-with-windows"),
  setTitleBar: call("title-bar"),
  on(event, cb) {
    if (!["headset", "stats", "logger", "settings", "profiles", "pairing", "audio-sources", "close-request", "performance-progress"].includes(event)) return;
    ipcRenderer.on("newlink:" + event, (_e, data) => cb(data));
  },
});

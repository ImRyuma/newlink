# Experimental

Prototypes that are not part of NewLink yet.

- `shell-tauri/`: NewLink's interface, unchanged, in a Tauri 2 window (Windows' own WebView2). `build.rs`
  stages the page with a small bridge (`ui/tauri-bridge.js`) that provides the same `window.newlink` API as
  Electron's preload. Settings are read from `%APPDATA%\NewLink\settings.json` and changes stay in memory; the
  driver and the headset control channel are not wired in yet. Build: `cargo build --release` (3 MB exe).

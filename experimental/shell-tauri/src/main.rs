//! Prototype: NewLink's interface in a Tauri window (Windows' own WebView2) instead of Electron.
//!
//! This step checks the shell only: the page, its translations and the `window.newlink` bridge. The settings are
//! read from NewLink's `%APPDATA%\NewLink\settings.json` and changes stay in memory (the Electron NewLink may be
//! running and owns that file). No connection to the PICO service yet: that is `experimental/service-rs`, which
//! the session logic will use next.
//!
//! SPDX-License-Identifier: GPL-3.0-or-later

#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

use serde_json::{json, Value};
use std::sync::Mutex;
use tauri::State;

struct Shared {
    settings: Mutex<Value>,
}

fn settings_file() -> std::path::PathBuf {
    std::path::Path::new(&std::env::var("APPDATA").unwrap_or_default()).join("NewLink").join("settings.json")
}

fn load_settings() -> Value {
    std::fs::read_to_string(settings_file()).ok().and_then(|s| serde_json::from_str(&s).ok()).unwrap_or_else(|| json!({}))
}

/// `"game.bitrate.hd"` -> settings.game.bitrate.hd = value (the same rule as main.js: plain names only).
fn set_path(root: &mut Value, key: &str, value: Value) -> bool {
    let parts: Vec<&str> = key.split('.').collect();
    let valid = |p: &&str| !p.is_empty() && p.chars().all(|c| c.is_ascii_alphanumeric() || c == '_')
        && !["__proto__", "constructor", "prototype"].contains(p);
    if !parts.iter().all(valid) {
        return false;
    }
    let mut node = root;
    for p in &parts[..parts.len() - 1] {
        if !node.get(*p).map_or(false, Value::is_object) {
            node[*p] = json!({});
        }
        node = node.get_mut(*p).unwrap();
    }
    node[*parts.last().unwrap()] = value;
    true
}

#[tauri::command]
fn get_state(shared: State<Shared>, arg: Value) -> Value {
    let _ = arg;
    json!({
        "app": { "version": env!("CARGO_PKG_VERSION") },
        "settings": shared.settings.lock().unwrap().clone(),
        "headset": { "name": null, "live": false, "connection": null, "steamvr": "stopped", "streaming": false,
                     "desktop": false, "serviceLink": "stopped", "error": null, "officialAppRunning": false },
        "stats": {},
        "trackers": { "connected": [], "calibrated": null },
        "logger": { "running": false, "enabled": false, "available": false },
    })
}

#[tauri::command]
fn set_settings(shared: State<Shared>, arg: Value) -> Value {
    let Some(changes) = arg.as_object() else { return json!({ "applied": false, "saved": false }) };
    let mut settings = shared.settings.lock().unwrap();
    for (k, v) in changes {
        set_path(&mut settings, k, v.clone());
    }
    json!({ "applied": false, "saved": false, "reason": "no-headset" })
}

#[tauri::command]
fn check_update(arg: Value) -> Value {
    let _ = arg;
    json!({ "available": false, "current": env!("CARGO_PKG_VERSION") })
}

#[tauri::command]
fn run_checks(arg: Value) -> Value {
    let _ = arg;
    json!([])
}

#[tauri::command]
fn open_external(arg: Value) -> Value {
    let repo = "https://github.com/ImRyuma/NewLink";
    let target = arg.as_str().unwrap_or("");
    let url = if target == "issues" { format!("{}/issues", repo) } else { target.to_string() };
    if !url.starts_with("https://github.com/") {
        return json!({ "opened": false });   // only GitHub links, as in main.js
    }
    let opened = std::process::Command::new("rundll32").args(["url.dll,FileProtocolHandler", &url]).spawn().is_ok();
    json!({ "opened": opened })
}

/// Actions that need the PICO service: not wired in this step.
#[tauri::command]
fn not_yet(arg: Value) -> Value {
    let _ = arg;
    json!({ "ok": false, "reason": "prototype" })
}

fn main() {
    tauri::Builder::default()
        .manage(Shared { settings: Mutex::new(load_settings()) })
        .invoke_handler(tauri::generate_handler![get_state, set_settings, check_update, run_checks, open_external, not_yet])
        .run(tauri::generate_context!())
        .expect("NewLink shell failed to start");
}

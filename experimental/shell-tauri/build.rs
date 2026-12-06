//! Stages the interface for Tauri: the files NewLink's UI loads, at the same relative paths as in the repository
//! (`app/ui/`, `src/...`, `locales/`, `assets/`), so `index.html` works unchanged. Two changes to the copy only:
//! the Tauri bridge script goes in before `demo-bridge.js`, and the page's CSP allows Tauri's IPC endpoint.

use std::fs;
use std::path::Path;

fn copy(root: &Path, out: &Path, rel: &str) {
    let src = root.join(rel);
    let dst = out.join(rel);
    fs::create_dir_all(dst.parent().unwrap()).unwrap();
    fs::copy(&src, &dst).unwrap_or_else(|e| panic!("copy {}: {}", src.display(), e));
    println!("cargo:rerun-if-changed={}", src.display());
}

fn main() {
    let here = Path::new(env!("CARGO_MANIFEST_DIR"));
    let root = here.join("..").join("..");
    let out = here.join("ui-dist");
    let _ = fs::remove_dir_all(&out);

    for rel in ["app/ui/app.css", "app/ui/app.js", "app/ui/demo-bridge.js", "src/device/models.js", "src/update/update.js",
                "assets/logo.svg", "assets/logo-small.svg"] {
        copy(&root, &out, rel);
    }
    for entry in fs::read_dir(root.join("locales")).unwrap() {
        let name = entry.unwrap().file_name().into_string().unwrap();
        if name.ends_with(".json") {
            copy(&root, &out, &format!("locales/{}", name));
        }
    }

    let index = root.join("app/ui/index.html");
    println!("cargo:rerun-if-changed={}", index.display());
    let html = fs::read_to_string(&index).unwrap();
    let csp = "default-src 'self'; style-src 'self'; script-src 'self'; img-src 'self' data:";
    assert!(html.contains(csp), "index.html CSP changed: update build.rs");
    let html = html
        .replace(csp, &format!("{}; connect-src 'self' ipc: http://ipc.localhost", csp))
        .replace("<script src=\"demo-bridge.js\"></script>", "<script src=\"tauri-bridge.js\"></script>\n  <script src=\"demo-bridge.js\"></script>");
    fs::write(out.join("app/ui/index.html"), html).unwrap();

    let bridge = here.join("ui/tauri-bridge.js");
    println!("cargo:rerun-if-changed={}", bridge.display());
    fs::copy(&bridge, out.join("app/ui/tauri-bridge.js")).unwrap();

    tauri_build::build();
}

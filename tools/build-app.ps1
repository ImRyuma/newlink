# Builds NewLink into build\NewLink from an official Electron runtime (no npm needed).
#   -ElectronZip  path to electron-vX.Y.Z-win32-x64.zip from https://github.com/electron/electron/releases
#   -Sha256       expected SHA-256 of that zip (from the release's SHASUMS256.txt); the build stops if it differs
#   -VrplZip      VR Performance Logger portable zip to bundle; default: the release pinned in tools\vrpl.json,
#                 downloaded from its GitHub release into build\cache. Its SHA-256 must match the pin.
#   -VrplDir      development only: bundle a VRPL checkout instead (built with its build.ps1, not checked against the pin)
param([Parameter(Mandatory)] [string]$ElectronZip, [Parameter(Mandatory)] [string]$Sha256, [string]$VrplZip, [string]$VrplDir)
$ErrorActionPreference = "Stop"
$repo = Split-Path $PSScriptRoot -Parent
$out = Join-Path $repo "build\NewLink"

$hash = (Get-FileHash $ElectronZip -Algorithm SHA256).Hash
if ($hash -ne $Sha256.ToUpper()) { throw "Electron zip SHA-256 mismatch: $hash" }

if (Test-Path $out) { Remove-Item $out -Recurse -Force }
New-Item -ItemType Directory -Force $out | Out-Null
Expand-Archive $ElectronZip -DestinationPath $out
Rename-Item (Join-Path $out "electron.exe") "NewLink.exe"
# Its own name, version and icon instead of Electron's (Task Manager shows the description).
& (Join-Path $PSScriptRoot "exe-info.ps1") -Exe (Join-Path $out "NewLink.exe") -Description "NewLink"
Remove-Item (Join-Path $out "resources\default_app.asar") -ErrorAction SilentlyContinue

# The app keeps the repository layout under resources\app (the interface loads ../../locales, ../../src).
$app = Join-Path $out "resources\app"
New-Item -ItemType Directory -Force $app | Out-Null
Copy-Item (Join-Path $repo "app\electron\package.json") $app
foreach ($p in "app\app.json", "app\electron\main.js", "app\electron\preload.js", "presets.json") {
    $dest = Join-Path $app $p
    New-Item -ItemType Directory -Force (Split-Path $dest) | Out-Null
    Copy-Item (Join-Path $repo $p) $dest
}
foreach ($d in "app\ui", "src", "locales", "assets") { Copy-Item (Join-Path $repo $d) (Join-Path $app $d) -Recurse }
# VR Performance Logger (its own repository, ImRyuma/VRPL), next to NewLink.exe (logger\): the release pinned in
# tools\vrpl.json, so a standalone install and NewLink run the same program. Its config.ini records NewLink sessions,
# lets NewLink start and stop it (no window, no start-at-logon option) and does not try adb over Wi-Fi.
$lg = Join-Path $out "logger"
New-Item -ItemType Directory -Force $lg | Out-Null
if ($VrplDir) {
    Write-Warning "bundling the VRPL checkout $VrplDir, not the release pinned in tools\vrpl.json"
    & (Join-Path $VrplDir "build.ps1") | Out-Null
    Copy-Item (Join-Path $VrplDir "bin\VRPerformanceLogger.exe") $lg
    foreach ($f in "config.ini", "README.md") { Copy-Item (Join-Path $VrplDir $f) $lg }
    foreach ($d in "viewer", "locales") { Copy-Item (Join-Path $VrplDir $d) (Join-Path $lg $d) -Recurse }
} else {
    $pin = Get-Content (Join-Path $PSScriptRoot "vrpl.json") -Raw | ConvertFrom-Json
    if (-not $VrplZip) {
        $cache = Join-Path $repo "build\cache"
        $VrplZip = Join-Path $cache $pin.asset
        if (-not (Test-Path $VrplZip)) {
            New-Item -ItemType Directory -Force $cache | Out-Null
            $url = "https://github.com/$($pin.repo)/releases/download/v$($pin.version)/$($pin.asset)"
            [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
            try { Invoke-WebRequest $url -OutFile $VrplZip -UseBasicParsing }
            catch { Remove-Item $VrplZip -ErrorAction SilentlyContinue; throw "VRPL $($pin.version) download failed ($url): $_. Pass -VrplZip to use a local copy." }
        }
    }
    $vh = (Get-FileHash $VrplZip -Algorithm SHA256).Hash
    if ($vh -ne $pin.sha256.ToUpper()) { throw "VRPL zip SHA-256 mismatch: $vh (tools\vrpl.json expects $($pin.sha256))" }
    Expand-Archive $VrplZip -DestinationPath $lg
    Remove-Item (Join-Path $lg "install.ps1") -ErrorAction SilentlyContinue
}
# -Encoding UTF8 on reads: Windows PowerShell 5.1 otherwise reads files as ANSI and garbles non-ASCII text.
$ini = Join-Path $lg "config.ini"
$text = Get-Content $ini -Raw -Encoding UTF8
foreach ($kv in @(@("streamer", "newlink"), @("adb_wifi", "false"), @("managed_by", "NewLink"))) {
    $line = $kv[0] + " = " + $kv[1]
    if ($text -match ("(?m)^" + $kv[0] + "\s*=")) { $text = $text -replace ("(?m)^" + $kv[0] + "\s*=.*$"), $line }
    else { $text = $text.TrimEnd() + "`r`n`r`n# Set by NewLink's build.`r`n" + $line + "`r`n" }
}
Set-Content $ini $text -Encoding utf8 -NoNewline
# NewLink's SteamVR driver, built by stream\build.ps1 -Targets driver (the app installs it in SteamVR).
$engine = Join-Path $repo "build\stream\newlink"
if (Test-Path (Join-Path $engine "bin\win64\driver_newlink.dll")) {
    New-Item -ItemType Directory -Force (Join-Path $app "steamvr") | Out-Null
    Copy-Item $engine (Join-Path $app "steamvr\newlink") -Recurse
} else { throw "SteamVR driver not built: run stream\build.ps1 -Targets driver first" }
# Desktop mode of the NewLink headset app, built by stream\build.ps1 -Targets newlink_desktop (optional).
$desktopExe = Join-Path $repo "build\stream\newlink_desktop.exe"
if (Test-Path $desktopExe) {
    New-Item -ItemType Directory -Force (Join-Path $app "desktop") | Out-Null
    Copy-Item $desktopExe (Join-Path $app "desktop") -Force
} else { Write-Warning "desktop streamer not built: run stream\build.ps1 -Targets newlink_desktop first" }
# PC-to-PC receiver (stream/receiver), with the Khronos OpenXR loader it needs, built by stream\build.ps1 -Targets
# newlink_receiver (optional). Run on the PC that has the headset, not started by the app yet.
$receiverExe = Join-Path $repo "build\stream\newlink_receiver.exe"
if (Test-Path $receiverExe) {
    $rdir = Join-Path $app "receiver"
    New-Item -ItemType Directory -Force $rdir | Out-Null
    foreach ($f in @("newlink_receiver.exe", "openxr_loader.dll", "openxr_loader.LICENSE.txt")) {
        Copy-Item (Join-Path $repo "build\stream\$f") $rdir -Force
    }
} else { Write-Warning "PC receiver not built: run stream\build.ps1 -Targets newlink_receiver first" }
# Performance analysis of the PC (Settings > Performance), built by stream\build.ps1 -Targets newlink_analyzer.
$analyzerExe = Join-Path $repo "build\stream\newlink_analyzer.exe"
if (Test-Path $analyzerExe) {
    New-Item -ItemType Directory -Force (Join-Path $app "analyzer") | Out-Null
    Copy-Item $analyzerExe (Join-Path $app "analyzer") -Force
} else { throw "performance analyzer not built: run stream\build.ps1 -Targets newlink_analyzer first" }
# NewLink's VRCFaceTracking module, built by vrcft\build.ps1 (optional: Settings > Tracking offers it when present).
$vrcftModule = Get-ChildItem (Join-Path $repo "build\vrcft") -Directory -ErrorAction SilentlyContinue | Select-Object -First 1
if ($vrcftModule -and (Test-Path (Join-Path $vrcftModule.FullName "NewLinkVRCFT.dll"))) {
    New-Item -ItemType Directory -Force (Join-Path $app "vrcft") | Out-Null
    Copy-Item $vrcftModule.FullName (Join-Path $app "vrcft\$($vrcftModule.Name)") -Recurse
} else { Write-Warning "VRCFaceTracking module not built: run vrcft\build.ps1 first" }
Remove-Item (Join-Path $app "app\ui\demo-bridge.js")   # the real app provides window.newlink
(Get-Content (Join-Path $app "app\ui\index.html") -Raw -Encoding UTF8) -replace '\s*<script src="demo-bridge.js"></script>', '' |
    Set-Content (Join-Path $app "app\ui\index.html") -Encoding utf8 -NoNewline
Write-Host "built $out\NewLink.exe"

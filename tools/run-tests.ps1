# Runs the JavaScript tests. Uses Node.js when installed; otherwise the Node runtime built into NewLink's own build
# (build\NewLink\NewLink.exe from tools\build-app.ps1, run with ELECTRON_RUN_AS_NODE: no window, without elevation).
$root = Split-Path $PSScriptRoot -Parent
$runner = Join-Path $root "tests\run.js"
$node = Get-Command node -ErrorAction SilentlyContinue
if ($node) {
    & $node.Source $runner
} else {
    $electron = Join-Path $root "build\NewLink\NewLink.exe"
    if (-not (Test-Path $electron)) { throw "neither Node.js nor a NewLink build (tools\build-app.ps1) is there" }
    $env:ELECTRON_RUN_AS_NODE = "1"
    $env:__COMPAT_LAYER = "RunAsInvoker"
    & $electron $runner
}
exit $LASTEXITCODE

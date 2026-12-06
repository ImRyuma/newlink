# Prints the NewLink headset app's log, filtered, for development (users never need adb).
#   powershell -File tools/headset-log.ps1                 # NewLink lines only (adb logcat -s NewLink)
#   powershell -File tools/headset-log.ps1 -Setup          # only the OpenXR setup: runtime, extensions, bindings
#   powershell -File tools/headset-log.ps1 -Errors         # only warnings and errors
#   powershell -File tools/headset-log.ps1 -Follow         # keep printing new lines
# -Device picks the adb device (default: the only one connected); -Lines limits the output (default 200).
# -AdbHost uses the adb server of another PC (adb -H <host> -P 5037), for a headset plugged into that PC.
param(
  [string]$Device = "",
  [string]$AdbHost = "",
  [switch]$Setup,
  [switch]$Errors,
  [switch]$Follow,
  [int]$Lines = 200
)

$adb = (Get-Command adb -ErrorAction SilentlyContinue).Source
if (-not $adb) { $adb = "C:\Program Files\platform-tools\adb.exe" }
if (-not (Test-Path $adb)) { throw "adb not found: install the Android platform tools" }

$adbArgs = @()
if ($AdbHost) { $adbArgs += @("-H", $AdbHost, "-P", "5037") }
if ($Device) { $adbArgs += @("-s", $Device) }
$state = & $adb @adbArgs get-state 2>$null
if ($state -ne "device") { throw "no headset reachable over adb$(if ($Device) { " at $Device" }): connect it first (adb connect <ip>:5555)" }
$filter = if ($Errors) { "NewLink:W" } else { "NewLink:I" }
$adbArgs += @("logcat", "-v", "time")
if (-not $Follow) { $adbArgs += "-d" }
$adbArgs += @("-s", $filter)

$setupPattern = "runtime:|OpenXR extensions|API class|layer settings|eye gaze|capabilities|bindings for|base space|recommended size|tracking: .*available|failed"
if ($Follow) {
  if ($Setup) { & $adb @adbArgs | Select-String -Pattern $setupPattern }
  else { & $adb @adbArgs }
} else {
  $out = & $adb @adbArgs
  if ($Setup) { $out = $out | Select-String -Pattern $setupPattern | ForEach-Object { $_.Line } }
  $out | Select-Object -Last $Lines
}

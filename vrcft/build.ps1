# Builds NewLink's VRCFaceTracking module (vrcft\NewLinkModule.cs) into build\vrcft\<module id>\:
# NewLinkVRCFT.dll and module.json, the layout VRCFaceTracking expects in %APPDATA%\VRCFaceTracking\CustomLibs.
#   -Install  also copies it there (close VRCFaceTracking first; it loads modules at start).
# Needs VRCFaceTracking (Steam) for its SDK assemblies, which are referenced, never copied, and a .NET SDK for the C#
# compiler with the .NET runtime VRCFaceTracking runs on.
param([switch]$Install)
$ErrorActionPreference = "Stop"
$repo = Split-Path $PSScriptRoot -Parent
$moduleId = "0516bf5e-d33d-4b00-bb27-bbd3a9ea56ef"

# VRCFaceTracking install: in one of Steam's libraries.
$steam = (Get-ItemProperty "HKCU:\Software\Valve\Steam" -ErrorAction SilentlyContinue).SteamPath
$libraries = @()
if ($steam) {
    $libraries += $steam
    $vdf = Join-Path $steam "steamapps\libraryfolders.vdf"
    if (Test-Path $vdf) {
        $libraries += [regex]::Matches((Get-Content $vdf -Raw -Encoding UTF8), '"path"\s+"([^"]+)"') | ForEach-Object { $_.Groups[1].Value -replace '\\\\', '\' }
    }
}
$vrcft = $libraries | ForEach-Object { Join-Path $_ "steamapps\common\VRCFaceTracking" } |
    Where-Object { Test-Path (Join-Path $_ "VRCFaceTracking.SDK.dll") } | Select-Object -First 1
if (-not $vrcft) { throw "VRCFaceTracking not found in Steam's libraries" }

# Runtime it targets (runtimeconfig "tfm"), and the matching shared framework for reference assemblies.
$tfm = (Get-Content (Join-Path $vrcft "VRCFaceTracking.runtimeconfig.json") -Raw | ConvertFrom-Json).runtimeOptions.tfm
$major = [int]($tfm -replace '^net(\d+)\..*$', '$1')
$dotnet = Join-Path $env:ProgramFiles "dotnet"
$runtime = Get-ChildItem (Join-Path $dotnet "shared\Microsoft.NETCore.App") -Directory |
    Where-Object { $_.Name -like "$major.*" } | Sort-Object { [version]($_.Name -replace '-.*$', '') } -Descending | Select-Object -First 1
if (-not $runtime) { throw ".NET runtime $major not found (VRCFaceTracking needs it too)" }
$csc = Get-ChildItem (Join-Path $dotnet "sdk") -Directory | Sort-Object { [version]($_.Name -replace '-.*$', '') } -Descending |
    ForEach-Object { Join-Path $_.FullName "Roslyn\bincore\csc.dll" } | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $csc) { throw "no .NET SDK found (the C# compiler comes with it)" }

$out = Join-Path $repo "build\vrcft\$moduleId"
New-Item -ItemType Directory -Force $out | Out-Null
$refs = @(Get-ChildItem $runtime.FullName -Filter *.dll | Where-Object { $_.Name -match '^(System|Microsoft|netstandard|mscorlib)' -and $_.Name -notmatch '\.Native(\.|$)' } | ForEach-Object { $_.FullName })
$refs += "VRCFaceTracking.SDK.dll", "VRCFaceTracking.Core.dll", "Microsoft.Extensions.Logging.Abstractions.dll" | ForEach-Object { Join-Path $vrcft $_ }
$rsp = Join-Path $out "csc.rsp"
$lines = @("/nologo", "/target:library", "/optimize+", "/nostdlib+", "/langversion:latest", "/nowarn:CS1701,CS1702",
    "/out:`"$(Join-Path $out 'NewLinkVRCFT.dll')`"", "/resource:`"$(Join-Path $repo 'assets\icon-128.png')`",newlink.png")
$lines += $refs | ForEach-Object { "/reference:`"$_`"" }
$lines += "`"$(Join-Path $PSScriptRoot 'NewLinkModule.cs')`""
[IO.File]::WriteAllLines($rsp, $lines)
& (Join-Path $dotnet "dotnet.exe") $csc /noconfig "@$rsp"
if ($LASTEXITCODE -ne 0) { throw "module build failed" }
Remove-Item $rsp

$version = (Get-Content (Join-Path $repo "app\app.json") -Raw | ConvertFrom-Json).version
$meta = [ordered]@{
    ModuleId = $moduleId; Version = $version; IsLocal = $true; LastUpdated = (Get-Date).ToUniversalTime().ToString("o")
    AuthorName = "NewLink"; ModuleName = "NewLink (PICO)"
    ModuleDescription = "Face and eye tracking from PICO headsets streamed with NewLink."
    UsageInstructions = "In NewLink, Settings > Tracking: choose a face tracking mode and protocol 1 or 2, then start SteamVR."
    ModulePageUrl = "https://github.com/ImRyuma/newlink"; DllFileName = "NewLinkVRCFT.dll"
    Downloads = 0; Ratings = 0; Rating = 0.0
}
[IO.File]::WriteAllText((Join-Path $out "module.json"), ($meta | ConvertTo-Json), (New-Object Text.UTF8Encoding $false))
Write-Host "built $out"

if ($Install) {
    $dest = Join-Path $env:APPDATA "VRCFaceTracking\CustomLibs\$moduleId"
    New-Item -ItemType Directory -Force $dest | Out-Null
    Copy-Item (Join-Path $out "*") $dest -Force
    Write-Host "installed in $dest"
}

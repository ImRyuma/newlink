# Packages build\NewLink for testers: dist\NewLink-<version>-portable.zip and dist\NewLink-Setup-<version>.exe
# (Inno Setup installer, package\NewLink.iss). Run tools\build-app.ps1 first.
$ErrorActionPreference = "Stop"
$repo = Split-Path $PSScriptRoot -Parent
$build = Join-Path $repo "build\NewLink"
if (-not (Test-Path (Join-Path $build "NewLink.exe"))) { throw "build NewLink first (tools\build-app.ps1)" }
$version = (Get-Content (Join-Path $repo "app\app.json") -Raw | ConvertFrom-Json).version
$dist = Join-Path $repo "dist"
$stage = Join-Path $dist "stage"
if (Test-Path $stage) { Remove-Item $stage -Recurse -Force }
New-Item -ItemType Directory -Force $stage | Out-Null

# App folder, shared by the portable zip and the installer.
$app = Join-Path $stage "NewLink"
Copy-Item $build $app -Recurse
Copy-Item (Join-Path $repo "LICENSE") $app
# Files renamed aside because they were in use during a build (*.old-<n>) never ship.
Get-ChildItem $app -Recurse -File -Filter "*.old-*" | Remove-Item -Force

$zip = Join-Path $stage "NewLink.zip"
Compress-Archive -Path (Join-Path $app "*") -DestinationPath $zip -CompressionLevel Optimal
$portable = Join-Path $dist "NewLink-$version-portable.zip"
Copy-Item $zip $portable -Force

# Installer: Inno Setup 6, per user, no administrator rights. Set $env:ISCC to its compiler if it is not in one of the
# usual places (winget install JRSoftware.InnoSetup --scope user puts it in %LOCALAPPDATA%\Programs).
$iscc = @($env:ISCC, (Join-Path $env:LOCALAPPDATA "Programs\Inno Setup 6\ISCC.exe"),
    (Join-Path ${env:ProgramFiles(x86)} "Inno Setup 6\ISCC.exe"), (Join-Path $env:ProgramFiles "Inno Setup 6\ISCC.exe")) |
    Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $iscc) { throw "Inno Setup 6 not found: winget install JRSoftware.InnoSetup --scope user, or set ISCC" }
# Windows file versions are numbers only: 0.1.0-alpha.11 -> 0.1.0.0.
$numbers = ([regex]::Match($version, '^\d+\.\d+\.\d+')).Value + ".0"
& $iscc /Q "/DAppVersion=$version" "/DVersionNumbers=$numbers" "/DSourceDir=$app" "/DRepoDir=$repo" "/DOutputDir=$dist" (Join-Path $repo "package\NewLink.iss")
if ($LASTEXITCODE -ne 0) { throw "Inno Setup failed ($LASTEXITCODE)" }
$setup = Join-Path $dist "NewLink-Setup-$version.exe"

foreach ($f in $portable, $setup) { "{0}  {1:N0} MB" -f (Split-Path $f -Leaf), ((Get-Item $f).Length / 1MB) }

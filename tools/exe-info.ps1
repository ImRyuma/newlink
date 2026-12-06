# Gives NewLink's executables their own identity instead of Electron's: name and description (shown in Task Manager),
# version, publisher line and the NewLink icon. Needs MSVC Build Tools (rc.exe and cl.exe, as for stream/build.ps1).
#   tools\exe-info.ps1 -Exe build\NewLink\NewLink.exe -Description "NewLink"
param(
    [Parameter(Mandatory)] [string]$Exe,
    [Parameter(Mandatory)] [string]$Description
)
$ErrorActionPreference = "Stop"
$repo = Split-Path $PSScriptRoot -Parent
$app = Get-Content (Join-Path $repo "app\app.json") -Raw | ConvertFrom-Json
$obj = Join-Path $repo "build\obj\exeinfo"
New-Item -ItemType Directory -Force $obj | Out-Null

$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "MSVC x64 build tools not found" }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
$env:PATH = (Split-Path $vswhere) + ";" + $env:PATH

# Numeric version from "0.1.0-alpha.1" -> 0,1,0,0
$nums = ($app.version -split '[-+]')[0].Split('.') + @('0', '0', '0', '0') | Select-Object -First 4
$numeric = $nums -join ','
$file = Split-Path $Exe -Leaf
$icon = (Join-Path $repo "assets\newlink.ico") -replace '\\', '\\'
$rc = @"
#include <winver.h>
LANGUAGE 0x09, 0x01
1 ICON "$icon"
1 VERSIONINFO
FILEVERSION $numeric
PRODUCTVERSION $numeric
FILEFLAGSMASK 0x3fL
FILEFLAGS 0x0L
FILEOS VOS_NT_WINDOWS32
FILETYPE VFT_APP
BEGIN
  BLOCK "StringFileInfo"
  BEGIN
    BLOCK "040904b0"
    BEGIN
      VALUE "CompanyName", "NewLink project"
      VALUE "FileDescription", "$Description"
      VALUE "FileVersion", "$($app.version)"
      VALUE "InternalName", "$file"
      VALUE "LegalCopyright", "GPL-3.0-or-later. Built on Electron (MIT)."
      VALUE "OriginalFilename", "$file"
      VALUE "ProductName", "$($app.name)"
      VALUE "ProductVersion", "$($app.version)"
    END
  END
  BLOCK "VarFileInfo"
  BEGIN
    VALUE "Translation", 0x409, 1200
  END
END
"@
$base = [IO.Path]::GetFileNameWithoutExtension($file)
$rcFile = Join-Path $obj "$base.rc"; $resFile = Join-Path $obj "$base.res"
[IO.File]::WriteAllText($rcFile, $rc, (New-Object Text.UTF8Encoding $false))

$setres = Join-Path $obj "setres.exe"
$src = Join-Path $PSScriptRoot "exeinfo\setres.cpp"
$build = if (-not (Test-Path $setres) -or (Get-Item $src).LastWriteTime -gt (Get-Item $setres).LastWriteTime) {
    "&& cl /nologo /O2 /EHsc /W4 /MT /DUNICODE /D_UNICODE /Fo`"$obj\\`" `"$src`" /link /OUT:`"$setres`" >nul"
} else { "" }
cmd /c "`"$vcvars`" >nul && rc /nologo /c65001 /fo `"$resFile`" `"$rcFile`" $build"
if ($LASTEXITCODE -ne 0) { throw "resource build failed" }
& $setres $Exe $resFile
if ($LASTEXITCODE -ne 0) { throw "could not update $Exe" }

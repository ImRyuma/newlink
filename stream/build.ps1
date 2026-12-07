# Builds NewLink's streaming components into build\stream (MSVC x64: Visual Studio 2022 or its Build Tools).
param([string[]]$Targets = @("driver"))
$ErrorActionPreference = "Stop"
$Targets = $Targets | ForEach-Object { $_ -split "," } | Where-Object { $_ }
$here = $PSScriptRoot
$repo = Split-Path $here -Parent
$out = Join-Path $repo "build\stream"
$obj = Join-Path $repo "build\obj\stream"
$vswhere = "${env:ProgramFiles(x86)}\Microsoft Visual Studio\Installer\vswhere.exe"
$vs = & $vswhere -products * -latest -requires Microsoft.VisualStudio.Component.VC.Tools.x86.x64 -property installationPath
if (-not $vs) { throw "MSVC x64 build tools not found" }
$vcvars = Join-Path $vs "VC\Auxiliary\Build\vcvars64.bat"
$env:PATH = (Split-Path $vswhere) + ";" + $env:PATH
New-Item -ItemType Directory -Force $out, $obj | Out-Null
$flags = "/nologo /O2 /EHsc /std:c++17 /W4 /MT /DNDEBUG /DUNICODE /D_UNICODE /DWIN32_LEAN_AND_MEAN /DNOMINMAX /D_CRT_SECURE_NO_WARNINGS /wd4100"
foreach ($t in $Targets) {
  $extra = ""
  switch ($t) {
    "nl_test" {
      $srcs = @("tools\nl_test.cpp", "src\newlink_link.cpp", "src\encoder_mf.cpp", "src\audio.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "ws2_32.lib d3d11.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib"
    }
    "audio_probe" { $srcs = @("`"$(Join-Path $here 'tools/audio_probe.cpp')`""); $libs = "ole32.lib" }
    "hand_test" { $srcs = @("`"$(Join-Path $here 'tools/hand_test.cpp')`""); $libs = ""; $extra = "/I`"$(Join-Path $repo 'third_party/openvr')`"" }
    "audio_dsp_test" { $srcs = @("`"$(Join-Path $here 'tools/audio_dsp_test.cpp')`"", "`"$(Join-Path $here 'src/audio.cpp')`""); $libs = "ole32.lib" }
    "audio_test" { $srcs = @("`"$(Join-Path $here 'tools/audio_test.cpp')`"", "`"$(Join-Path $here 'src/audio.cpp')`""); $libs = "ole32.lib" }
    "rate_test" { $srcs = @("`"$(Join-Path $here 'tools/rate_test.cpp')`""); $libs = "" }
    "calib_test" { $srcs = @("`"$(Join-Path $here 'tools/calib_test.cpp')`""); $libs = "" }
    "auth_test" { $srcs = @("`"$(Join-Path $here 'tools/auth_test.cpp')`"", "`"$(Join-Path $here 'src/newlink_link.cpp')`""); $libs = "ws2_32.lib" }
    "warp_test" { $srcs = @("`"$(Join-Path $here 'tools/warp_test.cpp')`""); $libs = "" }
    "tcp_probe" { $srcs = @("`"$(Join-Path $here 'tools/tcp_probe.cpp')`""); $libs = "ws2_32.lib" }
    "enc_rate_test" { $srcs = @("`"$(Join-Path $here 'tools/enc_rate_test.cpp')`"", "`"$(Join-Path $here 'src/encoder_mf.cpp')`""); $libs = "d3d11.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib" }
    "newlink_analyzer" {
      $srcs = @("analyzer\analyzer.cpp", "src\encoder_mf.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "d3d11.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib advapi32.lib winmm.lib"
    }
    "d3d12_enc_test" {
      $srcs = @("tools\d3d12_enc_test.cpp", "src\encoder_mf.cpp", "src\encoder_nvenc.cpp", "src\encoder_d3d12.cpp", "src\hevc_headers.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "d3d11.lib d3d12.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib windowscodecs.lib"; $extra = "/I`"$(Join-Path $repo 'third_party/nvenc')`""
    }
    "newlink_desktop" {
      $srcs = @("desktop\desktop.cpp", "src\encoder_mf.cpp", "src\audio.cpp", "src\newlink_link.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "ws2_32.lib d3d11.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib user32.lib"
    }
    "receiver_test" {
      $srcs = @("tools\receiver_test.cpp", "receiver\net.cpp", "receiver\pairing.cpp", "receiver\decoder.cpp", "src\newlink_link.cpp", "src\encoder_mf.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "ws2_32.lib d3d11.lib dxgi.lib d3dcompiler.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib bcrypt.lib"
    }
    "newlink_receiver" {
      # The Khronos OpenXR loader (Apache 2.0), pinned: headers to build with, openxr_loader.dll shipped next to the exe.
      $oxrVersion = "1.1.65"
      $oxrSha256 = "859d7de35b7a968112db770b09ed8bddeed3cb16fd8ae070643a857676bea6fd"
      $oxr = Join-Path $repo "build\obj\openxr-windows-$oxrVersion"
      if (-not (Test-Path (Join-Path $oxr "x64\lib\openxr_loader.lib"))) {
        $zip = Join-Path $repo "build\obj\openxr_loader_windows-$oxrVersion.zip"
        if (-not (Test-Path $zip)) {
          Invoke-WebRequest "https://github.com/KhronosGroup/OpenXR-SDK-Source/releases/download/release-$oxrVersion/openxr_loader_windows-$oxrVersion.zip" -OutFile $zip -UseBasicParsing
        }
        if ((Get-FileHash $zip -Algorithm SHA256).Hash -ne $oxrSha256) { Remove-Item $zip; throw "OpenXR loader download: wrong SHA-256" }
        Add-Type -AssemblyName System.IO.Compression.FileSystem
        if (Test-Path $oxr) { Remove-Item $oxr -Recurse -Force }
        [IO.Compression.ZipFile]::ExtractToDirectory($zip, $oxr)
      }
      $srcs = @("receiver\main.cpp", "receiver\control.cpp", "receiver\net.cpp", "receiver\pairing.cpp", "receiver\decoder.cpp", "src\audio.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "ws2_32.lib d3d11.lib dxgi.lib d3dcompiler.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib bcrypt.lib shell32.lib user32.lib `"$(Join-Path $oxr 'x64\lib\openxr_loader.lib')`""
      $extra = "/I`"$(Join-Path $oxr 'include')`""
    }
    "driver" {
      $srcs = @("driver\driver.cpp", "driver\server.cpp", "src\encoder_mf.cpp", "src\encoder_nvenc.cpp", "src\encoder_d3d12.cpp", "src\hevc_headers.cpp", "src\audio.cpp", "src\newlink_link.cpp") | ForEach-Object { "`"$(Join-Path $here $_)`"" }
      $libs = "ws2_32.lib d3d11.lib d3d12.lib dxgi.lib mfplat.lib mfuuid.lib mf.lib ole32.lib oleaut32.lib advapi32.lib d3dcompiler.lib"
    }
    default { throw "unknown target $t" }
  }
  if ($t -eq "driver") {
    $drv = Join-Path $out "newlink"
    New-Item -ItemType Directory -Force (Join-Path $drv "bin\win64") | Out-Null
    $exe = Join-Path $drv "bin\win64\driver_newlink.dll"
    $inc = Join-Path $repo "third_party\openvr"
    $nvinc = Join-Path $repo "third_party\nvenc"
    $cmd = "`"$vcvars`" >nul && cl $flags /LD /I`"$inc`" /I`"$nvinc`" /Fo`"$obj/`" $($srcs -join ' ') /link /OUT:`"$exe`" /IMPLIB:`"$obj/driver.lib`" $libs"
  } else {
    $exe = Join-Path $out "$t.exe"
    $cmd = "`"$vcvars`" >nul && cl $flags $extra /Fo`"$obj/`" $($srcs -join ' ') /link /OUT:`"$exe`" $libs"
  }
  cmd /c $cmd
  if ($LASTEXITCODE -ne 0) { throw "build of $t failed" }
  if ($t -eq "newlink_receiver") {
    Copy-Item (Join-Path $oxr "x64\bin\openxr_loader.dll") $out -Force
    Copy-Item (Join-Path $oxr "share\doc\openxr\LICENSE") (Join-Path $out "openxr_loader.LICENSE.txt") -Force
  }
  if ($t -eq "driver") {
    Copy-Item (Join-Path $here "driver\driver.vrdrivermanifest") $drv -Force
    Copy-Item (Join-Path $here "driver/resources") $drv -Recurse -Force
  }
  Write-Host "built $exe"
}

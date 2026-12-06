# Builds the NewLink headset app into build\stream\headset\NewLink.apk (arm64, no Gradle).
#   needs: Android SDK (build-tools, a platform android.jar, the NDK) and a Java runtime for apksigner/keytool
#          (Android Studio's bundled one is used when JAVA_HOME is not set);
#          the Khronos OpenXR loader for Android (org.khronos.openxr:openxr_loader_for_android .aar, Apache 2.0,
#          from Maven Central), found in the Gradle cache or given with -OpenXrAar.
#   -Install  installs the APK with adb (-Device picks the adb device; -AdbHost uses another PC's adb server)
#   -Release  signs with the release key instead of the development key: NEWLINK_KEYSTORE (path), NEWLINK_KEYSTORE_PASS
#             (its password, read by apksigner from the environment, never on the command line) and NEWLINK_KEY_ALIAS
#             (default "newlink"). Stores only accept updates signed with the same key: see README.md.
param([string]$Sdk = "$env:LOCALAPPDATA\Android\Sdk", [string]$OpenXrAar = "", [switch]$Install, [string]$Device = "",
      [string]$AdbHost = "", [switch]$Release)
$ErrorActionPreference = "Stop"
Add-Type -AssemblyName System.IO.Compression.FileSystem
$here = $PSScriptRoot
$repo = Split-Path (Split-Path $here -Parent) -Parent
$out = Join-Path $repo "build\stream\headset"
$obj = Join-Path $repo "build\obj\headset"
New-Item -ItemType Directory -Force $out, $obj | Out-Null

$ndk = Get-ChildItem (Join-Path $Sdk "ndk") -Directory | Sort-Object Name | Select-Object -Last 1
$bt = Get-ChildItem (Join-Path $Sdk "build-tools") -Directory | Sort-Object Name | Select-Object -Last 1
$jar = Get-ChildItem (Join-Path $Sdk "platforms") -Directory | Sort-Object Name | Select-Object -Last 1 |
  ForEach-Object { Join-Path $_.FullName "android.jar" }
if (-not $ndk -or -not $bt -or -not (Test-Path $jar)) { throw "Android SDK incomplete in $Sdk (NDK, build-tools, platform)" }
if (-not $env:JAVA_HOME) { $env:JAVA_HOME = "$env:ProgramFiles\Android\Android Studio\jbr" }
$env:PATH = "$env:JAVA_HOME\bin;$env:PATH"

if (-not $OpenXrAar) {
  $OpenXrAar = Get-ChildItem "$env:USERPROFILE\.gradle\caches\modules-2\files-2.1\org.khronos.openxr\openxr_loader_for_android" `
    -Recurse -Filter "openxr_loader_for_android-*.aar" -ErrorAction SilentlyContinue |
    Where-Object { $_.Name -notmatch "sources" } | Sort-Object Name | Select-Object -Last 1 | ForEach-Object FullName
}
if (-not $OpenXrAar -or -not (Test-Path $OpenXrAar)) { throw "OpenXR loader .aar not found: pass -OpenXrAar" }
$xr = Join-Path $obj "openxr"
if (-not (Test-Path (Join-Path $xr "jni\arm64-v8a\libopenxr_loader.so"))) {
  if (Test-Path $xr) { Remove-Item $xr -Recurse -Force }
  [IO.Compression.ZipFile]::ExtractToDirectory($OpenXrAar, $xr)
}

# Native library
$tc = Join-Path $ndk.FullName "toolchains\llvm\prebuilt\windows-x86_64\bin"
$cxx = Join-Path $tc "clang++.exe"
$cc = Join-Path $tc "clang.exe"
$target = "--target=aarch64-linux-android29"
$glue = Join-Path $ndk.FullName "sources\android\native_app_glue"
$inc = @("-I`"$glue`"", "-I`"$(Join-Path $xr 'prefab\modules\headers\include')`"")
$cflags = @($target, "-O2", "-fPIC", "-DNDEBUG", "-Wall") + $inc
$objs = @()
& $cc @cflags -c (Join-Path $glue "android_native_app_glue.c") -o (Join-Path $obj "glue.o")
if ($LASTEXITCODE -ne 0) { throw "compile failed: native_app_glue" }
$objs += Join-Path $obj "glue.o"
foreach ($s in "main", "body_face", "window_app", "decoder", "net", "audio", "control", "pairing", "panel", "scene", "telemetry", "xr_vendor") {
  $o = Join-Path $obj "$s.o"
  & $cxx @cflags "-std=c++17" -c (Join-Path $here "src\$s.cpp") -o $o
  if ($LASTEXITCODE -ne 0) { throw "compile failed: $s.cpp" }
  $objs += $o
}
$lib = Join-Path $obj "lib\arm64-v8a"
New-Item -ItemType Directory -Force $lib | Out-Null
Copy-Item (Join-Path $xr "jni\arm64-v8a\libopenxr_loader.so") $lib -Force
& $cxx $target -shared -o (Join-Path $lib "libnewlink.so") @objs "-L$lib" -lopenxr_loader -landroid -llog -lEGL `
  -lGLESv3 -lmediandk -lnativewindow -laaudio -ljnigraphics -static-libstdc++ "-Wl,-u,ANativeActivity_onCreate" "-Wl,--no-undefined" `
  "-Wl,-z,max-page-size=16384" -s
if ($LASTEXITCODE -ne 0) { throw "link failed" }

# APK: manifest and resources (aapt2), native libraries, alignment, signature.
# Launcher icon: the NewLink logo on its square tile (assets/logo-tile.svg), compiled as @mipmap/ic_launcher.
$res = Join-Path $obj "res"
New-Item -ItemType Directory -Force (Join-Path $res "mipmap-xxxhdpi") | Out-Null
Copy-Item (Join-Path $here "../../assets/icon-tile-256.png") (Join-Path $res "mipmap-xxxhdpi/ic_launcher.png") -Force
# The logo without its tile, drawn in the panel's header (panel.cpp): @drawable/logo.
New-Item -ItemType Directory -Force (Join-Path $res "drawable-nodpi") | Out-Null
Copy-Item (Join-Path $here "../../assets/icon-256.png") (Join-Path $res "drawable-nodpi/logo.png") -Force
$resZip = Join-Path $obj "res.zip"
& (Join-Path $bt.FullName "aapt2.exe") compile --dir $res -o $resZip
if ($LASTEXITCODE -ne 0) { throw "aapt2 compile failed" }
$unsigned = Join-Path $obj "unsigned.apk"
& (Join-Path $bt.FullName "aapt2.exe") link -o $unsigned --manifest (Join-Path $here "AndroidManifest.xml") -I $jar $resZip
if ($LASTEXITCODE -ne 0) { throw "aapt2 link failed" }
# Java: only StreamActivity, an empty NativeActivity subclass naming the immersive activity (javac, then d8 to dex).
$classes = Join-Path $obj "classes"
if (Test-Path $classes) { Remove-Item $classes -Recurse -Force }
New-Item -ItemType Directory -Force $classes | Out-Null
$javaSrc = @(Get-ChildItem (Join-Path $here "java") -Recurse -Filter *.java | ForEach-Object FullName)
& javac -source 8 -target 8 -nowarn -bootclasspath $jar -d $classes @javaSrc
if ($LASTEXITCODE -ne 0) { throw "javac failed" }
$classFiles = @(Get-ChildItem $classes -Recurse -Filter *.class | ForEach-Object FullName)
& (Join-Path $bt.FullName "d8.bat") --release --min-api 29 --lib $jar --output $obj @classFiles
if ($LASTEXITCODE -ne 0) { throw "d8 failed" }
$zip = [IO.Compression.ZipFile]::Open($unsigned, "Update")
[IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, (Join-Path $obj "classes.dex"), "classes.dex") | Out-Null
foreach ($f in "libnewlink.so", "libopenxr_loader.so") {
  [IO.Compression.ZipFileExtensions]::CreateEntryFromFile($zip, (Join-Path $lib $f), "lib/arm64-v8a/$f") | Out-Null
}
$zip.Dispose()
$aligned = Join-Path $obj "aligned.apk"
& (Join-Path $bt.FullName "zipalign.exe") -f -p 4 $unsigned $aligned
if ($LASTEXITCODE -ne 0) { throw "zipalign failed" }
$apk = Join-Path $out "NewLink.apk"
if ($Release) {
  # Release key: never in the repository nor in build\; its password only in the environment.
  $ks = $env:NEWLINK_KEYSTORE
  if (-not $ks -or -not (Test-Path $ks)) { throw "-Release: set NEWLINK_KEYSTORE to the release keystore" }
  if (-not $env:NEWLINK_KEYSTORE_PASS) { throw "-Release: set NEWLINK_KEYSTORE_PASS" }
  $alias = if ($env:NEWLINK_KEY_ALIAS) { $env:NEWLINK_KEY_ALIAS } else { "newlink" }
  & (Join-Path $bt.FullName "apksigner.bat") sign --ks $ks --ks-key-alias $alias --ks-pass env:NEWLINK_KEYSTORE_PASS --out $apk $aligned
  if ($LASTEXITCODE -ne 0) { throw "apksigner failed" }
  & (Join-Path $bt.FullName "apksigner.bat") verify --print-certs $apk | Select-String "certificate DN|SHA-256" | ForEach-Object { $_.Line }
} else {
  # Development signing key, created once and kept outside the repository (build\ is ignored).
  $ks = Join-Path $obj "dev.keystore"
  if (-not (Test-Path $ks)) {
    & keytool -genkeypair -keystore $ks -storepass newlink-dev -keypass newlink-dev -alias dev -keyalg RSA -keysize 2048 `
      -validity 10000 -dname "CN=NewLink development" | Out-Null
    if ($LASTEXITCODE -ne 0) { throw "keytool failed" }
  }
  & (Join-Path $bt.FullName "apksigner.bat") sign --ks $ks --ks-pass pass:newlink-dev --out $apk $aligned
  if ($LASTEXITCODE -ne 0) { throw "apksigner failed" }
}
Write-Host "built $apk"

if ($Install) {
  $adbArgs = @()
  if ($AdbHost) { $adbArgs += @("-H", $AdbHost, "-P", "5037") }
  if ($Device) { $adbArgs += @("-s", $Device) }
  & adb @adbArgs install -r $apk
  if ($LASTEXITCODE -ne 0) { throw "adb install failed" }
}

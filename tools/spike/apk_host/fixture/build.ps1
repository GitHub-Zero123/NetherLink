$ErrorActionPreference = 'Stop'
$repo = Resolve-Path "$PSScriptRoot\..\..\..\.."
$out = Join-Path $repo '.tmp\apk-host\fixture'
New-Item -ItemType Directory -Path "$out\lib\arm64-v8a" -Force | Out-Null
$env:TEMP = $env:TMP = $out
$clang = Join-Path $env:ANDROID_NDK_HOME 'toolchains\llvm\prebuilt\windows-x86_64\bin\clang.exe'
$aapt = Join-Path $env:ANDROID_HOME 'build-tools\35.0.1\aapt2.exe'
$so = "$out\lib\arm64-v8a\libsmoke.so"
& $clang --target=aarch64-linux-android26 -shared -fPIC -O2 '-Wl,--pack-dyn-relocs=none' "$PSScriptRoot\smoke.c" -landroid -o $so
if ($LASTEXITCODE) { throw 'NDK build failed' }
& $aapt link -I "$env:ANDROID_HOME\platforms\android-35\android.jar" --manifest "$PSScriptRoot\AndroidManifest.xml" -o "$out\smoke.apk"
if ($LASTEXITCODE) { throw 'aapt2 link failed' }
$pack = "import sys,zipfile; f=zipfile.ZipFile(sys.argv[1],'a'); f.write(sys.argv[2],'lib/arm64-v8a/libsmoke.so'); f.close()"
python -B -c $pack "$out\smoke.apk" $so
if ($LASTEXITCODE) { throw 'APK packaging failed' }
Write-Output "$out\smoke.apk"

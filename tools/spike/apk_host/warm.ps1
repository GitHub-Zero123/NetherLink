# From the repository root: .\tools\spike\apk_host\warm.ps1 --at 25 --steps 7
$ErrorActionPreference = 'Stop'
$repo = Resolve-Path "$PSScriptRoot\..\..\.."
$work = Join-Path $repo '.tmp\apk-host'
$build = Join-Path $work 'rapid'
$oldTemp, $oldTmp, $oldPath = $env:TEMP, $env:TMP, $env:PYTHONPATH
try {
    New-Item -ItemType Directory -Path $work -Force | Out-Null
    $env:TEMP = $env:TMP = $work
    $env:PYTHONPATH = Join-Path $work 'deps'
    $apk = $env:NL_ENGINE_APK
    if (!$apk) { $apk = Join-Path $repo 'local\apk\dev_launcher_3.10.100.301421.apk' }
    $angle = $env:NL_ANGLE
    if (!$angle) { $angle = Join-Path $env:ANDROID_HOME 'emulator\lib64\gles_angle' }
    if ($args -contains '--dynarmic') {
        python -Bu "$PSScriptRoot\warm.py" $apk --angle $angle @args
    } elseif ($env:NL_DYNARMIC) {
        python -Bu "$PSScriptRoot\warm.py" $apk --angle $angle --dynarmic $env:NL_DYNARMIC @args
    } else {
        $dll = Join-Path $build 'Release\nl_guest_libc.dll'
        $latest = Get-ChildItem -File "$PSScriptRoot\win64" | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
        if (!(Test-Path -LiteralPath $dll) -or $latest.LastWriteTimeUtc -gt (Get-Item $dll).LastWriteTimeUtc) {
            $uc = python -B -c "import pathlib, unicorn; print(pathlib.Path(unicorn.__file__).parent)"
            if ($LASTEXITCODE) { throw 'Install requirements.txt first (see README.md)' }
            cmake -S "$PSScriptRoot\win64" -B $build -A x64 "-DUNICORN_DIR=$uc" | Out-Host
            if ($LASTEXITCODE) { throw 'CMake configure failed' }
            cmake --build $build --config Release --target nl_guest_libc | Out-Host
            if ($LASTEXITCODE) { throw 'Win64 accelerator build failed' }
        }
        python -Bu "$PSScriptRoot\warm.py" $apk --angle $angle --native-libc $dll --fast @args
    }
    if ($LASTEXITCODE) { throw "Warm test failed ($LASTEXITCODE)" }
} finally {
    $env:TEMP, $env:TMP, $env:PYTHONPATH = $oldTemp, $oldTmp, $oldPath
}

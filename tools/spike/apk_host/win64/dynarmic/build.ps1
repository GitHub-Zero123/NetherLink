# Run from an x64 MSVC developer shell with Ninja, Git, curl and tar.
$ErrorActionPreference = 'Stop'
$repo = Resolve-Path "$PSScriptRoot\..\..\..\..\.."
$work = Join-Path $repo '.tmp\apk-host\dyn-check'
$source = Join-Path $work 'dyn'
$revision = '91b91175be4ea35733da9e40329fad3adef7dfcc'
$oldTemp, $oldTmp = $env:TEMP, $env:TMP
try {
    New-Item -ItemType Directory -Path $work -Force | Out-Null
    $env:TEMP = $env:TMP = $work
    if ($env:VSCMD_ARG_TGT_ARCH -ne 'x64') {
        throw 'Use an x64 Native Tools developer shell.'
    }

    if (!(Test-Path -LiteralPath $source)) {
        git init -q $source
        if ($LASTEXITCODE) { throw 'git init failed' }
        git -C $source fetch --depth 1 https://github.com/h-sumiya/dynarmic.git $revision
        if ($LASTEXITCODE) { throw 'Dynarmic fetch failed' }
        git -C $source checkout -q --detach FETCH_HEAD
        if ($LASTEXITCODE) { throw 'Dynarmic checkout failed' }
    }
    if ((git -C $source rev-parse HEAD) -ne $revision -or (git -C $source status --porcelain)) {
        throw "Expected a clean Dynarmic $revision in $source; not overwriting local changes"
    }
    # No A32 assembler, non-x64 emitters or test dependencies.
    git -C $source submodule update --init --depth 1 --jobs 6 -- externals/fmt externals/mcl externals/robin-map externals/xbyak externals/zycore externals/zydis | Out-Host
    if ($LASTEXITCODE) { throw 'Dynarmic dependencies unavailable' }

    $boost = Join-Path $work 'boost.zip'
    if (!(Test-Path -LiteralPath $boost)) {
        curl.exe -fsSL 'https://api.nuget.org/v3-flatcontainer/boost/1.87.0/boost.1.87.0.nupkg' -o $boost
        if ($LASTEXITCODE) { throw 'Boost download failed' }
    }
    if ((Get-FileHash -LiteralPath $boost -Algorithm SHA256).Hash -ne 'B1AC363EAB8223E8331E6BACB0D6BFAA40FA81A3D4A77878FD69DB9608112D78') {
        throw 'Unexpected Boost archive'
    }
    if (!(Test-Path -LiteralPath "$work\lib\native\include\boost\version.hpp")) {
        tar.exe -C $work -xf $boost lib/native/include
        if ($LASTEXITCODE) { throw 'Boost extraction failed' }
    }
    cmake -S $PSScriptRoot -B "$work\host" -G Ninja "-DDYNARMIC_DIR=$source" `
        "-DBoost_INCLUDE_DIR=$work/lib/native/include" -DCMAKE_BUILD_TYPE=Release -DCMAKE_EXPORT_COMPILE_COMMANDS=ON | Out-Host
    if ($LASTEXITCODE) { throw 'CMake configure failed' }
    cmake --build "$work\host" --target nl_apk_host nl_apk_host_tests nl_cpu_tests --parallel 8 | Out-Host
    if ($LASTEXITCODE) { throw 'Win64 Dynarmic build failed' }
    ctest --test-dir "$work\host" --output-on-failure -R '^apk_(files|cpu)$' | Out-Host
    if ($LASTEXITCODE) { throw 'Native APK host tests failed' }
    Write-Output "$work\host\nl_guest_dynarmic.dll"
} finally {
    $env:TEMP, $env:TMP = $oldTemp, $oldTmp
}

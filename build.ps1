$ErrorActionPreference = "Stop"
$clang = "C:\Program Files\Windhawk\Compiler\bin\clang++.exe"
$src = Join-Path $PSScriptRoot "MediaWidget.cpp"
$exe = Join-Path $PSScriptRoot "MediaWidget.exe"

& $clang `
    -std=c++23 -target x86_64-w64-mingw32 -O2 -s -Wall -Wextra `
    -DUNICODE -D_UNICODE -DWINVER=0x0A00 -D_WIN32_WINNT=0x0A00 -D_WIN32_IE=0x0A00 -DNTDDI_VERSION=0x0A000008 `
    -mwindows -municode -fuse-ld=lld -static-libstdc++ -static-libgcc `
    $src -o $exe `
    -ld2d1 -lwindowscodecs -lshlwapi -lshell32 -lole32 -loleaut32 -lruntimeobject -luser32 -lgdi32 -ladvapi32 -lkernel32 -luuid
if ($LASTEXITCODE -ne 0) { exit $LASTEXITCODE }

Write-Host "Built: $exe"

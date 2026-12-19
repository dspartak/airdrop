$ErrorActionPreference = "Stop"

$cxx = Get-Command "x86_64-w64-mingw32-clang++.exe" -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source
if (-not $cxx) {
    $cxx = Get-ChildItem "$env:LOCALAPPDATA\Microsoft\WinGet\Packages\MartinStorsjo.LLVM-MinGW.UCRT*" -Recurse -Filter "x86_64-w64-mingw32-clang++.exe" -ErrorAction SilentlyContinue |
        Select-Object -First 1 -ExpandProperty FullName
}

if (-not $cxx) {
    throw "x86_64-w64-mingw32-clang++.exe not found. Install via: winget install MartinStorsjo.LLVM-MinGW.UCRT"
}

& $cxx -std=c++20 -O2 -s -static -municode -mwindows "$PSScriptRoot\airdrop.cpp" -o "$PSScriptRoot\AirDrop.exe" -lws2_32 -luser32 -lshell32 -lcomdlg32
Write-Host "Built successfully: $PSScriptRoot\AirDrop.exe" -ForegroundColor Green

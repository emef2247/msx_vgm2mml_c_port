# setup.ps1 - prepare the build environment and build the C port
# on native Windows.
#
# Usage (PowerShell, from this directory):
#   .\setup.ps1             install prerequisites, build the Windows binary
#   .\setup.ps1 -NoBuild    install prerequisites only
#
# Or double-click setup.bat, which calls this script.
#
# Prerequisites are installed with winget when missing:
#   CMake  (Kitware.CMake)
#   MinGW  (BrechtSanders.WinLibs.POSIX.UCRT - gcc, mingw32-make and
#           libiconv in one package)
# The build itself is CMake with the "windows" preset in
# CMakePresets.json; this script only installs tools and invokes it.
# An MSVC build is not supported: the sources assume a GNU-style C99
# toolchain and iconv, which the MinGW route provides.

param([switch]$NoBuild)

$ErrorActionPreference = "Stop"
Set-Location $PSScriptRoot

function Refresh-Path {
    $machine = [Environment]::GetEnvironmentVariable("Path", "Machine")
    $user = [Environment]::GetEnvironmentVariable("Path", "User")
    $env:Path = "$machine;$user"
}

function Install-WithWinget($id, $label) {
    if (-not (Get-Command winget -ErrorAction SilentlyContinue)) {
        throw "winget not found. Install $label manually, or install winget (App Installer) first."
    }
    Write-Host "Installing $label via winget ($id)..."
    winget install --id $id --exact --accept-package-agreements --accept-source-agreements
    Refresh-Path
}

if (-not (Get-Command cmake -ErrorAction SilentlyContinue)) {
    Install-WithWinget "Kitware.CMake" "CMake"
}
if (-not (Get-Command gcc -ErrorAction SilentlyContinue)) {
    Install-WithWinget "BrechtSanders.WinLibs.POSIX.UCRT" "MinGW (WinLibs)"
}
if (-not (Get-Command mingw32-make -ErrorAction SilentlyContinue)) {
    # WinLibs ships mingw32-make; if gcc came from another MinGW
    # distribution without it, ask for MSYS2's make instead of guessing.
    throw "mingw32-make not found in PATH. The WinLibs package installed above provides it; open a new PowerShell window and re-run, or add your MinGW bin directory to PATH."
}

Write-Host "cmake: $((Get-Command cmake).Source)"
Write-Host "gcc:   $((Get-Command gcc).Source)"

if ($NoBuild) {
    Write-Host "Environment ready. Build with: cmake --preset windows; cmake --build --preset windows"
    exit 0
}

cmake --preset windows
if ($LASTEXITCODE -ne 0) { throw "cmake configure failed" }
cmake --build --preset windows
if ($LASTEXITCODE -ne 0) { throw "cmake build failed" }
Write-Host "Built: .\msx_vgm2mml.exe"

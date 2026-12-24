#!/usr/bin/env bash
# setup.sh - prepare the build environment and build the C port.
#
# Usage:
#   ./setup.sh              install prerequisites, build the Linux binary
#   ./setup.sh --windows    also build the Windows binary (MinGW cross)
#   ./setup.sh --no-build   install prerequisites only
#
# Targets Debian/Ubuntu (including WSL). On other distributions the
# script stops after listing the packages to install by hand.
# The build itself is CMake with the presets in CMakePresets.json;
# this script only installs tools and invokes those presets.

set -euo pipefail
cd "$(dirname "$0")"

BUILD_LINUX=1
BUILD_WINDOWS=0
DO_BUILD=1
for arg in "$@"; do
  case "$arg" in
    --windows) BUILD_WINDOWS=1 ;;
    --no-build) DO_BUILD=0 ;;
    *) echo "unknown option: $arg" >&2; exit 2 ;;
  esac
done

PKGS=(build-essential cmake)
if [ "$BUILD_WINDOWS" -eq 1 ]; then
  # win-iconv supplies the iconv.h the Windows build of merge.c uses.
  PKGS+=(gcc-mingw-w64-x86-64 win-iconv-mingw-w64-dev)
fi

missing=0
for tool in gcc cmake make; do
  command -v "$tool" >/dev/null 2>&1 || missing=1
done
if [ "$BUILD_WINDOWS" -eq 1 ]; then
  command -v x86_64-w64-mingw32-gcc >/dev/null 2>&1 || missing=1
  [ -f /usr/x86_64-w64-mingw32/include/iconv.h ] || \
  [ -f /usr/share/mingw-w64/include/iconv.h ] || missing=1
fi

if [ "$missing" -eq 1 ]; then
  if command -v apt-get >/dev/null 2>&1; then
    SUDO=""
    if [ "$(id -u)" -ne 0 ]; then SUDO="sudo"; fi
    echo "Installing: ${PKGS[*]}"
    $SUDO apt-get update
    $SUDO apt-get install -y "${PKGS[@]}"
  else
    echo "Please install these packages with your package manager:" >&2
    echo "  ${PKGS[*]}" >&2
    exit 1
  fi
else
  echo "Prerequisites already present: ${PKGS[*]}"
fi

if [ "$DO_BUILD" -eq 0 ]; then
  echo "Environment ready. Build with: cmake --preset linux && cmake --build --preset linux"
  exit 0
fi

if [ "$BUILD_LINUX" -eq 1 ]; then
  cmake --preset linux
  cmake --build --preset linux
  echo "Built: ./msx_vgm2mml"
fi
if [ "$BUILD_WINDOWS" -eq 1 ]; then
  cmake --preset windows-cross
  cmake --build --preset windows-cross
  echo "Built: ./msx_vgm2mml.exe"
fi

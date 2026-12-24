#!/bin/sh
# Write a BUILD_INFO.txt describing how a built msx_vgm2mml binary
# was produced: toolchain and package versions, the iconv archive
# the Windows build linked, and the binary's runtime dependencies.
# The release workflow (.github/workflows/release.yml) runs this
# before packaging; the generated file ships inside both release
# archives (see THIRD_PARTY_NOTICES.md, "Distribution checklist").
#
# Usage: scripts/write_build_info.sh <binary> <output-file> [iconv-archive]
set -eu

bin=$1
out=$2
iconv_archive=${3:-}

case "$bin" in
  *.exe) cross=1 ;;
  *)     cross=0 ;;
esac

{
  echo "msx_vgm2mml build information"
  echo "binary: $(basename "$bin")"
  echo "built (UTC): $(date -u '+%Y-%m-%dT%H:%M:%SZ')"
  if [ "$cross" = 1 ]; then
    echo "compiler: $(x86_64-w64-mingw32-gcc --version | head -n 1)"
  else
    echo "compiler: $(gcc --version | head -n 1)"
  fi
  echo "cmake: $(cmake --version | head -n 1)"
  if command -v dpkg-query >/dev/null 2>&1; then
    echo "packages:"
    for pkg in win-iconv-mingw-w64-dev gcc-mingw-w64-x86-64 \
               mingw-w64-x86-64-dev mingw-w64-common \
               build-essential cmake libc6; do
      ver=$(dpkg-query -W -f='${Version}' "$pkg" 2>/dev/null || true)
      if [ -n "$ver" ]; then
        echo "  $pkg $ver"
      fi
    done
  fi
  if [ "$cross" = 1 ]; then
    echo "iconv archive: ${iconv_archive:-not recorded}"
    echo "DLL dependencies:"
    x86_64-w64-mingw32-objdump -p "$bin" | grep "DLL Name" | \
      sed 's/^[[:space:]]*/  /'
  else
    echo "runtime dependencies (ldd):"
    ldd "$bin" | sed 's/^[[:space:]]*/  /'
  fi
} > "$out"

echo "wrote $out"

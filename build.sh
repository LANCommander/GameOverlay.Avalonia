#!/usr/bin/env bash
# Builds the Linux native payload (CMake) and the portable managed library
# (dotnet). The Linux counterpart of build.ps1. Windows-only sample games and
# the net10.0-windows TFM are not built here.
#
# Two native trees, mirroring build/ + build-x86/ on Windows:
#   build-linux/      x86-64 payload + Vulkan layer (always)
#   build-linux-x86/  i686 payload + Vulkan layer, for 32-bit games (Proton runs
#                     most 32-bit Windows games as 32-bit Linux processes).
#                     Needs a multilib toolchain (Fedora: glibc-devel.i686
#                     libstdc++-devel.i686 libatomic.i686 libX11-devel.i686
#                     libglvnd-devel.i686); skipped with a warning without one.
set -euo pipefail

repo="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
config="${1:-Debug}"
build_dir="$repo/build-linux"
build_dir_x86="$repo/build-linux-x86"

echo "==> configuring CMake (Linux x86-64, $config)"
cmake -S "$repo" -B "$build_dir" -DCMAKE_BUILD_TYPE="$config"

echo "==> building native payload (x86-64)"
cmake --build "$build_dir" -j"$(nproc)"

x86_built=false
echo "==> building native payload (i686)"
if echo 'int main(){return 0;}' | g++ -m32 -x c++ - -o /dev/null -lX11 2>/dev/null; then
  cmake -S "$repo" -B "$build_dir_x86" -DCMAKE_BUILD_TYPE="$config" \
    -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32 \
    -DCMAKE_SHARED_LINKER_FLAGS=-m32 -DCMAKE_EXE_LINKER_FLAGS=-m32
  cmake --build "$build_dir_x86" -j"$(nproc)"
  x86_built=true
else
  echo "warning: no 32-bit (-m32) toolchain/X11 found; skipping the i686 payload." >&2
  echo "         32-bit games will run without the overlay." >&2
fi

echo "==> building managed library (net10.0)"
# EnableWindowsTargeting: restore still evaluates the project's Windows TFM.
dotnet build "$repo/src/GameOverlay.Avalonia/GameOverlay.Avalonia.csproj" -c "$config" -f net10.0 \
  -p:EnableWindowsTargeting=true --nologo

echo ""
echo "Build complete:"
echo "  payload : $build_dir/bin/GameOverlay.Native.so"
if $x86_built; then
  echo "  payload : $build_dir_x86/bin/GameOverlay.Native.so (i686)"
fi
echo "  library : src/GameOverlay.Avalonia (net10.0)"

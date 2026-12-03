#!/bin/bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

VCPKG_TOOLCHAIN="${VCPKG_ROOT:-$HOME/develop/vcpkg}/scripts/buildsystems/vcpkg.cmake"

VST2_ARGS=(-DRPS_ENABLE_VST2=OFF)
if [ -n "${RPS_VST2_SDK_PATH:-}" ]; then
    VST2_ARGS=(-DRPS_ENABLE_VST2=ON "-DRPS_VST2_SDK_PATH=$RPS_VST2_SDK_PATH")
fi

echo "==========================================="
echo " Building x86_64 (Rosetta) Binaries..."
echo "==========================================="
rm -rf build_x86_64
cmake -S "$REPO_ROOT" -B build_x86_64 -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_TOOLCHAIN" \
    -DVCPKG_TARGET_TRIPLET=x64-osx-release \
    -DCMAKE_OSX_ARCHITECTURES=x86_64 \
    "${VST2_ARGS[@]}"
cmake --build build_x86_64 --target rps-pluginscanner rps-pluginhost

echo "==========================================="
echo " Building arm64 (Native) Binaries..."
echo "==========================================="
rm -rf build
cmake -S "$REPO_ROOT" -B build -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG_TOOLCHAIN" \
    -DVCPKG_TARGET_TRIPLET=arm64-osx-release \
    -DCMAKE_OSX_ARCHITECTURES=arm64 \
    "${VST2_ARGS[@]}"
cmake --build build

echo "==========================================="
echo " Bundling Binaries..."
echo "==========================================="
while IFS= read -r f; do
    cp build_x86_64/apps/rps-pluginscanner/rps-pluginscanner "$(dirname "$f")/rps-pluginscanner_x86_64"
done < <(find build -name "rps-pluginscanner" -type f)

while IFS= read -r f; do
    cp build_x86_64/apps/rps-pluginhost/rps-pluginhost "$(dirname "$f")/rps-pluginhost_x86_64"
done < <(find build -name "rps-pluginhost" -type f)

echo "Dual-architecture build complete!"

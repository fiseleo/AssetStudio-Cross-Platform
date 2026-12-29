#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
export CCACHE_DIR="${CCACHE_DIR:-$HOME/assetstudio-dev/shared-cache/ccache}"
export FETCHCONTENT_BASE_DIR="${FETCHCONTENT_BASE_DIR:-$HOME/assetstudio-dev/shared-cache/fetchcontent}"
if (( $# > 1 )) || [[ ${1:-} != "" && $1 != --release ]]; then
    echo "Usage: $0 [--release]" >&2
    exit 2
fi
stage="Debug ASan/UBSan"
trap 'echo "FAIL ($stage)" >&2' ERR
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DASSETSTUDIO_ENABLE_SANITIZERS=ON -DASSETSTUDIO_BUILD_TESTS=ON
cmake --build build-asan
stage=CTest
export VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json}"
export QT_QPA_PLATFORM=offscreen
ctest --parallel "$(nproc)" --test-dir build-asan --output-on-failure --no-tests=ignore
if [[ ${1:-} == --release ]]; then
    stage=Release
    cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DASSETSTUDIO_ENABLE_SANITIZERS=OFF
    cmake --build build-release
fi
echo "PASS (Debug ASan/UBSan, CTest${1:+, Release})"

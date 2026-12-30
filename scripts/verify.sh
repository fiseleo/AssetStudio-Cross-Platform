#!/usr/bin/env bash
set -euo pipefail
cd "$(dirname "$0")/.."
export CCACHE_DIR="${CCACHE_DIR:-$HOME/assetstudio-dev/shared-cache/ccache}"
export FETCHCONTENT_BASE_DIR="${FETCHCONTENT_BASE_DIR:-$HOME/assetstudio-dev/shared-cache/fetchcontent}"
release=false
tsan=false
for arg in "$@"; do
    case "$arg" in
        --release) release=true ;;
        --tsan) tsan=true ;;
        *) echo "Usage: $0 [--release] [--tsan]" >&2; exit 2 ;;
    esac
done
stage="Debug ASan/UBSan"
trap 'echo "FAIL ($stage)" >&2' ERR
cmake -S . -B build-asan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
    -DASSETSTUDIO_ENABLE_SANITIZERS=ON -DASSETSTUDIO_BUILD_TESTS=ON
cmake --build build-asan
stage=CTest
export VK_ICD_FILENAMES="${VK_ICD_FILENAMES:-/usr/share/vulkan/icd.d/lvp_icd.json}"
export QT_QPA_PLATFORM=offscreen
ctest --parallel "$(nproc)" --test-dir build-asan --output-on-failure --no-tests=ignore
summary="Debug ASan/UBSan, CTest"
if "$release"; then
    stage=Release
    cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release -DASSETSTUDIO_ENABLE_SANITIZERS=OFF
    cmake --build build-release
    summary+=", Release"
fi
if "$tsan"; then
    stage="Debug TSan"
    cmake -S . -B build-tsan -G Ninja -DCMAKE_BUILD_TYPE=Debug \
        -DASSETSTUDIO_ENABLE_SANITIZERS=OFF -DASSETSTUDIO_ENABLE_TSAN=ON -DASSETSTUDIO_BUILD_TESTS=ON
    cmake --build build-tsan
    stage="TSan CTest"
    # Uninstrumented system Qt6 and Mesa can trigger false positives or crashes under TSan.
    ctest --parallel "$(nproc)" --test-dir build-tsan --output-on-failure \
        -E 'gui_qt_tests|VulkanOffscreen|vulkan_offscreen'
    summary+=", TSan CTest"
    if [[ -d ./testdata/AssetBundles ]]; then
        stage="TSan export"
        export_dir=$(mktemp -d)
        trap 'rm -r -- "$export_dir"' EXIT
        ./build-tsan/assetstudio export ./testdata/AssetBundles --output "$export_dir" --threads 4
        summary+=", TSan export"
    fi
fi
echo "PASS ($summary)"

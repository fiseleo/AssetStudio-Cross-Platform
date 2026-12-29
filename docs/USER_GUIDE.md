# AssetStudio Native — User Guide

AssetStudio Native is a native C++23 Unity asset browser and exporter for Linux, Windows, and
macOS. It provides:

- a headless CLI (`assetstudio`) for inspecting, listing, exporting, and benchmarking assets;
- an optional Qt 6 Widgets GUI (`assetstudio-gui`);
- an optional Vulkan preview renderer (MoltenVK on macOS) that can be disabled without affecting
  parsing, export, or the CLI.

See [ARCHITECTURE.md](ARCHITECTURE.md), [COMPATIBILITY.md](COMPATIBILITY.md),
[BENCHMARKS.md](../BENCHMARKS.md), and [THIRD_PARTY_LICENSES.md](THIRD_PARTY_LICENSES.md) for
design, format support, measured performance, and license details.

## 1. Requirements

- CMake 3.24 or newer and a C++23 compiler:
  - Linux: GCC 13+ or Clang 16+
  - Windows: MSVC 2022 (Visual Studio Build Tools) with Ninja
  - macOS: Xcode Command Line Tools / Apple Clang with Ninja
- Ninja (recommended build backend; used by `CMakePresets.json`)
- `zlib` and `liblzma` development packages (`zlib1g-dev`, `liblzma-dev` on Debian/Ubuntu)
- Optional:
  - Qt 6 Widgets for the GUI (`qt6-base-dev`, `qt6-base-dev-tools` on Debian/Ubuntu)
  - Vulkan loader/headers for the renderer; Mesa lavapipe for software rendering on Linux
  - liburing for the Linux `io_uring` I/O backend
  - `ccache` for faster rebuilds
- Other dependencies (`spdlog`, `googletest`, `nlohmann_json`, `glm`, `lz4`, `zstd`,
  `libdeflate`, `Vulkan-Headers`) are discovered with `find_package` or fetched with
  `FetchContent` into `$FETCHCONTENT_BASE_DIR` (default
  `$HOME/assetstudio-dev/shared-cache/fetchcontent`). A `vcpkg.json` manifest is also provided.

## 2. Building

### Quick start (Linux)

```bash
cmake --preset release
cmake --build --preset release
ctest --test-dir build-release --output-on-failure
```

Use `release-portable` for binaries that must run on other CPUs (`ASSETSTUDIO_NATIVE=OFF`):

```bash
cmake --preset release-portable
cmake --build --preset release-portable
```

Manual configure/build:

```bash
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DASSETSTUDIO_BUILD_TESTS=ON
cmake --build build-release --parallel
ctest --test-dir build-release --output-on-failure
```

Install to a staging prefix:

```bash
cmake --install build-release --prefix build-release/install
```

The CLI is `assetstudio` (with `.exe` on Windows); the Qt GUI is `assetstudio-gui`.
You can also use `scripts/verify.sh` (Debug ASan/UBSan + CTest) and
`scripts/verify.sh --release`.

### CMake options

| Option | Values | Default | Purpose |
| --- | --- | --- | --- |
| `ASSETSTUDIO_ENABLE_GUI` | `AUTO`, `ON`, `OFF` | `AUTO` | Qt 6 Widgets GUI; `ON` requires Qt6 Widgets, `AUTO` enables it when found |
| `ASSETSTUDIO_ENABLE_VULKAN` | `AUTO`, `ON`, `OFF` | `AUTO` | Vulkan preview renderer; `OFF` disables it |
| `ASSETSTUDIO_ENABLE_IO_URING` | `AUTO`, `ON`, `OFF` | `AUTO` | Linux `io_uring` I/O backend (requires `liburing`) |
| `ASSETSTUDIO_ENABLE_SANITIZERS` | `ON`, `OFF` | `OFF` | AddressSanitizer + UndefinedBehaviorSanitizer |
| `ASSETSTUDIO_ENABLE_TSAN` | `ON`, `OFF` | `OFF` | ThreadSanitizer (cannot be combined with ASan/UBSan) |
| `ASSETSTUDIO_BUILD_TESTS` | `ON`, `OFF` | `ON` | GoogleTest suites registered with CTest |
| `ASSETSTUDIO_BUILD_BENCHMARKS` | `ON`, `OFF` | `OFF` | Benchmark targets when present |
| `ASSETSTUDIO_NATIVE` | `ON`, `OFF` | `OFF` | `-march=native` on GCC/Clang Release builds |

Debug sanitizer build:

```bash
cmake --preset debug-asan
cmake --build --preset debug-asan
ctest --test-dir build-asan --output-on-failure
```

### Building with Qt 6 (GUI)

The GUI is built when Qt 6 Widgets is found in `AUTO` mode. To require it:

```bash
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DASSETSTUDIO_ENABLE_GUI=ON
cmake --build build-release --parallel
```

On Debian/Ubuntu install `qt6-base-dev qt6-base-dev-tools` first. If Qt 6 is installed in a
non-standard prefix, set `CMAKE_PREFIX_PATH=/path/to/Qt/6.x/<toolchain>` at configure time.

### Building without Qt 6 (headless CLI)

```bash
cmake -S . -B build-release -G Ninja \
  -DCMAKE_BUILD_TYPE=Release \
  -DASSETSTUDIO_ENABLE_GUI=OFF
cmake --build build-release --parallel
```

The CLI and exporter targets are zero-Qt by design and remain fully functional.

### Building with or without Vulkan

- `ASSETSTUDIO_ENABLE_VULKAN=AUTO` (default) enables the renderer if Vulkan headers/loader are
  available (or fetched).
- `ASSETSTUDIO_ENABLE_VULKAN=OFF` disables the renderer; parsing, export, and the CLI are
  unaffected.
- `ASSETSTUDIO_ENABLE_VULKAN=ON` requires Vulkan support at configure time.

Linux software rendering (lavapipe):

```bash
sudo apt install libvulkan-dev mesa-vulkan-drivers vulkan-tools
export VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.x86_64.json
```

macOS Vulkan uses MoltenVK. Install it (for example `brew install molten-vk`) and provide its
ICD file when needed:

```bash
export VK_ICD_FILENAMES="$(brew --prefix molten-vk)/share/vulkan/icd.d/MoltenVK_icd.json"
```

Windows uses the system Vulkan loader and GPU driver. If Vulkan initialization fails, the GUI
falls back to software rendering and the CLI is unaffected.

### Packaging quick start

The packaging scaffolding lives under `packaging/`:

```bash
# Linux: AppDir + AppImage (linuxdeploy/appimagetool used when available)
packaging/linux/build-appimage.sh --icon /path/to/assetstudio.png

# Linux: .deb via CPack DEB or dpkg-deb
packaging/linux/build-deb.sh --method auto --output dist

# Windows: stage Release build, windeployqt, and create ZIP
pwsh -File packaging/windows/package.ps1

# macOS: stage .app + optional macdeployqt/MoltenVK and create DMG
packaging/macos/package-dmg.sh
```

All scripts accept `--help` for their full options. They require a configured and built
`build-release` directory unless `--skip-install`/`-SkipInstall` is used with an existing install
prefix.

## 3. CLI Usage

The CLI never initializes Qt or a window and works in headless environments. Run
`assetstudio --help` (or `assetstudio <command> --help`) for the exact option list in your build.

```bash
assetstudio inspect ./assets
assetstudio list ./assets
assetstudio export ./assets --output ./export
assetstudio benchmark ./assets
```

### `inspect`

Prints archive/SerializedFile metadata: format and Unity version, header/block information,
containers, internal file entries, asset counts, and parse errors.

```bash
assetstudio inspect ./assets
assetstudio inspect ./game/level0 --json
```

`--json` writes machine-readable output to stdout; diagnostics and progress go to stderr.

### `list`

Lists indexed assets with optional type, name, and container filters.

```bash
assetstudio list ./assets
assetstudio list ./assets --type Texture2D
assetstudio list ./assets --containers "addressables" --json
```

### `export`

Exports selected or all assets. Multiple inputs may be passed for batch processing.

```bash
assetstudio export ./assets --type Texture2D
assetstudio export ./assets --type Mesh --format glb
assetstudio export ./assets --output ./export
assetstudio export ./assets --output ./export \
  --export-preset fast --skip-existing \
  --threads 4 --io-threads 2 --memory-limit 512M --low-priority
```

Common options:

| Option | Description |
| --- | --- |
| `--output DIR`, `-o DIR` | Output directory (default: current directory) |
| `--type TYPE` | Filter by asset class, for example `Texture2D`, `Mesh`, `AudioClip`, `TextAsset` |
| `--format FORMAT` | Output format such as `png`, `jpeg`, `bmp`, `tga`, `webp`, `dds`, `obj`, `gltf`, `glb`, `json`, `raw`, `txt`, or `wav` |
| `--containers PATTERN` | Match container/Addressables paths (and addresses when catalogs are present) |
| `--export-preset fast\|balanced\|small` | Export speed/size tradeoff profile |
| `--skip-existing` | Skip target files that already exist; makes reruns incremental/resumable |
| `--threads N` | CPU worker threads for parsing, decoding, and encoding |
| `--io-threads N` | Dedicated I/O worker threads for reads/writes |
| `--memory-limit SIZE` | Global memory budget; accepts suffixes such as `64M`, `512M`, `2G` |
| `--low-priority` | Run background work at low CPU/I/O priority to keep the desktop responsive |
| `--json` | Emit structured JSON results |

Resources that do not need transcoding (raw binary, text, audio/video, DDS, etc.) use
pass-through output to reduce CPU work. A corrupt asset reports an error without aborting the
rest of a batch.

### `benchmark`

Runs repeatable measurements (inspect/list/export timing, throughput, peak memory, and the
effect of presets, `--skip-existing`, thread counts, memory budgets, and `--low-priority`).
It uses the same performance flags as `export`:

```bash
assetstudio benchmark ./assets
assetstudio benchmark ./assets --json --output bench.json
assetstudio benchmark ./assets --export-preset fast \
  --threads 8 --io-threads 4 --memory-limit 1G
```

Recorded reference measurements live in [BENCHMARKS.md](../BENCHMARKS.md); use
`assetstudio benchmark` to measure your own hardware and dataset.

### Exit codes

- `0`: success
- `1`: runtime, parse, or export error (partial results may still be written)
- `2`: invalid command-line usage
- `130`: interrupted (Ctrl+C)

## 4. GUI Overview

Launch `assetstudio-gui` (or the **AssetStudio Native** desktop entry on Linux). The GUI and CLI
share the same native core API.

| Area | Purpose |
| --- | --- |
| File → Open File / Open Folder | Load AssetBundles, SerializedFiles, or folders; drag and drop is supported |
| Asset List | Columns: Name, Type, Container, PathID, Size, Version; multi-select batch export |
| Scene Hierarchy | Scene/GameObject hierarchy for loaded scenes and prefabs |
| Inspector | Object properties and field values |
| TypeTree / Dump Viewer | Inspect type-tree structure and raw/JSON dumps |
| Preview | Texture and mesh preview with Lit, Unlit, Wireframe, Normals, UV, and Texture2D views |
| Task Manager | Progress, cancellation, and status for background load/export jobs |
| Log Viewer | Diagnostics and error messages |
| Search and filters | Text/regex search, type filter, container/PathID filtering, clear filter |
| Export dialog | Output directory, preset (Fast/Balanced/Small), Skip Existing, Threads, IO Threads, Memory Limit, Low Priority, Export Selected/All, Cancel |
| Settings | Theme (System/Light/Dark), language (English/Japanese/Traditional Chinese), default memory limit |
| View / Help | Renderer modes, panel visibility, and documentation/about information |

Large lists use Qt model/view rendering and background work is asynchronous; the UI stays
responsive while loading and exporting. The renderer supports orbit camera, MSAA, offscreen
preview, and material fallback when a game shader cannot be translated.

## 5. Performance Tuning

### Export presets

| Preset | Behavior | Best for |
| --- | --- | --- |
| `fast` | Highest throughput, lowest compression/CPU overhead | Bulk extraction when disk space is available |
| `balanced` | Default mix of speed and file size | General use |
| `small` | Maximum compression/smallest files | Archival or limited storage |

### Threads, memory, and priority

- `--threads N` controls CPU-intensive parsing, decompression, decoding, and encoding. Leave a
  core or two free if you are using the desktop simultaneously.
- `--io-threads N` controls the separate I/O pool. Use higher values on NVMe/SSD and low values
  (for example 1–2) on HDDs or network storage to avoid random-access thrashing.
- `--memory-limit SIZE` caps decompression buffers, decoded images, and export queues. Use
  `512M`–`2G` for large texture batches, or `64M` in constrained environments; too small a
  budget throttles throughput.
- `--low-priority` lowers CPU/I/O priority (nice/ioprio on Linux, background thread priority on
  Windows) so background exports do not starve interactive applications.
- `--skip-existing` skips already-exported files and is the fastest way to resume an interrupted
  batch or apply a new filter incrementally.
- Prefer local SSD storage and avoid network filesystems for large exports. Keep source data
  read-only and ensure the output volume has enough free space.

For reproducible comparisons, run `assetstudio benchmark` with the same dataset and flags before
and after changing presets, thread counts, or memory limits.

## 6. Troubleshooting

### Build issues

- **Qt6 not found / GUI missing:** install Qt 6 Widgets (`qt6-base-dev qt6-base-dev-tools` on
  Debian/Ubuntu) and set `CMAKE_PREFIX_PATH` if needed, or build headless with
  `-DASSETSTUDIO_ENABLE_GUI=OFF`.
- **Missing zlib/liblzma:** install the development packages (`zlib1g-dev liblzma-dev`).
- **FetchContent/offline failure:** populate `$FETCHCONTENT_BASE_DIR` once while online, or set
  `FETCHCONTENT_FULLY_DISCONNECTED=ON` with pre-populated sources. `CCACHE_DIR` controls the
  ccache location used by the CMake launcher.
- **GUI disabled when `AUTO`:** `AUTO` silently omits the GUI if Qt 6 Widgets is absent. Use
  `-DASSETSTUDIO_ENABLE_GUI=ON` to fail fast if Qt is genuinely required.

### Vulkan and preview issues

- **Linux Vulkan initialization fails:** install `mesa-vulkan-drivers` and point
  `VK_ICD_FILENAMES` at the lavapipe ICD (`lvp_icd*.json`) for software rendering.
- **macOS Vulkan fails:** install MoltenVK, set `VK_ICD_FILENAMES` to `MoltenVK_icd.json`, and
  ensure `libMoltenVK.dylib` is available to the app (or bundle it under `Contents/Frameworks`).
- **No GPU or unsupported driver:** rebuild with `-DASSETSTUDIO_ENABLE_VULKAN=OFF` or use the
  GUI's software preview fallback. The CLI never requires Vulkan.
- **Shader preview falls back to built-in material:** some Unity shader variants cannot be
  translated; the asset still parses and exports normally.

### CLI and export issues

- **Missing type trees:** files built without inline TypeTrees rely on the TPK database or an
  extracted `.typetreedata` placed next to the serialized files. Without them, types may appear
  empty or use raw/JSON fallback.
- **Unsupported format:** unsupported object/shader conversions fall back to raw or JSON dump
  where possible; check the error message and `--json` output.
- **Export permission/disk errors:** verify the output directory is writable and has free space,
  and that existing files are not open/locked on Windows. Use `--skip-existing` to resume.
- **Out-of-memory or slowdowns:** raise `--memory-limit`, lower `--threads`/`--io-threads`, and
  try `--export-preset balanced`. On Linux, raise `ulimit -n` if processing very large folder
  trees, and lower `--low-priority` usage only when interactive responsiveness is not needed.
- **GUI on headless machines:** set `QT_QPA_PLATFORM=offscreen` for offscreen Qt tests, or use
  `xvfb-run` where a display server is expected.

### Packaging issues

- **AppImage:** `linuxdeploy`/`appimagetool` are optional but required to produce the final
  AppImage; provide `--linuxdeploy`/`--appimagetool` or put them on `PATH`. Provide an icon with
  `--icon` if none is installed under `share/icons`. Set `APPIMAGE_EXTRACT_AND_RUN=1` if FUSE is
  unavailable. If tools are missing, the script leaves a ready AppDir under `build-release/AppDir`.
- **Debian package:** use `--method dpkg` to bypass CPack, or `--depends` to adjust shared-library
  dependencies for your distribution. The script uses the install prefix's `bin/` contents.
- **Windows ZIP:** if a Qt GUI executable is staged, install Qt 6 or pass `-QtBinDir` so
  `windeployqt.exe` can be found, or use `-SkipWindeployqt` for a CLI-only package.
- **macOS DMG:** must run on macOS with `hdiutil`. For a Qt GUI, provide `macdeployqt` via
  `QT_BIN_DIR`/`PATH`; for Vulkan preview, install MoltenVK so the script can copy
  `libMoltenVK.dylib` and `MoltenVK_icd.json`. `--app PATH` packages an existing `.app` bundle.

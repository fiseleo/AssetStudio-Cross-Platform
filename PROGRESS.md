# AssetStudio Native — Progress Log

> **Last updated**: 2026-12-30 (Large-directory index fix + Razviar upstream diff complete, branch `native-rewrite`)

## 2026-12-30 — Large-Directory Export & Razviar Upstream Sync

- **Task 1 (`7c74d47`)** — Fixed `Index allocation limit` on large game directories and added chunked streaming directory export:
  - Added `detect_system_total_ram()` (Windows/macOS/Linux) and replaced the hardcoded `256 MiB` limit with configurable `AssetDatabase::index_limit_` (default: 50% of total physical RAM clamped to `[2 GiB, 16 GiB]`; `0` = unlimited).
  - Replaced inflated `charge()` estimate (`2 * sizeof(AssetRecord) + 128`) with realistic footprint accounting, reserved/moved `Batch` merges, and propagated `LimitExceeded` instead of swallowing it in directory mode.
  - Added `AssetDatabase::clear()`, `collect_files()`, `load_files()`, `PipelineExporter::export_directory()` (shared `DirectoryCache`, `ConflictTracker`, `MemoryBudget`, and catalog across chunks), and CLI `--index-limit <SIZE>` (`list`/`export`/`benchmark`).
  - Verified with new unit tests for `default_index_limit()`, `set_index_limit()`, `clear()`, and cross-chunk conflict deduplication: **`214/214` CTest passed** (`PASS (Debug ASan/UBSan, CTest, Release)`).
- **Task 2 (`feat(unity,processing): port selected Razviar standard Unity format fixes and tests`)** — Audited `../ref-razviar` (`docs/UPSTREAM_CHANGES.md`, 27 items: 11 Must, 9 Nice, 7 Skip):
  - **Adopted (13)**: `R1, R2, R3, R4, R5, R6, R7, R8, R9, R10, R11, R12, R18` (UnityFS v6 padding, formats 23–26 TypeTree hash lists/splicing/sidecar resolution, version warnings, `TextureFormat` 66–82 signed decoding, Switch `target_platform == 38` deswizzling, `Sprite`/`SpriteAtlas` `SecondarySpriteTexture` alignment & 6000.6 `spriteInstanceData`, 6000.6 `cah:/` bare resources, `CompressedMesh` decoding, Shader segmented blobs/`m_PlayerSubPrograms`/`m_ParameterBlobIndices`, FSB5 `PCM8` WAV & pre-5 `AudioClip`).
  - **Deferred (7)**: `R13–R17, R19–R20`. **Skipped (7 + Windows/Crypto)**: `R21–R27` and all Windows/WinForms/proprietary crypto hacks per `REWRITE_PLAN.md` §2.
  - Added 13 synthetic regression tests across `tests/unity/unity_tests.cpp`, `tests/processing/processing_tests.cpp`, and `tests/exporter/exporter_tests.cpp`.
  - Final verification: **`./scripts/verify.sh --release`** → **`227/227` CTest passed (0 failed, 6.85 s)**, **`PASS (Debug ASan/UBSan, CTest, Release)`**. Cross-platform audit clean.

## Phase 7.5 Acceptance Summary

- **Date / branch**: 2026-12-30, branch `native-rewrite` (`main` untouched, `testdata/` untracked, `testdata/local/` and `build*/` gitignored).
- **Tests**: **210 CTest entries** (Debug ASan/UBSan + Release); **233 individual GTest cases** across 10 suites:
  - `core` 34 + `io` 35 = **69**
  - `unity` **47**
  - `processing` 38 (+6 BC6H, +6 Shader) + `exporter` 12 = **50**
  - `gui_core` 18 + `gui_qt` 16 (+3 Vulkan PreviewWidget, `QT_QPA_PLATFORM=offscreen`) = **34**
  - `renderer_core` 12 + `vulkan_offscreen` 9 = **21**
  - `parity` **12**
- **TSan** (`./scripts/verify.sh --tsan`): **208/208** pure-C++ CTest entries passed (0 failed, 4.29 s; excludes `gui_qt_tests` & `vulkan_offscreen_tests` due to uninstrumented system Qt6/Mesa libraries) + real TSan export on `testdata/AssetBundles`: **887 exported, 0 skipped, 0 failed** (58,592,074 B in 9,166.76 ms), **0 data races**. Verify result: **PASS (Debug ASan/UBSan, CTest, Release, TSan CTest, TSan export)**.
- **Benchmark highlights** (fresh Release run; full tables + same-host C# comparison in [BENCHMARKS.md](BENCHMARKS.md)):
  - Cold start: **2.65 ms** median (min 2.18, max 4.05)
  - 10,000 small-file scan/index: **409.34 ms** (**24,429.6 files/sec**, **12.9 MiB** Peak RSS)
  - `testdata/AssetBundles` load: **650.24 ms**, **887** objects, **21.4 MiB** RSS; export: **887 exported / 0 failed** across all 8 scenarios, `--memory-limit 64M` cuts Peak RSS from **339.6 MiB → 172.8 MiB** (**−49%**)
  - `testdata/PlayerWithTypeTreesV26` load: **10.73 ms**, **503** objects, **13.0 MiB** RSS
  - `testdata/local` load: **250.13 ms**, **39,691** objects, **66.7 MiB** RSS
  - Same-host vs C# `ref-linux-port`: cold start **2.96 ms** vs **217.37 ms** (~73× faster, **15.2 MiB** vs **47.4 MiB** RSS); `testdata/AssetBundles` **1,554.96 ms / 887 exported / 0 failed** vs **3,660.00 ms / 33 files on disk**; `testdata/local` **902.95 ms / 39,691 exported / 0 failed** vs **1,454.20 ms / 789 files on disk** (scope differences noted in `BENCHMARKS.md`)
- **Phase 7.5 completed items & commits**:
  - `f4491e9` — BC6H UF16/SF16 decoding (all 14 modes, `decode_hdr()`, tone-mapped sRGB RGBA8, 147,456 random blocks matched Mesa) + 6 synthetic tests; `testdata/AssetBundles` now **887/887 (0 failed)**.
  - `4012016` — `VulkanOffscreenRenderer` integrated into Qt 6 `PreviewWidget` & `MainWindow::inspect` (orbit/pan/zoom/reset, Lit/Wireframe/Normals/UV, animation scrub, graceful 2D/software-wireframe fallback) + 3 offscreen lavapipe integration tests (Khronos Validation + Synchronization Validation = 0 errors) + verified preview screenshot at `build-release/preview_check.png` (382x382 RGBA PNG, gitignored, non-black).
  - `5f1a357` — Real shader decompilation via host `libvkd3d-shader 1.2` (DXBC -> SPIR-V) and `spirv-cross-c-shared 0.67.0` (SPIR-V -> GLSL) with CMake `ASSETSTUDIO_ENABLE_SHADER_DECOMPILE` (`AUTO`/`ON`/`OFF`) isolation (verified `OFF` Release build passes), 6 shader unit tests (incl. minimal valid SM4 `ps_4_0` DXBC & unaligned SPIR-V), plus `--tsan` mode in `scripts/verify.sh`.
  - Final docs commit: *(this commit)*.

---

## Morning Acceptance Summary

All **8 phases (Phase 0 → Phase 7)** of the C++23 AssetStudio Native rewrite are complete, verified under **Debug ASan/UBSan**, **Release (`-O3 -march=native`)**, **Qt 6.10.2 offscreen**, and **Mesa lavapipe Vulkan (with Khronos Validation + Synchronization Validation = 0 errors)** on branch `native-rewrite` (`main` untouched, `testdata/` untracked, `testdata/local/` and `build*/` gitignored).

- **Final verification**: `./scripts/verify.sh --release` → **`PASS (Debug ASan/UBSan, CTest, Release)`**
- **CTest / GTest**: **198/198 CTest entries passed (0 failed, 21.13 s parallel)** — **218 individual GTest cases** across 8 suites:
  - `tests/core` + `tests/io`: **69** tests
  - `tests/unity`: **47** tests (synthetic UnityFS/LZ4/LZ4HC/LZMA/Web/Split/SerializedFile/TypeTree + real `testdata` & `testdata/local/*.bundle`)
  - `tests/processing` + `tests/exporter`: **38** tests (26 processing + 12 exporter)
  - `tests/gui`: **31** tests (18 `gui_core` + 13 `QT_QPA_PLATFORM=offscreen` Qt 6.10.2 widget tests incl. 50,050-row virtualized table)
  - `tests/renderer`: **21** tests (12 `renderer_core` + 9 live Mesa lavapipe `vulkan_offscreen` tests)
  - `tests/parity`: **12** tests (Cubemap cross, Texture2DArray/3D slices, Addressables catalog/buildlayout/corrupt base64, same-bundle block-cache reuse)
- **CPack**: `build-release/CPackConfig.cmake` generated cleanly (`DEB`/`TGZ`/`ZIP`/`DragNDrop`).
- **Benchmark highlights** (real measured Release output, full tables in [BENCHMARKS.md](BENCHMARKS.md)):
  - Cold start (`assetstudio --help`): **`2.38 ms`** median (`2.36–4.09 ms`)
  - 10,000 small-file scan & index: **`586.55 ms`** (**`17,048.8 files/sec`**, **`13.0 MiB`** Peak RSS)
  - `testdata/local` (5 real UnityFS v8 bundles, **39,691** objects): load **`342.57 ms`** (`66.4 MiB` RSS); batch export **`1,031.26 ms`** (**`38,487.9 files/sec`**, **`67.3 MiB`** RSS, **0 failed**, exact 16,733,860 B read == written); `--skip-existing` 2nd pass **`311.24 ms`** (**`0 B`** read/written)
  - `testdata/AssetBundles` (887 objs, incl. 8 BC6H cubemaps isolated as failed): `--memory-limit 64M` cuts Peak RSS from **`345.3 MiB → 191.9 MiB`** (−44%)
- **Temporary scratch dirs cleaned**: `build-phase2`, `build-phase2-asan`, `build-phase3`, `build-phase4`, `build-phase5`, `build-phase6`, `build-release-portable` removed; `build-asan` & `build-release` retained (gitignored).

### Optional Host Tools / Packages Status

On final probe, **Qt 6.10.2**, **`liburing`**, **`glslangValidator`**, **`spirv-as`**, **`VkLayer_khronos_validation.json`**, **`libvkd3d-shader 1.2`**, **`spirv-cross-c-shared 0.67.0`**, and **`.NET SDK 8.0.424`** (`~/.dotnet/dotnet`) are **already installed** on this host. Only optional convenience packages are absent:

```bash
# Optional: glslc shader compiler (CMake already falls back to embedded verified SPIR-V 1.0)
sudo apt install -y glslc

# Optional: system Vulkan dev headers/import library
# (not required because renderer uses fetched Vulkan-Headers v1.4.304 + dynamic dlopen)
sudo apt install -y libvulkan-dev
```

### Remaining Follow-Ups

1. Trigger `.github/workflows/ci.yml` on GitHub to validate Windows MSVC and macOS arm64/MoltenVK builds and packages.
2. Optional: validate the live 3D preview interactively on a desktop/GPU (offscreen lavapipe path already verified here).

---

## Phase Status

| Phase | Scope | Status | Commit | Notes |
| --- | --- | --- | --- | --- |
| Phase 0 | Audit `ref-linux-port` & initial docs | Done | `3a10c19` | 5 docs (589 lines) generated by `dsh` |
| Phase 1 | Foundation (CMake, C++23, Core, Tiered IO, ThreadPool, `verify.sh`) | Done | `f547fd3`, `ed05485` | 33 src/build files + 69/69 GTest ASan/UBSan, 0 warnings |
| Phase 2 | Unity Core (Compression, UnityFS, SerializedFile, TypeTree, AssetDB, CLI) | Done | `007df5c`, `2d09399` | Real testdata verified (5 local v8 bundles = 39,691 objs, `AssetBundles` = 887, `PlayerWithTypeTreesV26` = 503); 47/47 GTest ASan/UBSan |
| Phase 3 | Asset Processing & Bounded Pipeline Exporter | Done | `e094ca6`, `3c73eba` | 41,079 real assets exported; 38/38 GTest ASan/UBSan |
| Phase 4 | GUI (`gui/core`, Qt 6 Widgets, i18n, offscreen tests) | Done | `ffd4c89`, `58e3a59`, `0477169` | `assetstudio_gui_core` + real Qt 6.10.2 `assetstudio-gui` (200k-row table); 31/31 GTest/offscreen Qt tests |
| Phase 5 | Vulkan Headless Offscreen Renderer & lavapipe tests | Done | `e437db7`, `30bea37` | Dynamic `dlopen` Vulkan + SPIR-V 1.0 + Khronos Validation & sync val 0 errors on lavapipe; 21/21 GTest/lavapipe tests |
| Phase 6 | Feature Parity, Optimization & Benchmarks | Done | Phase 6 commit | Cubemap cross, Texture2DArray/3D slices, Addressables `catalog.json`/binary, same-bundle block-cache reuse, single-stat IO, 12/12 parity tests, real `BENCHMARKS.md` |
| Phase 7 | Packaging, 3-OS CI, Licenses & Final Docs | Done | `a5564ff` + Phase 7 commit | `packaging/{linux,windows,macos}/*`, `.github/workflows/ci.yml`, `CPack`, `USER_GUIDE.md`, `UPSTREAM_CHANGES.md`, `THIRD_PARTY_LICENSES.md`, `README.md`, Morning Acceptance Summary |
| Phase 7.5 | BC6H UF16/SF16 decoding & HDR tone-mapping | Done | `f4491e9` | All 14 modes, `decode_hdr()`, 147,456 random blocks matched Mesa, 6 synthetic tests; `AssetBundles` **887/887 (0 failed)** |
| Phase 7.5 | Qt 6 Vulkan 3D preview integration | Done | `4012016` | `VulkanOffscreenRenderer` in `PreviewWidget` & `MainWindow::inspect`, 3 offscreen lavapipe tests, 0 validation errors; `preview_check.png` verified |
| Phase 7.5 | Real shader decompilation & TSan verify mode | Done | `5f1a357` | Host `libvkd3d-shader 1.2` + `spirv-cross-c-shared 0.67.0`, CMake `AUTO`/`ON`/`OFF` isolation, 6 shader tests, `--tsan` mode |
| Phase 7.5 | Final docs & same-host benchmark comparison | Done | *(this commit)* | Refreshed `BENCHMARKS.md` + C# `ref-linux-port` same-host comparison, `PROGRESS.md` Phase 7.5 summary |

## Decisions & Worker Fallback Log

- Dependency strategy: system `ZLIB::ZLIB` (1.3.1) and `LibLZMA::LibLZMA` (5.8.3); `googletest`, `spdlog`, `nlohmann_json`, `glm`, `lz4`, `zstd`, `libdeflate`, and `Vulkan-Headers` resolved via `find_package(... QUIET)` with cached `FetchContent` fallback in `$FETCHCONTENT_BASE_DIR`.
- Worker fallback: `codex` (`gpt-6.3-astra`) completed Phases 1–5 and partial Phase 6 before hitting its OpenAI usage limit ("try again at 7:57 AM"); seamlessly switched remaining Phase 6–7 work to `dsh` + Commander.
- Git safety: `main` untouched; `testdata/` untracked; `testdata/local/` and `build*/` gitignored.

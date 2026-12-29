# AssetStudio Native — Roadmap

> Phases 0–7 aligned with `REWRITE_PLAN.md` §13 and the current `PROGRESS.md` status table.
> Each phase must be independently buildable and testable; no phase claims completion with stub
> implementations, fake data, or unmeasured performance.

## Status Snapshot

| Phase | Scope | Status (`PROGRESS.md`) |
| --- | --- | --- |
| 0 | Audit `ref-linux-port`; architecture/migration/compatibility/license docs | In progress |
| 1 | Foundation: CMake/C++23, core, tiered I/O, thread pool, tests | Pending |
| 2 | Unity Core: compression, UnityFS, SerializedFile, TypeTree, Asset DB, CLI inspector | Pending |
| 3 | Asset processing + bounded pipeline exporter | Pending |
| 4 | Qt 6 GUI (`gui/core`, `gui/qt`) | Pending |
| 5 | Headless offscreen Vulkan renderer | Pending |
| 6 | Feature parity, optimization, benchmarks | Pending |
| 7 | Packaging, 3-OS CI, licenses, final docs | Pending |

## Phase 0 — Audit

**Milestones:** audit `../ref-linux-port` source/solution/build scripts/native dependencies/platform
code/features; build the format-compatibility matrix (Unity 2.x–6000.7, SerializedFile v5–v26);
inventory third-party upstream/native dependencies and licenses; record benchmark environment and
methodology; catalog `./testdata` and format fixtures.

**Deliverables:** the five Phase 0 docs; `PROGRESS.md` status/log; `BENCHMARKS.md` environment
and methodology record.

**Acceptance gates:**
- Five Phase 0 docs exist, are grounded in read files, and cross-reference the target module
  DAG and zero-Qt/zero-Vulkan core rule.
- Feature inventory, C#→C++ mapping, platform/native dependency list, and P0/P1/P2 priorities are
  complete; `./testdata` table lists folder counts with `testdata/local/` count only (no names).
- No files outside `docs/` modified by the audit; no unverified performance numbers committed.
- Baseline measurements are reproducible from `BENCHMARKS.md` methodology (numeric results only when measured; pending Phase 6).

## Phase 1 — Foundation

**Milestones:** CMake + Ninja + C++23 toolchain, vcpkg manifest / dependency resolution with
cached FetchContent fallback, cross-platform CI skeleton; `as_core` (spdlog logging,
`std::expected` errors, `MemoryBudget`, buffer pool, bounded thread pool/task scheduler with
cancellation/progress); `as_io` (binary reader, endianness, mmap, tiered reads with reusable
small-file buffers and sequential/mmap hints + `fadvise`/`MADV_DONTNEED`, bounded FD cache,
directory scan, optional Linux `io_uring` abstraction); GoogleTest unit tests; ASan/UBSan/TSan
configurations.

**Deliverables:** buildable `as_core` + `as_io`, test binaries, CI workflow, `verify.sh`/test
script.

**Acceptance gates:**
- Clean configure/build on Linux (g++ and clang++); tests pass in default and sanitizer configs.
- Headless build (`-DAS_BUILD_GUI=OFF -DAS_BUILD_RENDERER=OFF`) succeeds; core/io link has no
  Qt/Vulkan/.NET dependencies.
- Binary reader rejects truncated/overflowing inputs with explicit errors; tiered I/O and FD
  cache have unit/benchmark harnesses.

## Phase 2 — Unity Core

**Milestones:** `as_compression` (zlib/deflate, liblzma, lz4/lz4hc, zstd and required wrappers);
`as_unity_versions` + `as_unity_typetree` (version/layout tables, TypeTree reader, TPK database,
extracted `.typetreedata`, InfoJson dumps, `SerializeReference` v1/v2/v3); `as_unity_serialized` +
`as_unity_objects` (SerializedFile v5–v26, ObjectReader bounds, class readers, PPtr/external
resolution); `as_unity_bundles` (UnityFS/UnityRaw/UnityWeb/WebFile, blocks/directory, split files,
ResourceFile); `as_assets` Asset Database index; `as_cli` Inspector/list MVP.

**Deliverables:** native `assetstudio inspect`/`list` CLI and parsing libraries; format tests
against `testdata/` (v22/v23/v26, legacy, WebBundles, PlayerWithTypeTrees*).

**Acceptance gates:**
- First executable milestone met: native C++ CLI opens a UnityFS AssetBundle, correctly reads
  Header, Block Information, and Directory Information, and lists internal files **without Qt,
  Vulkan, or .NET**.
- Parses representative v22, v23 (inline + extracted), and v26 fixtures; corrupt input yields
  structured errors and does not abort the batch.
- Compression/TypeTree/SerializedFile unit and fixture tests pass in CI; no cyclic CMake target
  dependencies.

## Phase 3 — Asset Processing

**Milestones:** `as_texture` (Texture2D/Sprite/SpriteAtlas/Cubemap/Texture2DArray/Texture3D/
CubemapArray, GraphicsFormat mapping, TerrainData heightmap); `as_mesh` (hierarchy, sub-meshes,
materials, skins, blend shapes, animations; OBJ + glTF/GLB primary, optional FBX adapter);
`as_audio` (AudioClip/FSB5, WAV/OGG helpers); `as_shader` (shader parsing and conversion adapters:
D3D9/DXBC/DXIL → SPIR-V → GLSL, Vulkan, WebGPU as prioritized); `as_exporter` (Convert/Raw/Dump/
JSON, bounded producer-consumer pipeline, `fast`/`balanced`/`small` presets, pass-through for
untranscoded assets, batched directory cache, `skip-existing`).

**Deliverables:** complete CLI export paths and asset processors; correctness comparison tests
against `linux-port` outputs/testdata.

**Acceptance gates:**
- Exports produce valid PNG/JPEG/BMP/TGA/WebP/DDS, OBJ/glTF/GLB, JSON/Raw/Text/WAV/raw audio/
  video, and shader dumps where supported; glTF validates with Khronos glTF-Validator without
  errors.
- Correctness parity checked against ref-linux-port on fixtures (pixel/hash/byte comparisons).
- CLI honors `--export-preset`, `--skip-existing`, `--threads`, `--io-threads`, `--memory-limit`,
  `--low-priority`; bounded pipeline keeps peak RSS within budget on batch runs.

## Phase 4 — GUI

**Milestones:** `as_gui_core` (toolkit-agnostic models/filtering/tasks/settings) and `as_gui_qt`
(Qt 6 Widgets): main window, Asset List, Scene Hierarchy, Inspector, TypeTree/Dump viewer, Search &
Filter, Export Manager, Task Manager, Settings, Log viewer; `QAbstractItemModel`-based large
lists; dark/light theme, HiDPI, drag-drop, i18n, regex search, type/container/PathID filters,
multi-select batch export, async previews.

**Deliverables:** Qt GUI executable with offscreen/xvfb test harness; menus matching the ref
feature set where ported.

**Acceptance gates:**
- GUI builds and runs against `as_gui_core`; offscreen tests pass under xvfb; no core target links
  Qt or Vulkan.
- Large asset lists use model/view (no per-row widgets); background tasks do not block UI;
  cancellation/progress verified.
- CLI remains fully functional in the same configuration with GUI disabled.

## Phase 5 — Renderer

**Milestones:** `as_renderer_core` + `as_renderer_vulkan`: Vulkan initialization, texture/mesh/
model/material preview, wireframe, normal/UV visualization, orbit camera, MSAA, offscreen
rendering; animation playback, skeleton visualization, blend shapes, GPU skinning (advanced),
game shader preview, shader/pipeline/GPU resource caches, shadow/sky support as scoped.

**Deliverables:** optional Vulkan renderer library and headless offscreen test/demo on lavapipe;
software fallback path; macOS MoltenVK device/extension checks documented.

**Acceptance gates:**
- Headless offscreen render tests run in CI (lavapipe) and produce non-empty/validated output;
  renderer can be disabled at configure time with parsing/export/CLI unaffected.
- Shader conversion failures degrade gracefully to built-in material fallback; no guarantee of
  full game-shader restoration (`REWRITE_PLAN.md` §7).
- Vulkan/GLSL/SPIR-V fixtures and validation-layer runs pass for carried-over test cases.

## Phase 6 — Feature Parity, Optimization & Benchmarks

**Milestones:** close remaining parity items from `MIGRATION.md`/`COMPATIBILITY.md` (advanced
textures, TerrainData, full shader paths, MonoBehaviour/SerializeReference/assembly support,
Addressables/AssetMap, audio/video, game crypto/UnityCN/keys, YAML/AnimationClip, optional FBX);
large-dataset optimization (100 GB browsing target validation, memory-budget tuning, bounded
pipeline profiling, I/O/CPU bottleneck analysis, SIMD paths where measured); execute benchmark
matrix from `REWRITE_PLAN.md` §12 against ref-linux-port.

**Deliverables:** parity sign-off matrix; optimized modules; populated `BENCHMARKS.md` with
reproducible measurements; updated `PROGRESS.md` and `UPSTREAM_CHANGES.md` as needed.

**Acceptance gates:**
- Feature parity checklist complete or explicitly documented as accepted gaps with rationale.
- `BENCHMARKS.md` records real measurements on actual hardware for cold start, bundle load, first
  asset-list display, peak RSS, CPU, texture/mesh throughput, large batch export (wall-clock,
  files/sec, disk read/write/IOPS/syscalls), 10,000+ small-file scan/index, memory stability,
  preset/priority comparisons, GPU VRAM, and GUI latency; **no estimated or placeholder numbers**.
- Correctness precedes speed: regression tests, sanitizers, and cross-check against ref output
  remain green; single corrupt asset does not abort a batch.

## Phase 7 — Distribution

**Milestones:** packaging (Linux AppImage + `.deb`, Windows ZIP/installer, macOS App Bundle/DMG with
MoltenVK notes), CI automated builds/releases; license/notice generation per `THIRD_PARTY_LICENSES.md`; user docs.

**Deliverables:** release packages for all target platforms, CI release workflow, bundled
license/NOTICE files, user documentation.

**Acceptance gates:**
- CI builds packages on all target OSes; install/launch smoke tests pass on Linux, Windows, macOS
  (including MoltenVK capability checks).
- All third-party license texts/notices included; LGPL/Apache/proprietary obligations reviewed;
  no unlicensed native binaries (e.g. FBX SDK/FMOD) shipped without terms compliance.
- `native-rewrite` retained until parity validation, then evaluated as default branch
  (`REWRITE_PLAN.md` §14); `main` and `linux-port` preserved.

## Cross-Cutting Rules

- Update `PROGRESS.md` after each completed module/phase; maintain `ARCHITECTURE.md`,
  `MIGRATION.md`, `COMPATIBILITY.md`, `BENCHMARKS.md`, `UPSTREAM_CHANGES.md`, and
  `THIRD_PARTY_LICENSES.md`.
- No line-by-line C# translation, no stub/fake completion, no unnecessary dependencies, no
  unverified platform assumptions, and no unverified performance claims (`REWRITE_PLAN.md` §15).
- Preserve existing copyright/license notices; never delete old branches or force-push.

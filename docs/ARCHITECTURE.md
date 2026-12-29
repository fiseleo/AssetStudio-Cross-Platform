# AssetStudio Native — Architecture

> Target architecture for the C++23 rewrite, grounded in `REWRITE_PLAN.md` and the audited
> `../ref-linux-port` solution. Phase 0 design; implementation starts in Phase 1.

## 1. Architectural Goals

- Native C++23, CMake + Ninja + vcpkg manifest; Linux x86_64/ARM64, Windows x86_64, macOS
  Apple Silicon/x86_64 (Linux is the primary development platform).
- Modular libraries with one CMake target per module and no cyclic dependencies.
- **Core is headless:** every parsing, processing, export, and CLI target is **zero-Qt and
  zero-Vulkan**. Qt 6 Widgets and Vulkan are confined to the GUI and renderer targets.
- GUI and CLI share the same core API (`as_assets`, `as_exporter`, `as_io`, `as_core`).
- Renderer can be disabled at build time; parsing and exporting work without a GPU.
- Resource discipline: RAII, `std::unique_ptr`, `std::span`, `std::string_view`, `std::pmr`,
  memory-mapped/tiered file I/O, lazy loading, bounded LRU caches, and `MemoryBudget`.
- Errors use `std::expected` (or an equivalent explicit error channel); all input files are
  untrusted (bounds, overflow, allocation/decompression/recursion limits, path validation).
- Version differences live in `unity/versions` and the object readers, not in GUI/exporter code.

## 2. Target Module Tree

Aligned with `REWRITE_PLAN.md` §4 (`src/` layout):

```text
src/
  core/            errors, logging facade, MemoryBudget, buffer pool, thread pool / task scheduler
  io/              binary reader/endianness, tiered file reader, mmap, bounded FD cache, dir scan,
                   io_uring (optional Linux backend)
  compression/     zlib/deflate, lzma, lz4/lz4hc, zstd, brotli/7zip/crypto transforms as needed
  unity/
    versions/      Unity/BuildType parsing, version-gated layout tables, GraphicsFormat maps
    typetree/      TypeTree model, TPK database, extracted .typetreedata, InfoJson dumps, SerializeReference
    serialized/    SerializedFile header/metadata, SerializedType, ObjectInfo, externals, ResourceFile
    objects/       ObjectReader and class readers (Texture*, Sprite, Mesh, Shader, MonoBehaviour, ...)
    bundles/       UnityFS/UnityRaw/UnityWeb/WebFile, blocks, directory, split files, optional crypto
  assets/          Asset Database/index, Addressables catalogs, AssetMap, dependency graph
  texture/         texture decoding, Sprite/atlas slicing, image encoders (PNG/JPEG/BMP/TGA/WebP/DDS)
  mesh/            mesh/model structures, skinning, blend shapes, animation sampling
  audio/           AudioClip/FSB5 parsing, WAV/OGG decode/encode helpers
  shader/          Unity shader parsing, SPIR-V/DXBC/DXIL/WGSL/GLSL conversion pipeline
  exporter/        Convert/Raw/Dump/JSON, bounded export pipeline, glTF/GLB/OBJ/FBX adapters
  renderer/
    core/          scene graph, camera, material/mesh abstractions, skinning/animation (no Vulkan)
    vulkan/        Vulkan device/swapchain/offscreen pipelines, shader cache, pipeline cache
  gui/
    core/          toolkit-agnostic models/view-models, filtering, task manager, settings (no Qt)
    qt/            Qt 6 Widgets application (QAbstractItemModel, dialogs, previews)
  cli/             native `assetstudio` CLI (inspect/list/export/benchmark)
  platform/        thin OS abstractions (linux/, windows/, macos/)
```

## 3. CMake Target DAG

Naming convention: `as_<module>`; public alias `AssetStudio::<module>` may be added later.
The table lists direct dependencies only.

| CMake target | Source area | Responsibility | Direct deps |
| --- | --- | --- | --- |
| `as_core` | `src/core` | errors/`std::expected`, logging, memory/CPU budget, thread pool/task scheduler, buffer pool, common types | spdlog, glm |
| `as_io` | `src/io` | binary reader/endianness, tiered reads, mmap, bounded FD cache, directory scan, optional io_uring | `as_core` (optional liburing) |
| `as_compression` | `src/compression` | zlib/deflate, LZMA, LZ4/LZ4HC, Zstd and format transforms | `as_core`, ZLIB, LibLZMA, lz4, zstd, libdeflate |
| `as_unity_versions` | `src/unity/versions` | Unity/BuildType version parsing, per-version layout tables | `as_core` |
| `as_unity_typetree` | `src/unity/typetree` | TypeTree nodes, TPK DB, `.typetreedata`, InfoJson dumps, `SerializeReference` | `as_core`, `as_io`, `as_compression`, `as_unity_versions` |
| `as_unity_serialized` | `src/unity/serialized` | SerializedFile (v5–v26), types, objects, externals, ResourcesFile | `as_core`, `as_io`, `as_compression`, `as_unity_versions`, `as_unity_typetree` |
| `as_unity_objects` | `src/unity/objects` | ObjectReader bounds checks and class readers/PPtr resolution | `as_core`, `as_io`, `as_unity_serialized`, `as_unity_typetree`, `as_unity_versions` |
| `as_unity_bundles` | `src/unity/bundles` | UnityFS/UnityRaw/UnityWeb/WebFile, block/directory info, split files, optional crypto | `as_core`, `as_io`, `as_compression`, `as_unity_versions`, `as_unity_serialized` |
| `as_assets` | `src/assets` | Asset Database index, Addressables catalogs, AssetMap, dependency resolution | `as_core`, `as_io`, `as_unity_*`, nlohmann/json |
| `as_texture` | `src/texture` | Texture/Sprite decoding, atlases, image encoders | `as_core`, `as_io`, `as_unity_objects` |
| `as_mesh` | `src/mesh` | Mesh/model conversion, skins, blend shapes, animation sampling | `as_core`, `as_unity_objects`, glm |
| `as_audio` | `src/audio` | AudioClip/FSB5 handling, WAV/OGG helpers | `as_core`, `as_io`, `as_unity_objects` |
| `as_shader` | `src/shader` | Unity shader parsing and shader translation adapters | `as_core`, `as_io`, `as_unity_objects` (optional shader backends) |
| `as_exporter` | `src/exporter` | Convert/Raw/Dump/JSON, bounded pipeline, presets, skip-existing, glTF/GLB/OBJ/FBX | `as_core`, `as_io`, `as_assets`, `as_texture`, `as_mesh`, `as_audio`, `as_shader`, nlohmann/json, glm |
| `as_renderer_core` | `src/renderer/core` | toolkit/API-agnostic scene, camera, mesh/material, animation state | `as_core`, `as_mesh`, glm |
| `as_renderer_vulkan` | `src/renderer/vulkan` | Vulkan initialization, offscreen/onscreen rendering, GPU caches | `as_renderer_core`, `as_shader`, Vulkan-Headers |
| `as_gui_core` | `src/gui/core` | UI-agnostic asset/scene models, filtering, tasks, settings, i18n | `as_core`, `as_assets`, `as_exporter`, `as_renderer_core` |
| `as_gui_qt` | `src/gui/qt` | Qt 6 Widgets application and previews | `as_gui_core`, Qt6::Widgets, optional `as_renderer_vulkan` |
| `as_cli` | `src/cli` | `assetstudio` CLI, JSON output, progress, exit codes | `as_core`, `as_io`, `as_assets`, `as_exporter` |

Dependency shape (simplified):

```text
as_core ─┬─ as_io ─┬─ as_unity_versions ─ as_unity_typetree ─ as_unity_serialized ─ as_unity_objects
         │         └─ as_compression ──────────────────────────────────────┘
         │                          as_unity_bundles ── as_assets ─┬─ as_cli
         │                                                       ├─ as_exporter ─ as_texture/mesh/audio/shader
         │                                                       └─ as_gui_core ─ as_gui_qt ─ (optional) as_renderer_vulkan
         └─ as_renderer_core ─ (linked by gui_core / renderer_vulkan, not by cli)
```

Implementation notes:
- `as_unity_bundles` depends on `as_unity_serialized`; `as_unity_serialized` never depends on bundles.
- `as_exporter` depends on asset/processing modules; `as_assets` never depends on `as_exporter`.
- Tests (`tests/`, GoogleTest) link individual targets; benchmarks (`benchmarks/`) link release-only targets.
- Optional features are CMake options (`AS_BUILD_GUI`, `AS_BUILD_RENDERER`, `AS_USE_IO_URING`,
  shader/backend toggles) so every phase remains independently buildable.

## 4. Zero-Qt / Zero-Vulkan Core Rule

1. Only `as_gui_qt` may link `Qt6::Widgets` (via Qt6 Core/Gui transitively).
2. Only `as_renderer_vulkan` may include `<vulkan/...>` headers or link/load the Vulkan loader;
   `as_gui_qt` links it only for preview. `as_cli`, `as_exporter`, and all parsing targets never
   link the renderer or Vulkan.
3. CI/build gates: configure with `-DAS_BUILD_GUI=OFF -DAS_BUILD_RENDERER=OFF` must build and run
   CLI/tests; a link-audit check rejects Qt/Vulkan in the dependency closure of non-GUI targets.
4. No WinForms, Avalonia, .NET, or Windows-only UI API in the codebase; platform code lives under
   `src/platform/{linux,windows,macos}` behind `as_core`/`as_io` interfaces.

## 5. Comparison with the Old C# Solution

`../ref-linux-port/AssetStudio.sln` contains nine projects; the C++ rewrite maps them as follows:

| Old C# project | Role in ref-linux-port | C++ target(s) |
| --- | --- | --- |
| `AssetStudio` | Core readers/parsers, SerializedFile, bundles, TypeTree/TPK, crypto, YAML, embedded LZ4/Brotli/7zip | `as_core`, `as_io`, `as_compression`, `as_unity_versions`, `as_unity_typetree`, `as_unity_serialized`, `as_unity_objects`, `as_unity_bundles`, `as_assets` |
| `AssetStudio.Utility` | Converters (texture/mesh/audio/shader/TerrainData), glTF exporter, FBX wrapper calls, Mono.Cecil/Cecil tools, ACL, FMOD binding, CSspv/SMOL-V | `as_texture`, `as_mesh`, `as_audio`, `as_shader`, `as_exporter` (plus migration of Mono/SerializeReference support into `as_assets`/`as_unity_objects`) |
| `AssetStudio.PInvoke` | Native library preloading and OS path/extension resolution | `as_io` + `src/platform/*` dynamic-library abstraction |
| `AssetStudio.FBXWrapper` | C# P/Invoke wrapper around FBX native exporter | `as_exporter` optional FBX adapter (license/platform review; glTF/GLB preferred) |
| `AssetStudio.FBXNative` | C++ FBX SDK 2020.3.7 native exporter | Not carried as-is; optional FBX adapter in `as_exporter` after review |
| `AssetStudio.CLI` | Command-line front end, filters, exporters, AssetMap/UnityCN options | `as_cli` |
| `AssetStudio.Avalonia` | Linux GUI, Vulkan/software mesh preview, shader preview, animation/video/audio preview | `as_gui_core`, `as_gui_qt`, `as_renderer_core`, `as_renderer_vulkan` |
| `AssetStudio.GUI` | Windows-only WinForms GUI | Not ported; parity delivered by `as_gui_qt` |
| `AssetStudio.Tests` | xUnit tests (file formats, shaders, models, memory, fixtures) | `tests/` GoogleTest targets + `testdata/` corpus |

## 6. Cross-Cutting Design Constraints

- **I/O & export performance:** tiered reads (`<64 KiB` reusable buffers vs mmap/sequential for
  larger files), `fadvise`/`MADV_DONTNEED` hints, bounded FD cache, bounded producer-consumer
  export pipeline, pass-through for untranscoded assets, directory cache, `skip-existing`,
  and `fast`/`balanced`/`small` presets (`REWRITE_PLAN.md` §5.5).
- **Threading:** shared bounded thread pools split CPU decode/encode from I/O, cancellable tasks,
  progress reporting, no unbounded thread creation, memory-budgeted large jobs.
- **SIMD:** scalar fallback plus SSE4.2/AVX2/NEON behind runtime CPU detection for measured
  bottlenecks, each with correctness tests.
- **Platform abstraction:** Linux first; Windows/macOS backends implement the same `as_io` /
  `as_platform` interfaces (no Linux-only API assumed elsewhere). macOS rendering via MoltenVK
  with device/extension checks.

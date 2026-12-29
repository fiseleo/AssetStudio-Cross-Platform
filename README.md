# AssetStudio Native

Cross-platform **C++23** Unity asset browser, inspector, headless Vulkan renderer, and high-throughput exporter — rewritten from the ground up with zero .NET dependency.

## Highlights

- **Zero-dependency core**: Modular C++23 libraries (`core`, `io`, `compression`, `unity`, `texture`, `mesh`, `audio`, `shader`, `exporter`, `gui_core`, `renderer_core`) with no Qt or Vulkan dependency.
- **High-throughput tiered I/O & bounded memory**: `< 64 KiB` direct reads with thread-local buffers, `mmap`/`MADV_DONTNEED` for large files, bounded LRU FD cache, separate CPU/IO thread pools, `MemoryBudget`-driven backpressure, directory cache, conflict tracking, and pass-through export.
- **Unity 2.x – 6000.7 support**: UnityFS v6–v8 (lazy block decompression + bounded LRU cache), UnityRaw, UnityWeb, WebFile, split files, SerializedFile v5–v26, TypeTree blobs, Addressables `catalog.json` / binary catalogs, and real-world Unity 6000.x bundles.
- **Asset processing**: Texture2D (RGBA/ARGB/BGRA/RGB24/R8/RGB565/RGBA4444/Float/Half/BC1–BC5/BC7/ETC1/ETC2/ASTC 4x4–12x12) with SSE4.2/AVX2/Scalar SIMD ops, Cubemap horizontal-cross, Texture2DArray/Texture3D slices, Sprite extraction, fast `libdeflate` PNG presets (`fast`/`balanced`/`small`), BMP/TGA/DDS, Mesh decoding + OBJ / glTF 2.0 / GLB, Audio WAV/FSB5, and Shader dumps.
- **Native CLI**: `inspect`, `list`, `export`, and `benchmark` with JSON output and `--catalog`, `--export-preset`, `--skip-existing`, `--threads`, `--io-threads`, `--memory-limit`, and `--low-priority`.
- **Qt 6 Widgets GUI** (`assetstudio-gui`): Virtualized `QAbstractItemModel` table (verified with 200,001 rows), Scene Hierarchy tree, Inspector, TypeTree & paged Hex/JSON Dump Viewer, Preview, Task Manager, Log Viewer, Export/Settings dialogs, Light/Dark/System themes, and `en_US` / `zh_TW` / `ja_JP` localization. Conditionally built when Qt 6 is present (`-DASSETSTUDIO_ENABLE_GUI=AUTO|ON|OFF`).
- **Decoupled Vulkan Offscreen Renderer**: Uses `Vulkan-Headers` + dynamic `dlopen("libvulkan.so.1")` loader (no link-time `libvulkan` dependency), embedded SPIR-V 1.0 shaders, OrbitCamera, skeletal animation playback, MSAA resolve, and Lit/Unlit/Wireframe/Normals/UV/Texture2D modes — verified on Mesa lavapipe with Khronos Validation & Synchronization Validation (0 errors).

## Quick Build & Verify

```bash
# Full Debug ASan/UBSan + CTest (parallel, Qt offscreen, lavapipe Vulkan) + Release build
./scripts/verify.sh --release

# Or configure manually with Ninja presets
cmake --preset release
cmake --build build-release
```

Optional feature flags:
- `-DASSETSTUDIO_ENABLE_GUI=AUTO|ON|OFF`
- `-DASSETSTUDIO_ENABLE_VULKAN=AUTO|ON|OFF`
- `-DASSETSTUDIO_ENABLE_IO_URING=AUTO|ON|OFF`
- `-DASSETSTUDIO_ENABLE_SANITIZERS=ON|OFF`
- `-DASSETSTUDIO_BUILD_TESTS=ON|OFF`

## CLI Quickstart

```bash
# Inspect bundle headers, blocks, directory nodes, and SerializedFiles
./build-release/assetstudio inspect ./assets --json

# List assets with filtering & optional Addressables catalog
./build-release/assetstudio list ./assets --type Texture2D --catalog ./catalog.json --limit 50

# High-speed bounded-memory batch export
./build-release/assetstudio export ./assets --output ./export \
  --export-preset balanced --skip-existing --threads 8 --io-threads 2 --memory-limit 512M

# Built-in benchmark
./build-release/assetstudio benchmark ./assets --json
# Or full multi-scenario suite
./benchmarks/run_benchmarks.sh ./build-release/assetstudio
```

## Real Benchmark Snapshot

Measured on Intel Xeon E5-2696 v3 (36 CPUs, 45 GiB RAM, GCC 15.2.0 `-O3 -march=native`):
- **Cold start**: `2.38 ms` median
- **10,000 small files scan & index**: `586.55 ms` (`17,048.8 files/sec`, `13.0 MiB` Peak RSS)
- **Real UnityFS v8 bundle load (`testdata/local`, 39,691 objects)**: `342.57 ms` (`66.4 MiB` Peak RSS)
- **Real batch export (`testdata/local`, 39,691 objects)**: `1.03 s` (`38,487.9 files/sec`, `67.3 MiB` Peak RSS)
- **Incremental `--skip-existing` 2nd pass (39,691 objects)**: `311.24 ms` (`0 B` read / `0 B` written)

See full tables and methodology in [BENCHMARKS.md](BENCHMARKS.md).

## Documentation

- [PROGRESS.md](PROGRESS.md) — Phase 0–7 status, acceptance summary, and test results
- [BENCHMARKS.md](BENCHMARKS.md) — Reproducible hardware benchmark results
- [docs/ARCHITECTURE.md](docs/ARCHITECTURE.md) — Modular C++23 architecture & CMake target DAG
- [docs/MIGRATION.md](docs/MIGRATION.md) — Feature inventory & C# → C++ mapping from `linux-port`
- [docs/COMPATIBILITY.md](docs/COMPATIBILITY.md) — Unity 2.x–6000.7 format compatibility matrix
- [docs/UPSTREAM_CHANGES.md](docs/UPSTREAM_CHANGES.md) — Tracked Unity 6000.x fixes & format updates
- [docs/USER_GUIDE.md](docs/USER_GUIDE.md) — Building, CLI, GUI, tuning, and troubleshooting
- [docs/ROADMAP.md](docs/ROADMAP.md) — Phase 0–7 milestones & acceptance gates
- [docs/THIRD_PARTY_LICENSES.md](docs/THIRD_PARTY_LICENSES.md) — Dependency versions & SPDX license inventory

## License

MIT License — see [LICENSE](LICENSE) and [docs/THIRD_PARTY_LICENSES.md](docs/THIRD_PARTY_LICENSES.md).

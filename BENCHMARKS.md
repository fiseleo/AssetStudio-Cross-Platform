# AssetStudio Native — Benchmarks

> **Rule**: Only real, reproducible measurements recorded on actual hardware belong in this file. Never commit placeholder or estimated performance numbers.

## Test Environment

- **Date measured**: 2026-12-30 (UTC `2026-12-29T21:12Z`)
- **CPU**: Intel(R) Xeon(R) CPU E5-2696 v3 @ 2.30GHz (36 logical CPUs)
- **RAM**: 45 GiB DDR4
- **OS**: Linux x86_64
- **Compiler / Flags**: GCC 15.2.0 (`-O3 -DNDEBUG -std=c++23 -march=native` Release via Ninja + ccache)
- **Binary**: `./build-release/assetstudio`
- **Command**: `./benchmarks/run_benchmarks.sh ./build-release/assetstudio`

## Results

### Benchmark 1: Cold start (`assetstudio --help`)

| Metric | Value |
| --- | ---: |
| Median of 5 runs (ms) | 2.38 |
| Min (ms) | 2.36 |
| Max (ms) | 4.09 |

### Benchmark 2: Synthetic 10,000 small-file scan & index (`< 4 KiB` nested tree)

| Metric | Value |
| --- | ---: |
| Files | 10,000 |
| Indexed objects | 10,000 |
| Wall time (ms) | 586.55 |
| Files/sec | 17,048.8 |
| Peak RSS (MiB) | 13.0 |

### Benchmark 3: Real dataset load & list

| Dataset | Wall time (ms) | Objects | Peak RSS (MiB) |
| --- | ---: | ---: | ---: |
| `testdata/AssetBundles` | 703.34 | 887 | 20.4 |
| `testdata/PlayerWithTypeTreesV26` | 11.80 | 503 | 13.0 |
| `testdata/local` (5 UnityFS v8 bundles) | 342.57 | 39,691 | 66.4 |

### Benchmark 4: Batch export matrix

| Dataset | Scenario | Wall time (ms) | Exported | Skipped | Failed | Files/sec | Peak RSS (MiB) | Read bytes | Write bytes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `testdata/AssetBundles` | preset `fast` | 2,403.98 | 879 | 0 | 8 | 365.6 | 296.5 | 16,082,325 | 60,487,636 |
| `testdata/AssetBundles` | preset `balanced` | 2,366.12 | 879 | 0 | 8 | 371.5 | 340.1 | 16,082,325 | 58,399,778 |
| `testdata/AssetBundles` | preset `small` | 6,946.54 | 879 | 0 | 8 | 126.5 | 413.3 | 16,082,325 | 57,766,471 |
| `testdata/AssetBundles` | `--skip-existing` (2nd pass) | 703.53 | 0 | 879 | 8 | 0.0 | 29.3 | 0 | 0 |
| `testdata/AssetBundles` | normal | 2,215.91 | 879 | 0 | 8 | 396.7 | 348.5 | 16,082,325 | 58,399,778 |
| `testdata/AssetBundles` | `--low-priority` | 2,312.18 | 879 | 0 | 8 | 380.2 | 354.4 | 16,082,325 | 58,399,778 |
| `testdata/AssetBundles` | `--memory-limit 64M` | 3,645.05 | 879 | 0 | 8 | 241.1 | 191.9 | 16,082,325 | 58,399,778 |
| `testdata/AssetBundles` | `--memory-limit 512M` | 2,198.21 | 879 | 0 | 8 | 399.9 | 345.3 | 16,082,325 | 58,399,778 |
| `testdata/local` | preset `fast` | 1,087.43 | 39,691 | 0 | 0 | 36,499.7 | 66.7 | 16,733,860 | 16,733,860 |
| `testdata/local` | preset `balanced` | 1,031.26 | 39,691 | 0 | 0 | 38,487.9 | 67.3 | 16,733,860 | 16,733,860 |
| `testdata/local` | preset `small` | 1,050.39 | 39,691 | 0 | 0 | 37,786.8 | 67.3 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--skip-existing` (2nd pass) | 311.24 | 0 | 39,691 | 0 | 0.0 | 66.3 | 0 | 0 |
| `testdata/local` | normal | 1,101.38 | 39,691 | 0 | 0 | 36,037.5 | 67.4 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--low-priority` | 1,106.40 | 39,691 | 0 | 0 | 35,874.1 | 66.3 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--memory-limit 64M` | 1,079.92 | 39,691 | 0 | 0 | 36,753.7 | 67.9 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--memory-limit 512M` | 1,092.84 | 39,691 | 0 | 0 | 36,319.0 | 67.6 | 16,733,860 | 16,733,860 |

## Key Observations

- **10k small files**: 17,048.8 files/sec in 586.6 ms with only **13.0 MiB Peak RSS** (tiered direct-read path avoids `mmap` VMA thrashing).
- **Zero-copy / Pass-Through parity**: `testdata/local` exports 39,691 assets in **1.03 s** (**38,487.9 files/sec**) at **67.3 MiB Peak RSS** with exact `16,733,860` read bytes == `16,733,860` write bytes (no amplification).
- **Incremental `--skip-existing`**: skips all 39,691 local assets in **311.2 ms** and all 879 `AssetBundles` assets in **703.5 ms** with **0 bytes read and 0 bytes written**.
- **Bounded memory backpressure**: tightening `--memory-limit` from `512M` to `64M` on `AssetBundles` cuts Peak RSS from **345.3 MiB → 191.9 MiB** (−44%).
- **Preset trade-off**: `balanced` achieves ~99% of `fast` speed while shrinking PNG output vs `fast`; `small` (libdeflate level 12 + Paeth) takes ~2.9× longer for ~1.1% further reduction on `AssetBundles`.
- **Known gap**: the 8 failures in `testdata/AssetBundles` are BC6H cubemaps not yet supported by `TextureDecoder` (isolated cleanly without aborting the batch).
- **Reference C# baseline**: not measured on this host (no `.NET` runtime installed); add side-by-side comparison once `linux-port` binary is benchmarked on the same hardware.

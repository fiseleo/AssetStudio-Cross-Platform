# AssetStudio Native — Benchmarks

> **Rule**: Only real, reproducible measurements recorded on actual hardware belong in this file. Never commit placeholder or estimated performance numbers.

## Test Environment

- **Date measured**: 2026-12-30
- **CPU**: Intel(R) Xeon(R) CPU E5-2696 v3 @ 2.30GHz (36 logical CPUs)
- **RAM**: 45 GiB DDR4
- **OS**: Linux x86_64
- **Compiler / Flags**: GCC 15.2.0 (`-O3 -DNDEBUG -std=c++23 -march=native` Release via Ninja + ccache)
- **Binary**: `./build-release/assetstudio`
- **Command**: `./benchmarks/run_benchmarks.sh ./build-release/assetstudio`
- **Reference C# baseline**: `../ref-linux-port` `AssetStudio.CLI` on .NET SDK 8.0.424 (`~/.dotnet/dotnet`), built offline from the local NuGet cache into a temporary directory without modifying `../ref-linux-port`

## Results

### Benchmark 1: Cold start (`assetstudio --help`)

| Metric | Value |
| --- | ---: |
| Median of 5 runs (ms) | 2.65 |
| Min (ms) | 2.18 |
| Max (ms) | 4.05 |

### Benchmark 2: Synthetic 10,000 small-file scan & index (`< 4 KiB` nested tree)

| Metric | Value |
| --- | ---: |
| Files | 10,000 |
| Indexed objects | 10,000 |
| Wall time (ms) | 409.34 |
| Files/sec | 24,429.6 |
| Peak RSS (MiB) | 12.9 |

### Benchmark 3: Real dataset load & list

| Dataset | Wall time (ms) | Objects | Peak RSS (MiB) |
| --- | ---: | ---: | ---: |
| `testdata/AssetBundles` | 650.24 | 887 | 21.4 |
| `testdata/PlayerWithTypeTreesV26` | 10.73 | 503 | 13.0 |
| `testdata/local` (5 UnityFS v8 bundles) | 250.13 | 39,691 | 66.7 |

### Benchmark 4: Batch export matrix

| Dataset | Scenario | Wall time (ms) | Exported | Skipped | Failed | Files/sec | Peak RSS (MiB) | Read bytes | Write bytes |
| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `testdata/AssetBundles` | preset `fast` | 1,475.37 | 887 | 0 | 0 | 601.2 | 272.7 | 17,133,669 | 60,720,972 |
| `testdata/AssetBundles` | preset `balanced` | 1,650.43 | 887 | 0 | 0 | 537.4 | 316.7 | 17,133,669 | 58,592,074 |
| `testdata/AssetBundles` | preset `small` | 6,157.84 | 887 | 0 | 0 | 144.0 | 441.4 | 17,133,669 | 57,899,991 |
| `testdata/AssetBundles` | `--skip-existing` (2nd pass) | 600.59 | 0 | 887 | 0 | 0.0 | 24.9 | 0 | 0 |
| `testdata/AssetBundles` | normal | 1,655.24 | 887 | 0 | 0 | 535.9 | 339.6 | 17,133,669 | 58,592,074 |
| `testdata/AssetBundles` | `--low-priority` | 1,658.89 | 887 | 0 | 0 | 534.7 | 311.1 | 17,133,669 | 58,592,074 |
| `testdata/AssetBundles` | `--memory-limit 64M` | 3,080.63 | 887 | 0 | 0 | 287.9 | 172.8 | 17,133,669 | 58,592,074 |
| `testdata/AssetBundles` | `--memory-limit 512M` | 1,657.22 | 887 | 0 | 0 | 535.2 | 297.6 | 17,133,669 | 58,592,074 |
| `testdata/local` | preset `fast` | 958.68 | 39,691 | 0 | 0 | 41,401.5 | 67.0 | 16,733,860 | 16,733,860 |
| `testdata/local` | preset `balanced` | 975.03 | 39,691 | 0 | 0 | 40,707.6 | 66.5 | 16,733,860 | 16,733,860 |
| `testdata/local` | preset `small` | 953.30 | 39,691 | 0 | 0 | 41,635.5 | 68.2 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--skip-existing` (2nd pass) | 282.67 | 0 | 39,691 | 0 | 0.0 | 66.8 | 0 | 0 |
| `testdata/local` | normal | 994.24 | 39,691 | 0 | 0 | 39,920.9 | 66.8 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--low-priority` | 995.45 | 39,691 | 0 | 0 | 39,872.4 | 68.7 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--memory-limit 64M` | 967.13 | 39,691 | 0 | 0 | 41,040.1 | 67.2 | 16,733,860 | 16,733,860 |
| `testdata/local` | `--memory-limit 512M` | 998.91 | 39,691 | 0 | 0 | 39,734.3 | 67.7 | 16,733,860 | 16,733,860 |

### Same-Host Comparison: C++23 vs C# `ref-linux-port` `AssetStudio.CLI`

Measured 2026-12-30 on the same host; the C# CLI was built offline from the local NuGet cache into a temporary directory without modifying `../ref-linux-port`. Both implementations run cleanly offline on this host.

#### Cold start (`--help`, median of 5, per-child `os.wait4` `ru_maxrss`)

| Implementation | Median (ms) | Min (ms) | Max (ms) | Peak RSS (MiB) |
| --- | ---: | ---: | ---: | ---: |
| C# `AssetStudio.CLI` (.NET 8.0.424) | 217.37 | 208.52 | 220.63 | 47.4 |
| C++23 `assetstudio` (Release) | 2.96 | 2.77 | 3.62 | 15.2 |

C++23 is **~73× faster** to start with **3.1× lower Peak RSS**.

#### `testdata/AssetBundles` (`--game Normal --silent` vs export `--json`)

| Implementation | Wall time (ms) | Result | Peak RSS (MiB) | Details |
| --- | ---: | --- | ---: | --- |
| C# `AssetStudio.CLI` | 3,660.00 | 33 files on disk | 201.6 | stdout tail: 24 assets skipped / not extractable |
| C++23 `assetstudio` | 1,554.96 (982.50 internal export) | 887 exported / 0 failed | 314.9 (or 172.8 with `--memory-limit 64M`) | Includes BC6H cubemaps & pass-through raw objects; 17,133,669 B read / 58,592,074 B written |

#### `testdata/local` (5 UnityFS v8 bundles, 39,691 objects)

| Implementation | Wall time (ms) | Result | Peak RSS (MiB) | Details |
| --- | ---: | --- | ---: | --- |
| C# `AssetStudio.CLI` | 1,454.20 | 789 files on disk | 159.4 | MonoBehaviour + dependent assets per default CLI filter |
| C++23 `assetstudio` | 902.95 (767.48 internal export) | 39,691 exported / 0 failed | 68.9 | Pass-through, exact 16,733,860 B read == written |

**Methodological note**: Export scopes differ by default. The C# CLI filters to extractable/default asset types and logs per-asset lines even with `--silent`, whereas C++23 exports all indexed objects including pass-through raw objects. The "files on disk" vs "exported" counts therefore measure different outputs, and wall times are not a like-for-like comparison of identical work. Both run cleanly offline on this host.

## Key Observations

- **10k small files**: 24,429.6 files/sec in 409.34 ms with only **12.9 MiB Peak RSS** (tiered direct-read path avoids `mmap` VMA thrashing).
- **Zero-copy / Pass-Through parity**: `testdata/local` exports 39,691 assets in **953.30–998.91 ms** (**39,734.3–41,635.5 files/sec**) at **66.5–68.7 MiB Peak RSS** with exact `16,733,860` B read == `16,733,860` B written (no amplification).
- **Incremental `--skip-existing`**: skips all 39,691 local assets in **282.67 ms** and all 887 `AssetBundles` assets in **600.59 ms** with **0 B read and 0 B written**.
- **Bounded memory backpressure**: on `testdata/AssetBundles`, `--memory-limit 64M` cuts Peak RSS from **339.6 MiB** (normal) → **172.8 MiB** (**−49%**) while still exporting **887** with **0 failed**.
- **All `testdata/AssetBundles` exports complete**: all 8 scenarios export **887**, skip **0**, fail **0** (BC6H cubemaps and pass-through raw objects included).
- **Preset trade-off**: `fast`/`balanced` finish in **1,475.37–1,650.43 ms**; `small` takes **6,157.84 ms** for the smallest output (**57,899,991 B** vs **58,592,074 B** for `balanced` and **60,720,972 B** for `fast`).
- **Same-host C# baseline**: C++23 cold start **2.96 ms** vs C# **217.37 ms** (~73× faster, **15.2 MiB** vs **47.4 MiB** RSS); C++23 exports `AssetBundles` in **1,554.96 ms** vs C# **3,660.00 ms** and `testdata/local` in **902.95 ms** vs C# **1,454.20 ms** (see scope note above).

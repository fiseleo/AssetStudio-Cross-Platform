# AssetStudio Native — Benchmarks

> **Rule**: Only real, reproducible measurements recorded on actual hardware belong in this file. Never commit placeholder or estimated performance numbers.

## Test Environment

- **CPU**: Intel(R) Xeon(R) CPU E5-2696 v3 @ 2.30GHz (36 logical CPUs)
- **RAM**: 45 GiB DDR4
- **OS**: Linux x86_64
- **Compiler**: GCC 15.2.0 (`-O3` Release)
- **Reference C# baseline**: `../ref-linux-port` (branch `linux-port`)

## Measurement Methodology

1. **Cold start time**: `assetstudio --help` / `assetstudio inspect` wall-clock startup (median of 5 runs).
2. **10,000+ small file scan & index**: synthetic nested tree of tiny files (`< 64 KiB`), measuring wall-clock time, `files/sec`, and Peak RSS (`VmHWM` / `getrusage`).
3. **Real bundle load & list**: `./testdata` and `./testdata/local/*.bundle`, measuring parse time, object count, and Peak RSS.
4. **Bounded Pipeline Batch Export**:
   - Preset comparison: `fast` vs `balanced` vs `small`
   - Incremental rerun: `--skip-existing` (2nd pass)
   - Priority mode: normal vs `--low-priority`
   - Memory budget scaling: `--memory-limit 64M` vs `512M`
   - Metrics: Wall-Clock Time, `files/sec`, Peak RSS, `/proc/self/io` `read_bytes` & `write_bytes` (verifying no redundant reads/write amplification).

## Results

_Pending Phase 6 Release benchmark execution._

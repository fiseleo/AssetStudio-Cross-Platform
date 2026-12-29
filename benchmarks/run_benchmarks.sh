#!/usr/bin/env bash
# AssetStudio Native Phase 6 reproducible benchmark harness.
#
# Usage: benchmarks/run_benchmarks.sh [path/to/assetstudio]
# Prints Markdown result tables to stdout and uses only temporary scratch
# directories (removed on exit).
set -euo pipefail
export LC_ALL=C

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
if [[ $# -ge 1 ]]; then
    BIN="$1"
    if [[ "$BIN" != /* && -e "$ROOT/$BIN" ]]; then
        BIN="$ROOT/$BIN"
    fi
else
    BIN="$ROOT/build-release/assetstudio"
fi
if [[ ! -x "$BIN" ]]; then
    echo "run_benchmarks.sh: executable not found: $BIN" >&2
    exit 1
fi
BIN="$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")"
cd "$ROOT"

TMP_ROOT="$(mktemp -d "${TMPDIR:-/tmp}/assetstudio-bench.XXXXXX")"
cleanup() {
    rm -rf "$TMP_ROOT"
}
trap cleanup EXIT INT TERM

cat > "$TMP_ROOT/measure.py" <<'PY'
import json
import os
import resource
import statistics
import subprocess
import sys
import time


def rss_mib():
    value = resource.getrusage(resource.RUSAGE_CHILDREN).ru_maxrss
    if sys.platform == "darwin":
        return value / (1024.0 * 1024.0)
    return value / 1024.0


def run(cmd, capture=True):
    start = time.perf_counter()
    proc = subprocess.run(
        cmd,
        stdout=subprocess.PIPE if capture else subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    wall_ms = (time.perf_counter() - start) * 1000.0
    return proc, wall_ms


mode = sys.argv[1]
binary = sys.argv[2]
args = sys.argv[3:]

if mode == "cold":
    times = []
    for _ in range(5):
        _, wall = run([binary, "--help"], capture=False)
        times.append(wall)
    times.sort()
    print(f"{statistics.median(times):.2f}\t{times[0]:.2f}\t{times[-1]:.2f}")
elif mode == "list":
    proc, wall = run([binary, "list"] + args)
    if proc.returncode != 0:
        sys.stderr.write(f"list failed ({proc.returncode})\n")
        sys.exit(1)
    try:
        data = json.loads(proc.stdout.decode("utf-8"))
        objects = len(data) if isinstance(data, list) else 0
    except Exception:
        objects = 0
    print(f"{wall:.2f}\t{objects}\t{rss_mib():.1f}")
elif mode == "export":
    proc, wall = run([binary] + args)
    text = proc.stdout.decode("utf-8", errors="replace").strip()
    if not text:
        sys.stderr.write(f"export produced no JSON output (status {proc.returncode})\n")
        sys.exit(1)
    try:
        data = json.loads(text.splitlines()[-1])
    except Exception as exc:
        sys.stderr.write(f"cannot parse export JSON: {exc}\n")
        sys.exit(1)
    exported = int(data.get("exported", 0))
    skipped = int(data.get("skipped", 0))
    failed = int(data.get("failed", 0))
    bytes_read = int(data.get("bytes_read", 0))
    bytes_written = int(data.get("bytes_written", 0))
    fps = exported * 1000.0 / wall if wall > 0 else 0.0
    print(
        f"{wall:.2f}\t{exported}\t{skipped}\t{failed}\t{fps:.1f}\t"
        f"{rss_mib():.1f}\t{bytes_read}\t{bytes_written}"
    )
else:
    sys.stderr.write(f"unknown mode: {mode}\n")
    sys.exit(2)
PY

write_synthetic_tree() {
    local target="$1"
    python3 - "$target" <<'PY'
import os
import struct
import sys

root = sys.argv[1]


def pad(buf, alignment):
    while len(buf) % alignment:
        buf.append(0)


def build_serialized(version, object_name):
    name = object_name.encode()
    obj = bytearray(struct.pack("<I", len(name)) + name)
    pad(obj, 4)
    metadata = bytearray()
    metadata += version.encode() + b"\0"
    metadata += struct.pack("<i", 5)  # target platform
    metadata += b"\0"  # enable type tree
    metadata += struct.pack("<I", 1)
    metadata += struct.pack("<i", 49) + b"\0" + struct.pack("<h", -1)
    metadata += b"\0" * 16
    metadata += struct.pack("<I", 1)
    pad(metadata, 4)
    metadata += struct.pack("<qIIi", 1, 0, len(obj), 0)
    metadata += struct.pack("<I", 0) + struct.pack("<I", 0) + b"\0"
    data_offset = (20 + len(metadata) + 15) & ~15
    file_size = data_offset + len(obj)
    out = bytearray(struct.pack(">IIII", len(metadata), file_size, 17, data_offset))
    out += b"\0" * 4
    out += metadata
    out += b"\0" * (data_offset - len(out))
    out += obj
    return bytes(out)


template_version = "2019.4.0f1"
for group in range(10):
    for bucket in range(10):
        directory = os.path.join(root, f"group_{group:02d}", f"bucket_{bucket:02d}")
        os.makedirs(directory, exist_ok=True)
        for index in range(100):
            number = (group * 10 + bucket) * 100 + index
            path = os.path.join(directory, f"asset_{number:05d}.assets")
            with open(path, "wb") as handle:
                handle.write(build_serialized(template_version, f"Asset_{number}"))
PY
}

echo "## Benchmark 1: Cold start"
read -r COLD_MEDIAN COLD_MIN COLD_MAX < <(
    python3 "$TMP_ROOT/measure.py" cold "$BIN"
)
printf '| Metric | Value |\n| --- | ---: |\n'
printf '| Median of 5 runs (ms) | %s |\n' "$COLD_MEDIAN"
printf '| Min (ms) | %s |\n' "$COLD_MIN"
printf '| Max (ms) | %s |\n\n' "$COLD_MAX"

echo "## Benchmark 2: Synthetic 10,000 small-file scan/index"
SCAN_DIR="$TMP_ROOT/scan-10000"
mkdir -p "$SCAN_DIR"
write_synthetic_tree "$SCAN_DIR"
read -r SCAN_WALL SCAN_OBJECTS SCAN_RSS < <(
    python3 "$TMP_ROOT/measure.py" list "$BIN" "$SCAN_DIR" --json
)
SCAN_FPS="$(awk -v n=10000 -v ms="$SCAN_WALL" 'BEGIN { if (ms > 0) printf "%.1f", n * 1000 / ms; else print "0.0" }')"
printf '| Metric | Value |\n| --- | ---: |\n'
printf '| Files | 10000 |\n'
printf '| Indexed objects | %s |\n' "$SCAN_OBJECTS"
printf '| Wall time (ms) | %s |\n' "$SCAN_WALL"
printf '| Files/sec | %s |\n' "$SCAN_FPS"
printf '| Peak RSS (MiB) | %s |\n\n' "$SCAN_RSS"
rm -rf "$SCAN_DIR"

echo "## Benchmark 3: Real dataset load & list"
printf '| Dataset | Wall time (ms) | Objects | Peak RSS (MiB) |\n'
printf '| --- | ---: | ---: | ---: |\n'
DATASETS=(testdata/AssetBundles testdata/PlayerWithTypeTreesV26)
if [[ -d testdata/local ]]; then
    DATASETS+=(testdata/local)
fi
for dataset in "${DATASETS[@]}"; do
    if [[ ! -e "$dataset" ]]; then
        continue
    fi
    read -r WALL OBJECTS RSS < <(
        python3 "$TMP_ROOT/measure.py" list "$BIN" "$dataset" --json
    )
    printf '| %s | %s | %s | %s |\n' "$dataset" "$WALL" "$OBJECTS" "$RSS"
done
printf '\n'

echo "## Benchmark 4: Batch export matrix"
MATRIX_DATASETS=(testdata/AssetBundles)
if [[ -d testdata/local ]]; then
    MATRIX_DATASETS+=(testdata/local)
fi
printf '| Dataset | Scenario | Wall time (ms) | Exported | Skipped | Failed | Files/sec | Peak RSS (MiB) | Read bytes | Write bytes |\n'
printf '| --- | --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |\n'
run_export_row() {
    local dataset="$1"
    local scenario="$2"
    local outdir="$3"
    shift 3
    local row
    row="$(python3 "$TMP_ROOT/measure.py" export "$BIN" export "$dataset" \
        --output "$outdir" --json "$@")"
    local wall exported skipped failed fps rss read_bytes write_bytes
    IFS=$'\t' read -r wall exported skipped failed fps rss read_bytes write_bytes <<< "$row"
    printf '| %s | %s | %s | %s | %s | %s | %s | %s | %s | %s |\n' \
        "$dataset" "$scenario" "$wall" "$exported" "$skipped" "$failed" \
        "$fps" "$rss" "$read_bytes" "$write_bytes"
}
for dataset in "${MATRIX_DATASETS[@]}"; do
    if [[ ! -e "$dataset" ]]; then
        continue
    fi
    BASE="$TMP_ROOT/export/$(basename "$dataset")"
    mkdir -p "$BASE"
    run_export_row "$dataset" "preset fast" "$BASE/fast" --export-preset fast
    run_export_row "$dataset" "preset balanced" "$BASE/balanced" --export-preset balanced
    run_export_row "$dataset" "preset small" "$BASE/small" --export-preset small
    run_export_row "$dataset" "skip-existing (2nd pass)" "$BASE/balanced" \
        --export-preset balanced --skip-existing
    run_export_row "$dataset" "normal" "$BASE/normal" --memory-limit 512M
    run_export_row "$dataset" "low-priority" "$BASE/low-priority" \
        --memory-limit 512M --low-priority
    run_export_row "$dataset" "memory-limit 64M" "$BASE/mem64" --memory-limit 64M
    run_export_row "$dataset" "memory-limit 512M" "$BASE/mem512" --memory-limit 512M
    rm -rf "$BASE"
done

#!/usr/bin/env bash
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

CONFIG_HTM=""
OUT_IMG="$SCRIPT_DIR/disk.img"

while [[ $# -gt 0 ]]; do
    case "$1" in
        --config-htm)
            CONFIG_HTM="$2"
            shift 2
            ;;
        --out)
            OUT_IMG="$2"
            shift 2
            ;;
        *)
            OUT_IMG="$1"
            shift
            ;;
    esac
done

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

if [[ -n "$CONFIG_HTM" ]]; then
    cp "$CONFIG_HTM" "$WORK_DIR/config.htm"
else
    python3 -B "$REPO_ROOT/webconfig/render.py" --out-dir "$WORK_DIR"
fi

TZ=UTC touch -d "1980-01-01T00:00:00Z" "$WORK_DIR/config.htm"

dd if=/dev/zero of="$WORK_DIR/fat.img" bs=1048576 count=2 status=none
mkfs.fat --invariant -F 12 -s 2 -R 1 -f 2 -r 112 -n DESKHOP -i 00000000 "$WORK_DIR/fat.img" >/dev/null
MTOOLS_SKIP_CHECK=1 TZ=UTC mcopy -o -m -i "$WORK_DIR/fat.img" "$WORK_DIR/config.htm" ::/config.htm

python3 - "$WORK_DIR/fat.img" <<'PY'
from pathlib import Path
import sys

fat_bytes = Path(sys.argv[1]).read_bytes()
assert len(fat_bytes) == 2097152, f"Expected 2097152-byte fat.img, got {len(fat_bytes)}"
assert not any(fat_bytes[65536:]), "Non-zero bytes found past 64 KB (65536 bytes) in fat.img"
PY

dd if="$WORK_DIR/fat.img" of="$WORK_DIR/disk.img" bs=512 count=128 status=none

cp "$WORK_DIR/disk.img" "$WORK_DIR/verify.img"
dd if=/dev/zero of="$WORK_DIR/verify.img" bs=512 seek=128 count=3968 conv=notrunc status=none
MTOOLS_SKIP_CHECK=1 TZ=UTC mtype -i "$WORK_DIR/verify.img" ::/config.htm > "$WORK_DIR/extracted.htm"

python3 - "$WORK_DIR/disk.img" "$WORK_DIR/config.htm" "$WORK_DIR/extracted.htm" <<'PY'
from pathlib import Path
import sys

disk_bytes = Path(sys.argv[1]).read_bytes()
expected = Path(sys.argv[2]).read_bytes()
actual = Path(sys.argv[3]).read_bytes()
assert len(disk_bytes) == 65536, f"Expected 65536-byte disk image, got {len(disk_bytes)}"
assert actual == expected, f"mtype verification mismatch ({len(actual)} vs {len(expected)} bytes)"
PY

mkdir -p "$(dirname "$OUT_IMG")"
cp "$WORK_DIR/disk.img" "$OUT_IMG"

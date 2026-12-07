#!/usr/bin/env bash
set -euo pipefail
cd -- "$(dirname -- "$0")"
for tool in mountpoint fusermount3 python3; do
    command -v "$tool" >/dev/null || { echo "Missing $tool" >&2; exit 1; }
done
[[ -x ./tinyfs ]] || { echo "Build tinyfs with make first" >&2; exit 1; }

tmp=$(mktemp -d)
mnt=$tmp/mnt
pid=
cleanup() {
    local status=$?
    trap - EXIT
    if mountpoint -q "$mnt"; then
        fusermount3 -u "$mnt" || fusermount3 -uz "$mnt" || status=1
    fi
    if [[ -n $pid ]]; then
        kill "$pid" 2>/dev/null || true
        wait "$pid" 2>/dev/null || true
    fi
    if (( status != 0 )) && [[ -f $tmp/log ]]; then cat "$tmp/log" >&2; fi
    rm -f -- "$tmp/log" "$tmp/input"
    rmdir -- "$mnt" "$tmp" || status=1
    exit "$status"
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
mkdir "$mnt"
./tinyfs -f "$mnt" >"$tmp/log" 2>&1 &
pid=$!
for ((i=0; i<100; i++)); do
    mountpoint -q "$mnt" && break
    kill -0 "$pid" 2>/dev/null || break
    sleep 0.05
done
mountpoint -q "$mnt" || { echo "TinyFS failed to mount" >&2; exit 1; }

entries=$(ls -A "$mnt")
[[ -z $entries ]]
touch "$mnt/empty"
[[ -f $mnt/empty && ! -s $mnt/empty ]]
printf 'A\0B\377CD' >"$tmp/input"
cp "$tmp/input" "$mnt/blob"
cmp "$tmp/input" "$mnt/blob"
python3 -I - "$mnt" <<'PY'
import errno
import os
import sys
from pathlib import Path

root = Path(sys.argv[1])
assert {p.name for p in root.iterdir()} == {"empty", "blob"}
blob = root / "blob"
with blob.open("r+b", buffering=0) as f:
    fd = f.fileno()
    assert os.pwrite(fd, b"xy", 2) == 2
    assert os.pread(fd, 10, 0) == b"A\0xyCD"
    assert os.pwrite(fd, b"!", 9) == 1
    assert os.pread(fd, 20, 0) == b"A\0xyCD\0\0\0!"
    assert os.pread(fd, 4, 10) == os.pread(fd, 4, 50) == b""
    f.truncate(3)
    assert blob.stat().st_size == 3 and blob.read_bytes() == b"A\0x"
    f.truncate(8)
    assert blob.read_bytes() == b"A\0x" + bytes(5)
try:
    blob.open("xb").close()
except FileExistsError:
    pass
else:
    raise AssertionError("exclusive create accepted an existing name")
try:
    (blob / "child").read_bytes()
except OSError as exc:
    assert exc.errno == errno.ENOTDIR
else:
    raise AssertionError("nested path succeeded")

# Opening an existing file for redirection must discard its old tail.
blob.write_bytes(b"Z")
assert blob.read_bytes() == b"Z"
with blob.open("ab", buffering=0) as append:
    append.seek(0)
    append.write(b"!")
assert blob.read_bytes() == b"Z!"

# Failed growth must leave both the file and the free-space count intact.
space = os.statvfs(root)
capacity = space.f_blocks * space.f_frsize
assert capacity == 64 * 1024 * 1024
with blob.open("r+b", buffering=0) as f:
    try:
        f.truncate(capacity + 1)
    except OSError as exc:
        assert exc.errno == errno.ENOSPC
    else:
        raise AssertionError("growth past filesystem capacity succeeded")
    assert blob.read_bytes() == b"Z!"
    assert os.statvfs(root).f_bfree == space.f_bfree
    blob.unlink()
    blob.write_bytes(b"replacement")
    assert f.read() == b"Z!"
    assert blob.read_bytes() == b"replacement"

# Content changes strip privilege bits while retaining normal permissions.
for operation in ("write", "truncate"):
    special = root / operation
    fd = os.open(special, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o6750)
    try:
        mode = os.fstat(fd).st_mode
        assert mode & 0o4000
        if operation == "write":
            os.write(fd, b"x")
        else:
            os.ftruncate(fd, 1)
        assert os.fstat(fd).st_mode & 0o7777 == mode & 0o777
    finally:
        os.close(fd)
        special.unlink()
PY
rm "$mnt/blob" "$mnt/empty"
entries=$(ls -A "$mnt")
[[ -z $entries ]]
if cat "$mnt/blob" >/dev/null 2>&1; then exit 1; fi
echo "TinyFS smoke checks passed"

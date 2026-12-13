"""Run with TuffThumb.exe and lamp_true.nbt from make_viewer_fixtures.py."""
import gzip
from pathlib import Path
from struct import pack
from subprocess import run
import sys
import tempfile
import zlib

exe = Path(sys.argv[1]).resolve()
sample = gzip.decompress(Path(sys.argv[2]).read_bytes())
mib = 1024 ** 2


def padded(size):
    base = sample[:-1] + b"\x07\x00\x03pad"
    n = size - len(base) - 5
    data = base + pack(">i", n) + bytes(n) + b"\x00"
    assert len(data) == size
    return data


def check(data, expected=None):
    file.write_bytes(data)
    proc = run([exe, "--scan", "--refresh", file], capture_output=True, encoding="utf-8")
    if expected is None:
        assert proc.returncode == 0 and "16 spp" in proc.stdout, proc
    else:
        assert proc.returncode == 1 and expected in proc.stderr, proc
    print(f"PASS {len(data)} bytes, {expected or 'rendered'}")


with tempfile.TemporaryDirectory() as tmp:
    file = Path(tmp) / "size.nbt"
    check(padded(10*mib))
    check(padded(10*mib+1), "input exceeds 10 MiB")
    check(gzip.compress(padded(50*mib), compresslevel=1))
    large = padded(50*mib+1)
    check(gzip.compress(large, compresslevel=1), "decoded data exceeds 50 MiB")
    check(zlib.compress(large, level=1), "decoded data exceeds 50 MiB")
    check(gzip.compress(large[:25*mib]) + gzip.compress(large[25*mib:]), "decoded data exceeds 50 MiB")

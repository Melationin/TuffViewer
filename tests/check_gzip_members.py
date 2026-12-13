"""Exercise desktop streaming across gzip members. Arguments: viewer_smoke.exe client.jar."""
import gzip
from pathlib import Path
from subprocess import run
import sys
import tempfile
import zlib

from make_viewer_fixtures import compound, end, number, sequence, tag, text


def vector(name, values):
    return compound(name, b"".join(tag(3, k, number(v)) for k, v in zip("xyz", values)))


def check(name, payload, ok=True):
    path = folder / (name + ".litematic")
    path.write_bytes(payload)
    result = run([sys.argv[1], path, sys.argv[2], "--inspect"], capture_output=True)
    if ok:
        assert result.returncode == 0 and b"Size 4x1x1" in result.stdout, (name, result.stdout, result.stderr)
    else:
        assert result.returncode != 0 and b"inflate failed" in result.stderr, (name, result.stderr)


palette = [text("Name", "minecraft:" + block) + end for block in ("air", "stone")]
region = vector("Position", (0, 0, 0)) + vector("Size", (4, 1, 1))
region += sequence("BlockStatePalette", palette) + tag(12, "BlockStates", number(1) + bytes(7) + b"U")
nbt = compound("", compound("Regions", compound("one", region)))
with tempfile.TemporaryDirectory() as tmp:
    folder = Path(tmp)
    check("raw", nbt)
    check("zlib", zlib.compress(nbt))
    check("gzip", gzip.compress(nbt))
    chunked = b"".join(gzip.compress(bytes([v])) + gzip.compress(b"") for v in nbt)
    check("empty-and-single-byte", chunked)
    # End a gzip member exactly on the 1 MiB input boundary using optional FNAME.
    part = gzip.compress(nbt[:9])
    first = part[:3] + bytes([8]) + part[4:10] + b"x" * ((1 << 20) - len(part) - 1) + end + part[10:]
    rest = gzip.compress(nbt[9:])
    check("aligned", first + rest)
    check("truncated", first + rest[:-5], False)
    damaged = bytearray(rest)
    damaged[-8] ^= 1
    check("crc", first + damaged, False)
print("PASS raw, zlib, gzip, empty and split members, aligned refill, truncation and CRC")

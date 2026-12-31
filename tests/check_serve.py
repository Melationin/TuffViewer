"""Run with python tests/check_serve.py tuff_dda_render.exe client.jar input.litematic"""
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

exe, jar, source = (Path(x).resolve() for x in sys.argv[1:])
args = [exe, "--backend", "cpu", "--jar", jar, "--size", "128x96", "--ssaa", "1"]


def run(lines):
    result = subprocess.run([*args, "--serve"], input=b"\n".join(lines), capture_output=True,
                            timeout=120, check=True)
    ready, *replies = map(json.loads, result.stdout.splitlines())
    assert ready == {"type": "ready", "protocol": 1}
    return replies


def encode(**fields):
    return json.dumps(fields, ensure_ascii=False).encode()


with tempfile.TemporaryDirectory(dir=Path.cwd()) as tmp:
    folder = Path(tmp)
    local = folder / "测试 投影 🧱.litematic"
    shutil.copyfile(source, local)
    ref = folder / "reference.png"
    subprocess.run([*args, local, "-o", ref], check=True, stdout=subprocess.DEVNULL, timeout=120)
    dest = folder / "结果.png"
    small = folder / "small.png"
    job = dict(input=str(local), output=str(dest), id='中"文\n🧱')
    bad = [
        b'{', b'{"type":"shutdown"} extra', b'{"type":"shutdown","type":"render"}',
        b'{"id":"\xff"}', b'{"id":"\\ud800"}', b'[' * 20000, b'x' * 1048577,
        encode(**job, ssaa=3), encode(**job, width=100.5), encode(**job, typo=True),
        encode(input=str(local), output=str(local)), encode(input="missing.nbt", output=str(dest)),
    ]
    replies = run([*bad, encode(**dict(job, output=str(small), width=96, height=64)),
                   json.dumps(job).encode(), encode(type="shutdown"), encode(**job)])
    assert len(replies) == len(bad) + 3 and all(not r["ok"] for r in replies[:-3])
    a, b, bye = replies[-3:]
    assert a["ok"] and (a["width"], a["height"]) == (96, 64) and small.is_file(), a
    assert b["ok"] and b["id"] == job["id"] and b["output"] == str(dest), b
    assert (b["width"], b["height"]) == (128, 96) and dest.read_bytes() == ref.read_bytes()
    assert bye["type"] == "shutdown" and bye["ok"]
    assert run([encode(**job)])[0]["ok"]  # final line without newline, then EOF
    assert subprocess.run([*args, "--serve", local], capture_output=True).returncode != 0
    print("serve smoke passed")

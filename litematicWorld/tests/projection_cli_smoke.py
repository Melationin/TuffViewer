#!/usr/bin/env python3
"""Generate tiny strict litematic fixtures; optionally test an integrated CLI.
python3 tests/projection_cli_smoke.py --generate /tmp/projection-fixtures
python3 tests/projection_cli_smoke.py --exe /path/to/litematicWorld
Without --generate, fixtures live in a temporary directory and are deleted.
No dependencies, no checked-in binary fixtures, no build invocation.
"""
import argparse
import copy
import gzip
from pathlib import Path
import struct
import subprocess
import tempfile

def string(s):
    b = s.encode("utf-8")
    return struct.pack(">H", len(b)) + b
def payload(t, v):
    if t == 1: return struct.pack(">b", v)
    if t == 3: return struct.pack(">i", v)
    if t == 4: return struct.pack(">q", v)
    if t == 6: return struct.pack(">d", v)
    if t == 8: return string(v)
    if t == 9:
        et, values = v
        return bytes([et]) + struct.pack(">i", len(values)) + b"".join(payload(et, x) for x in values)
    if t == 10:
        return b"".join(bytes([et]) + string(k) + payload(et, x)
                        for k, (et, x) in v.items()) + b"\0"
    if t == 11:
        return struct.pack(">i", len(v)) + b"".join(struct.pack(">i", x) for x in v)
    if t == 12:
        return struct.pack(">i", len(v)) + b"".join(struct.pack(">Q", x & ((1 << 64)-1)) for x in v)
    raise ValueError(t)
def vec(x, y, z):
    return {k: (3, v) for k, v in zip(("x", "y", "z"), (x, y, z))}
def state(name, **props):
    d = {"Name": (8, "minecraft:" + name)}
    if props: d["Properties"] = (10, {k: (8, v) for k, v in props.items()})
    return d
def fixture():
    sx, sy, sz = 8, 4, 8
    palette = [state("air"), state("stone"),
               state("dispenser", facing="east", triggered="false"),
               state("chest", facing="north", type="single", waterlogged="false"),
               state("rail", shape="east_west", waterlogged="false")]
    cells = [0] * (sx * sy * sz)
    def put(x, y, z, value): cells[(y * sz + z) * sx + x] = value
    for z in range(sz):
        for x in range(sx): put(x, 0, z, 1)
    put(3, 1, 3, 2)
    put(6, 1, 3, 3)
    for x in range(1, 7): put(x, 1, 6, 4)
    bits = max(2, (len(palette)-1).bit_length())
    packed = [0] * ((len(cells) * bits + 63)//64)
    for i, value in enumerate(cells):
        word, shift = divmod(i*bits, 64)
        packed[word] |= value << shift
        if shift+bits > 64: packed[word+1] |= value >> (64-shift)
    item = {"Slot": (1, 0), "id": (8, "minecraft:stone"), "count": (3, 3)}
    dispenser = dict(vec(3, 1, 3), id=(8, "minecraft:dispenser"), Items=(9, (10, [item])))
    chest = dict(vec(6, 1, 3), id=(8, "minecraft:chest"), Items=(9, (10, [])))
    cart = {"id": (8, "minecraft:chest_minecart"), "Pos": (9, (6, [2.5, 1.1, 6.5])),
            "Motion": (9, (6, [0., 0., 0.])),
            "Items": (9, (10, [{"Slot": (1, 0), "id": (8, "minecraft:gold_ingot"), "count": (3, 2)}]))}
    region = {"Position": (10, vec(10, 20, -10)), "Size": (10, vec(sx, sy, sz)),
              "BlockStatePalette": (9, (10, palette)), "BlockStates": (12, packed),
              "TileEntities": (9, (10, [dispenser, chest])),
              "Entities": (9, (10, [cart])), "PendingBlockTicks": (9, (10, [])),
              "PendingFluidTicks": (9, (10, []))}
    return {"Version": (3, 7), "SubVersion": (3, 1), "MinecraftDataVersion": (3, 4786),
            "Metadata": (10, {}), "Regions": (10, {"tiny": (10, region)})}

def region(root): return root["Regions"][1]["tiny"][1]
def write(path, root):
    path.write_bytes(gzip.compress(bytes([10])+string("")+payload(10, root), mtime=0))
def farm_fixture(name):
    root = fixture()
    r = region(root)
    r["Position"] = (10, vec(0, 63, 0))
    r["Size"] = (10, vec(32, 8, 32))
    r["TileEntities"] = (9, (10, []))
    r["BlockStatePalette"] = (9, (10, [state("air"), state("stone"),
                                               state("water", level="0"),
                                               state("turtle_egg", eggs="1", hatch="0")]))
    cells = [1]*1024 + [0]*7168
    def mob(kind, x, z, **nbt):
        return dict(id=(8, "minecraft:"+kind), Pos=(9, (6, [x+.5, 1., z+.5])), **nbt)
    if name == "passive":
        gravity = (9, (10, [dict(id=(8, "minecraft:gravity"), base=(6, -0.125))]))
        es = [mob("pig", 4, 4, attributes=gravity),
              mob("pig", 8, 4, attributes=gravity, NoGravity=(1, 1))]
    elif name == "eggs":
        es = []
        for x in (4, 12, 20, 28):
            cells[1024 + 4*32 + x] = 3
            es.append(mob("zombified_piglin", x, 12))
    elif name == "carts":
        r["BlockStatePalette"][1][1][2] = state("rail", shape="east_west", waterlogged="false")
        for x in range(1,31):
            cells[1024 + 4*32 + x] = 2
        es = [mob(k+"_minecart", 5+3*i, 4) for i,k in enumerate(("hopper","chest","furnace"))]
        es += [mob("oak_chest_boat", 8, 9), mob("bamboo_chest_raft", 14, 9),
               mob("mule", 19, 9, Tame=(1,1), ChestedHorse=(1,1),
                   Items=(9,(10,[{"Slot":(1,0),"id":(8,"minecraft:gold_ingot"),"count":(3,2)}])))]
    else:
        if name == "wet":
            cells[1024:2048] = [2]*1024
        brain = (10, {"memories": (10, {"minecraft:last_slept": (10, {"value": (4, 1)})})})
        es = [mob("villager", x, 16, Brain=brain) for x in (15,16,17)]
        es.append(mob("zombie", 16, 19, NoAI=(1, 1)))
    r["Entities"] = (9, (10, es))
    r["BlockStates"] = (12, [sum(cells[i+j] << (2*j) for j in range(32))
                             for i in range(0, len(cells), 32)])
    return root

def generate(directory):
    directory.mkdir(parents=True, exist_ok=True)
    for name in ("dry", "wet", "eggs", "carts", "passive"):
        write(directory/(name+".litematic"), farm_fixture(name))
    piston = fixture()
    r = region(piston)
    r["Position"] = (10, vec(0, 0, 0))
    r["TileEntities"] = r["Entities"] = (9, (10, []))
    r["BlockStatePalette"] = (9, (10, [
        state("air"), state("stone"), state("piston", facing="east", extended="false")]))
    cells = [0] * 256
    cells[91:93] = [2, 1]  # (3,1,3) pushing stone east
    r["BlockStates"] = (12, [sum(cells[x+i] << (2*i) for i in range(32)) for x in range(0, 256, 32)])
    write(directory/"piston.litematic", piston)
    # Preview-only decoration and an active redstone circuit share a section.
    preview = fixture()
    r = region(preview)
    r["Position"] = (10, vec(0, 0, 0))
    r["BlockStatePalette"] = (9, (10, [
        state("air"), state("stone"), state("red_banner", rotation="0"),
        state("decorated_pot", facing="south", waterlogged="false", cracked="false"),
        state("redstone_lamp", lit="false"), state("brewing_stand", has_bottle_0="false",
            has_bottle_1="false", has_bottle_2="false"), state("end_gateway")]))
    cells = [1]*64 + [0]*192
    cells[89:94] = [2, 3, 5, 6, 4]
    packed = sum(v << (3*i) for i, v in enumerate(cells))
    r["BlockStates"] = (12, [(packed >> i) & ((1<<64)-1) for i in range(0, 768, 64)])
    r["TileEntities"] = (9, (10, [
        dict(vec(1,1,3), id=(8,"minecraft:banner"), patterns=(9,(10,[
            dict(pattern=(8,"minecraft:cross"), color=(8,"white"))]))),
        dict(vec(2,1,3), id=(8,"minecraft:decorated_pot"),
             sherds=(9,(8,["minecraft:archer_pottery_sherd"]*4))),
        dict(vec(3,1,3), id=(8,"minecraft:brewing_stand"), BrewTime=(3,40))]))
    r["Entities"] = (9, (10, [
        dict(id=(8,"minecraft:spawner_minecart"), Pos=(9,(6,[1.5,1.,6.5]))),
        dict(id=(8,"minecraft:command_block_minecart"), Pos=(9,(6,[4.5,1.,6.5])),
             Command=(8,"say ignored"), DisplayOffset=(3,8),
             DisplayState=(10,state("hopper", facing="down", enabled="true")))]))
    write(directory/"preview.litematic", preview)
    good = fixture()
    write(directory/"basic.litematic", good)
    for block, props, items in [
        ("crafter", dict(orientation="east_up", crafting="false", triggered="false"),
         ["gold_nugget"] * 9),
        ("blast_furnace", dict(facing="north", lit="false"), ["raw_iron", "coal"]),
    ]:
        d = copy.deepcopy(good)
        region(d)["BlockStatePalette"][1][1][2] = state(block, **props)
        machine = region(d)["TileEntities"][1][1][0]
        machine["id"] = (8, "minecraft:" + block)
        machine["Items"] = (9, (10, [
            {"Slot": (1, slot), "id": (8, "minecraft:" + item), "count": (3, 1)}
            for slot, item in enumerate(items)]))
        write(directory/(block + ".litematic"), d)
    scheduled = copy.deepcopy(good)
    region(scheduled)["PendingBlockTicks"] = (9, (10, [
        dict(vec(3, 1, 3), Block=(8, "minecraft:dispenser"),
             Time=(3, 1), Priority=(3, 0), SubTick=(4, 8))]))
    write(directory/"scheduled.litematic", scheduled)
    # Opposite corners must stay distinct even with non-square, reversed
    # selections. A dispenser occupies the very last packed cell.
    for name, x, y, z in [("wide", 800, 4, 95), ("tall", 1, 384, 1),
                          ("tiny", 1, 1, 1)]:
        d = copy.deepcopy(good)
        r = region(d)
        r["Position"] = (10, vec(13, 319 if name == "tall" else 100, -6))
        r["Size"] = (10, vec(-x, -y, -z))
        r["Entities"] = (9, (10, []))
        r["BlockStatePalette"] = (9, (10, [
            state("air"), state("dispenser", facing="east", triggered="false")]))
        last = x * y * z - 1
        words = [0] * (last // 32 + 1)
        words[-1] = 1 << ((last % 32) * 2)
        r["BlockStates"] = (12, words)
        be = r["TileEntities"][1][1][0]
        be.update(vec(x - 1, y - 1, z - 1))
        r["TileEntities"] = (9, (10, [be]))
        write(directory/(name + ".litematic"), d)
    for name, x, y, z, block in [("solid", 16, 16, 16, "stone"),
                                  ("budget", 1024, 1, 1024, "air")]:
        d = copy.deepcopy(good)
        r = region(d)
        r["Position"] = (10, vec(-16, -64, -16))
        r["Size"] = (10, vec(x, y, z))
        r["Entities"] = r["TileEntities"] = (9, (10, []))
        r["BlockStatePalette"] = (9, (10, [state(block)]))
        r["BlockStates"] = (12, [0] * (x * y * z // 32))
        write(directory/(name + ".litematic"), d)
    bads = {}
    d = copy.deepcopy(good)
    d["MinecraftDataVersion"] = (3, 20060210)
    write(directory/"mismatch.litematic", d)
    d["Regions"][1]["other"] = copy.deepcopy(d["Regions"][1]["tiny"])
    bads["duplicate_mismatch"] = d
    d = copy.deepcopy(scheduled)
    # The second region extends in -X. Both ticks and cart positions are local.
    other = copy.deepcopy(region(d))
    other["Position"] = (10, vec(-1, 22, -10))
    other["Size"] = (10, vec(-8, 4, 8))
    other["Entities"][1][1][0]["Pos"] = (9, (6, [-4.5, 1.1, 6.5]))
    d["Regions"][1]["other"] = (10, other)
    d["MinecraftDataVersion"] = (3, 20060210)
    write(directory/"multi_mismatch.litematic", d)
    d = copy.deepcopy(good)
    d["Regions"] = (10, {})
    bads["empty_regions"] = d
    # A lamp in another region across a chunk boundary must react to --set.
    d = copy.deepcopy(good)
    d["Regions"] = (10, {})
    for name, x, block in [("lamp", 16, "redstone_lamp"), ("input", 15, "stone_bricks")]:
        d["Regions"][1][name] = (10, {
            "Position": (10, vec(x, 32, -1)), "Size": (10, vec(1, 1, 1)),
            "BlockStatePalette": (9, (10, [state(block)])), "BlockStates": (12, [0])})
    d["Metadata"] = (10, {"TotalBlocks": (3, 999), "RegionCount": (3, 1),
                           "EnclosingSize": (10, vec(888, 1, 123))})
    write(directory/"boundary.litematic", d)
    d["Regions"][1]["input"][1]["Position"] = (10, vec(16, 32, -1))
    bads["conflict"] = d
    d = copy.deepcopy(good); d["Version"] = (3, 4); bads["bad_version"] = d
    d = copy.deepcopy(good); d["SubVersion"] = (3, 2); bads["bad_subversion"] = d
    d = copy.deepcopy(good); d["MinecraftDataVersion"] = (8, "invalid"); bads["bad_data_type"] = d
    d = copy.deepcopy(good)
    region(d)["Size"] = (10, vec(-8, 4, 8))
    region(d)["Position"] = (10, vec(17, 20, -10))
    region(d)["Entities"][1][1][0]["Pos"] = (9, (6, [-4.5, 1.1, 6.5]))
    write(directory/"negative.litematic", d)
    d = copy.deepcopy(good)
    cart = region(d)["Entities"][1][1][0]
    cart["Passengers"] = (9, (10, [{"id": (8, "minecraft:hopper_minecart"), "Enabled": (1, 0)}]))
    write(directory/"passengers.litematic", d)
    d = copy.deepcopy(good)
    region(d)["BlockStatePalette"][1][1][2] = state("hopper", facing="down", enabled="true")
    hopper = region(d)["TileEntities"][1][1][0]
    hopper["id"] = (8, "minecraft:hopper")
    hopper["TransferCooldown"] = (3, 7)
    write(directory/"hopper.litematic", d)
    d = copy.deepcopy(good)
    region(d)["BlockStatePalette"][1][1][2] = state("water", level="0")
    region(d)["TileEntities"][1][1].pop(0)
    region(d)["PendingFluidTicks"] = (9, (10, [
        dict(vec(3, 1, 3), Fluid=(8, "minecraft:water"), Time=(3, 1), Priority=(3, 0))]))
    write(directory/"fluid.litematic", d)
    d = copy.deepcopy(good); region(d)["Size"] = (10, vec(0, 4, 8)); bads["zero_size"] = d
    d = copy.deepcopy(good); region(d)["Size"] = (10, vec(30000000, 4, 30000000)); bads["oversize"] = d
    d = copy.deepcopy(good); region(d)["Position"] = (10, vec(0, 317, 0)); bads["above_world"] = d
    d = copy.deepcopy(good); region(d)["Position"] = (10, vec(0, -65, 0)); bads["below_world"] = d
    d = copy.deepcopy(good); region(d)["BlockStates"] = (12, []); bads["short_packed"] = d
    d = copy.deepcopy(good); region(d)["BlockStatePalette"][1][1][1] = state("not_a_real_block"); bads["unknown_block"] = d
    d = copy.deepcopy(good); region(d)["TileEntities"][1][1][0]["LootTable"] = (8, "minecraft:test"); bads["loot_table"] = d
    d = copy.deepcopy(good); region(d)["Entities"][1][1][0]["id"] = (8, "minecraft:pig"); bads["mob"] = d
    d = copy.deepcopy(good); d["Regions"][1]["other"] = copy.deepcopy(d["Regions"][1]["tiny"]); bads["multi"] = d
    d = copy.deepcopy(good); region(d)["TileEntities"][1][1][0]["Items"][1][1][0]["Slot"] = (1, 99); bads["bad_slot"] = d
    for name, root in bads.items(): write(directory/(name+".litematic"), root)
    (directory/"truncated.litematic").write_bytes(b"\x1f\x8b\0")
    return list(bads) + ["truncated"]
def test(exe, directory, bads, recipes):
    counts = [0, 0]
    def run(name, *args, good=True):
        p = subprocess.run([str(exe), str(directory/(name+".litematic")), *map(str, args)],
                           text=True, capture_output=True, timeout=60)
        if (p.returncode == 0) != good: raise AssertionError((name, p.returncode, p.stdout, p.stderr))
        if not good and "litematicWorld:" not in p.stderr: raise AssertionError(p.stderr)
        if name in ("mismatch", "multi_mismatch", "duplicate_mismatch"):
            assert p.stderr.count("warning: MinecraftDataVersion 20060210 differs from 4786") == 1, p.stderr
            if name == "duplicate_mismatch": assert "duplicate block entity" in p.stderr, p.stderr
        else:
            assert "warning: MinecraftDataVersion" not in p.stderr, p.stderr
        counts[0 if good else 1] += 1
        return p.stdout if good else p.stderr
    run("preview", 0, good=False)  # CLI still requires complete simulation support.
    for name, y, expected in [("wide", 100, "816x384x112 chunks=357 chunk_origin=-50,-7"),
                              ("tall", 319, "16x384x16 chunks=1 chunk_origin=0,-1"),
                              ("tiny", 100, "16x384x16 chunks=1 chunk_origin=0,-1")]:
        out = run(name, 6, "--set", 0, 12, y, -6, "redstone_block")
        assert "grid=" + expected + " " in out, out
        assert f"container 13 {y} -6 slot=0 item=minecraft:stone count=2" in out, out
        assert "block minecraft:redstone_block cells=1" in out, out
    assert "exceeds --max-grid-mib" in run("budget", 0, "--max-grid-mib", 1, good=False)
    out = run("budget", "--max-grid-mib", 3)
    assert "chunks=4096 " in out and "palette_bytes=0 " in out, out
    for point in [(16, 100, -6), (-1, 100, -6), (1, 320, -6), (1, -65, -6), (1, 0, 0)]:
        assert "outside" in run("tiny", 1, "--set", 0, *point, "stone", good=False)
    assert "block minecraft:stone cells=2" in run(
        "tiny", 1, "--set", 0, 0, -64, -16, "stone", "--set", 0, 15, 319, -1, "stone")
    out = run("solid", 1, "--set", 0, -16, -64, -16, "air")
    assert "palette_bytes=0 " in out.splitlines()[0], out
    assert "block minecraft:stone cells=4095" in out, out
    assert "palette_bytes=0" not in out.splitlines()[2], out
    if recipes:
        out = run("crafter", 6, "--set", 0, 12, 21, -7, "redstone_block")
        assert "entity_item" in out and "item=minecraft:gold_ingot count=1" in out, out
        assert "gold_nugget" not in out, out
        out = run("blast_furnace", 100)
        assert "container 13 21 -7 slot=2 item=minecraft:iron_ingot count=1" in out, out
    else:
        for block in ("crafter", "blast_furnace"):
            run(block, 0, good=False)
    out = run("mismatch", 6, "--set", 0, 12, 21, -7, "redstone_block")
    assert "container 13 21 -7 slot=0 item=minecraft:stone count=2" in out, out
    out = run("basic", 0)
    assert "grid=32x384x16 chunks=2 chunk_origin=0,-1" in out, out
    assert "finished ticks=0" in out and "mspt=N/A" in out
    assert "container 13 21 -7 slot=0 item=minecraft:stone count=3" in out
    assert "item=minecraft:gold_ingot count=2" in out
    out = run("basic", 6, "--set", 0, 12, 21, -7, "redstone_block")
    assert "container 13 21 -7 slot=0 item=minecraft:stone count=2" in out, out
    out = run("negative", 6, "--set", 0, 12, 21, -7, "redstone_block")
    assert "container 13 21 -7 slot=0 item=minecraft:stone count=2" in out
    out = run("passive", 2)
    assert "pos=4.500000,64.122500,4.500000" in out, out
    assert "pos=8.500000,64.000000,4.500000" in out, out
    for name in ("dry", "wet"):
        assert "type=iron_golem" not in run(name, 100)
        out = run(name, 100, "--mob-behaviors")
        assert out.count("type=iron_golem") == 1, out
    assert "block minecraft:turtle_egg" in run("eggs", 0)
    assert "block minecraft:turtle_egg" in run("eggs", 312)
    out = run("eggs", 312, "--mob-behaviors")
    assert out.count("type=zombified_piglin") == 4 and "block minecraft:turtle_egg" not in out, out
    assert "vehicle=1" in run("passengers", 3)
    assert "containers=2" in run("hopper", 1)
    assert "fluid_ticks=1" in run("fluid", 2)
    out = run("multi_mismatch", 2)
    assert "regions=2 size=26x6x8" in out and "entities=2 block_ticks=2" in out, out
    for xyz in ("13 21 -7", "-5 23 -7"):
        assert f"container {xyz} slot=0 item=minecraft:stone count=2" in out, out
    out = run("boundary", 1, "--set", 0, 15, 32, -1, "redstone_block")
    assert "regions=2 size=2x1x1" in out and "blocks=2 " in out, out
    assert "block minecraft:redstone_lamp lit=true cells=1" in out, out
    out = run("scheduled", 2)
    assert "container 13 21 -7 slot=0 item=minecraft:stone count=2" in out, out
    run("basic", 1, "--set", 1, 12, 21, -7, "stone", good=False)
    run("basic", 1, "--set", 0, 1000, 21, -7, "stone", good=False)
    for name in bads: run(name, 0, good=False)
    print("projection CLI smoke passed:", counts[0], "positive flows,", counts[1], "rejection flows")
def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--generate", type=Path)
    p.add_argument("--exe", type=Path)
    p.add_argument("--no-recipes", action="store_true")
    a = p.parse_args()
    if not a.generate and not a.exe: p.error("provide --generate and/or --exe")
    if a.generate:
        bads = generate(a.generate)
        print("Fixtures:", a.generate)
        if a.exe: test(a.exe.resolve(), a.generate, bads, not a.no_recipes)
    else:
        with tempfile.TemporaryDirectory(prefix="tuff-projection-cli-") as d:
            directory = Path(d)
            test(a.exe.resolve(), directory, generate(directory), not a.no_recipes)
if __name__ == "__main__": main()

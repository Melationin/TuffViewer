"""Small mixed fixtures for viewer_smoke --details. Run inside the build directory."""
import gzip
from pathlib import Path
from struct import pack


def string(value):
    raw = value.encode("utf-8")
    return pack(">H", len(raw)) + raw


def tag(kind, name, value):
    return bytes([kind]) + string(name) + value


def number(value):
    return pack(">i", value)


def sequence(name, elements, kind=10):
    return tag(9, name, bytes([kind]) + number(len(elements)) + b"".join(elements))


def position(name, xyz):
    return sequence(name, [number(n) for n in xyz], 3)


def text(name, value):
    return tag(8, name, string(value))


def compound(name, data):
    return tag(10, name, data + end)


def save(name, data):
    Path(name).write_bytes(gzip.compress(compound("", data), mtime=0))


end = bytes([0])


def region_fixtures():
    def xyz(point):
        return b"".join(tag(3, axis, number(v)) for axis, v in zip("xyz", point))

    for reverse in (False, True):
        anchor = (15, 5, 5) if reverse else (0, 0, 0)
        entities = []
        for facing in range(4):
            point = (2 + facing * 4, 2.5, 3.03125)
            pos = [pack(">d", v - origin) for v, origin in zip(point, anchor)]
            entities.append(text("id", "minecraft:painting") + text("variant", "minecraft:skeleton") +
                            tag(1, "facing", bytes([facing])) + sequence("Pos", pos, 6) + end)
        palette = [text("Name", "minecraft:" + name) + end for name in ("air", "oak_sign")]
        sign = text("id", "minecraft:sign") + xyz((1, 0, 0)) + text("Text1", '"origin"') + end
        region = (compound("Position", xyz(anchor)) +
                  compound("Size", xyz((-16, -6, -6) if reverse else (16, 6, 6))) +
                  sequence("BlockStatePalette", palette) +
                  tag(12, "BlockStates", number(18) + pack(">q", 4) + bytes(17 * 8)) +
                  sequence("Entities", entities) + sequence("TileEntities", [sign]))
        save("region_" + ("reverse" if reverse else "forward") + ".litematic",
             tag(3, "Version", number(6)) + compound("Regions", compound("wall", region)))


def block_entity_fixtures():
    def block(name, **props):
        return text("Name", "minecraft:" + name) + compound("Properties", b"".join(
            text(k, v) for k, v in props.items()))

    def scene(name, blocks=(), cart=None):
        palette = [block("stone") + end]
        entries = [position("pos", (x, 0, z)) + tag(3, "state", number(0)) + end
                   for x in range(8) for z in range(7)]
        for x, state, nbt in blocks:
            entries.append(position("pos", (x, 2, 3)) + tag(3, "state", number(len(palette))) +
                           (compound("nbt", nbt) if nbt else b"") + end)
            palette.append(state + end)
        pos = sequence("pos", [pack(">d", x) for x in (4., 2., 3.5)], 6)
        save("be_" + name + ".nbt", position("size", (8, 5, 7)) + sequence("palette", palette) +
             sequence("blocks", entries) + sequence("entities", [pos + compound("nbt", cart) + end] if cart else []))

    # Reuse one palette entry for both boards. Only the right sign changes.
    for label in ("AAAA", "BBBB"):
        signs = []
        for x, message in ((2, "LEFT"), (5, label)):
            face = compound("front_text", sequence("messages", [text("text", message) + end]))
            signs.append(position("pos", (x, 2, 3)) + tag(3, "state", number(0)) +
                         compound("nbt", face) + end)
        save("be_sign_" + label + ".nbt", position("size", (8, 5, 7)) +
             sequence("palette", [block("oak_sign", rotation="0", waterlogged="false") + end]) +
             sequence("blocks", signs) + sequence("entities", []))
    scene("empty")
    for facing in ("north", "south"):
        for name in ("chest", "trapped_chest"):
            scene(name + facing, [(3, block(name, facing=facing, type="single", waterlogged="false"), None)])
    cart = text("id", "minecraft:minecart")
    scene("hopper", cart=text("id", "minecraft:hopper_minecart"))
    display = compound("DisplayState", block("hopper", facing="down", enabled="true"))
    scene("custom", cart=cart + display + tag(3, "DisplayOffset", number(1)))
    scene("raised", cart=cart + display + tag(3, "DisplayOffset", number(8)))
    scene("cart", cart=cart)
    pattern = sequence("patterns", [text("pattern", "minecraft:cross") + text("color", "white") + end])
    sherds = sequence("sherds", [string("minecraft:archer_pottery_sherd")] * 4, 8)
    for decorated in (False, True):
        scene("decorated" if decorated else "plain", [
            (0, block("bell", facing="south", attachment="floor", powered="false"), None),
            (1, block("red_banner", rotation="0"), pattern if decorated else None),
            (2, block("decorated_pot", facing="south", waterlogged="false", cracked="false"), sherds if decorated else None),
            (3, block("skeleton_skull", rotation="8", powered="false"), None),
            (4, block("conduit", waterlogged="false"), None),
            (5, block("end_gateway"), None), (6, block("end_portal"), None)])


def occlusion_fixtures():
    # viewer_smoke --occlusion looks along +X through the first screen
    # at a pig. A second screen changes the background but never its torso.
    pig = "minecraft:pig"
    for name, front in (("plain", "air"), ("red", "red_stained_glass"),
                        ("water", "water"), ("wall", "stone")):
        for rear in ((False,) if name == "wall" else (False, True)):
            ids = ["air", "stone", front, "blue_stained_glass", "white_concrete"]
            points = {(x, 0, z): 1 for x in range(7) for z in range(7)}
            for z in range(7):
                for y in range(1, 5):
                    points[1, y, z] = 2
                    if rear:
                        points[5, y, z] = 3
                    points[6, y, z] = 4
            coords = [pack(">d", x) for x in (3.5, 1., 3.5)]
            animal = sequence("pos", coords, 6) + compound("nbt", text("id", pig)) + end
            save("occlusion_" + name + ("_rear" if rear else "") + ".nbt",
                 position("size", (7, 5, 7)) +
                 sequence("palette", [text("Name", "minecraft:" + block) + end for block in ids]) +
                 sequence("blocks", [position("pos", xyz) + tag(3, "state", number(i)) + end
                                     for xyz, i in points.items()]) + sequence("entities", [animal]))

if __name__ == "__main__":
    ids = ["minecraft:air", "minecraft:stone", "minecraft:oak_sign"]
    size = (4, 3, 2)
    board = (2, 1, 1)
    floor = [(x, 0, z) for z in range(2) for x in range(4)]
    points = floor + [board]
    lines = ["中文测试", "Tuff", "XYZ", "123"]
    front = compound("front_text", text("color", "black") +
                     sequence("messages", [text("text", line) + end for line in lines]))
    back = compound("back_text", sequence("messages", [string("Back")], 8))
    sign = front + back
    pig = "minecraft:pig"
    coords = [pack(">d", x) for x in (0.75, 1.0, 0.75)]
    blocks = []
    for point in points:
        state = 2 if point == board else 1
        nbt = compound("nbt", sign) if point == board else b""
        blocks.append(position("pos", point) + tag(3, "state", number(state)) + nbt + end)
    entity = sequence("pos", coords, 6) + compound("nbt", text("id", pig)) + end
    palette = sequence("palette", [text("Name", name) + end for name in ids])
    save("mixed.nbt", position("size", size) + palette +
         sequence("blocks", blocks) + sequence("entities", [entity]))
    save("only_entity.nbt", position("size", size) + palette +
         sequence("blocks", []) + sequence("entities", [entity]))

    occlusion_fixtures()
    block_entity_fixtures()
    region_fixtures()

    # A particle-only block model must still fill the view in --framing.
    shulker = text("Name", "minecraft:white_shulker_box") + compound("Properties", text("facing", "up"))
    save("single_shulker.nbt", position("size", (1, 1, 1)) +
         sequence("palette", [shulker + end]) +
         sequence("blocks", [position("pos", (0, 0, 0)) + tag(3, "state", number(0)) + end]))

    # Isolated models for viewer_smoke --closeup. View horses from behind
    # to see the mane seam, and carts diagonally to see both panel layouts.
    for name in ("minecart", "tnt_minecart", "zombie", "husk", "baby", "drowned",
                 "skeleton_horse", "zombie_horse"):
        horse = name.endswith("_horse")
        extent = (2, 3, 3) if horse else (2, 1, 2) if name.endswith("minecart") else (1, 2, 1)
        origin = (extent[0] / 2, 0, extent[2] / 2)
        model = text("id", "minecraft:" + ("zombie" if name == "baby" else name))
        if name == "baby":
            model += tag(1, "IsBaby", bytes([1]))
        model += sequence("Rotation", [pack(">f", 150 if horse else -14), pack(">f", 0)], 5)
        isolated = sequence("pos", [pack(">d", v) for v in origin], 6) + compound("nbt", model) + end
        save(name + ".nbt", position("size", extent) +
             sequence("palette", [text("Name", "minecraft:air") + end]) +
             sequence("blocks", []) + sequence("entities", [isolated]))

    dimensions = b"".join(tag(2, k, pack(">h", v)) for k, v in zip(("Width","Height","Length"), size))
    materials = compound("Palette", b"".join(tag(3, name, number(i)) for i, name in enumerate(ids)))
    indices = bytearray(24)
    for x, y, z in points:
        indices[x + z*4 + y*8] = 2 if (x, y, z) == board else 1
    array = number(len(indices)) + indices
    info = text("Id", "minecraft:sign") + tag(11, "Pos", pack(">4i", 3, *board))
    entities = sequence("Entities", [text("Id", pig) + sequence("Pos", coords, 6) + end])
    offset = tag(11, "Offset", pack(">4i", 3, -13, 5, -39))
    save("mixed.schem", compound("Schematic", dimensions + offset + entities +
         compound("Blocks", materials + tag(7, "Data", array) +
                  sequence("BlockEntities", [info + compound("Data", sign) + end]))))
    save("legacy.schem", dimensions + offset + entities + materials + tag(7, "BlockData", array) +
         sequence("BlockEntities", [info + text("Text1", '{"text":"Legacy"}') + end]))

    # One lamp is the only difference between these night-time path tracing fixtures.
    for lit in ("true", "false"):
        materials = ["air", "smooth_quartz", "iron_block", "glass", "water", "redstone_lamp",
                     "red_concrete", "blue_concrete", "gold_block"]
        palette = sequence("palette", [
            text("Name", "minecraft:"+name) + (compound("Properties", text("lit",lit))
                                               if name=="redstone_lamp" else b"") + end
            for name in materials])
        cells = {(x,0,z):1 for x in range(15) for z in range(12)}
        for y in range(1,6):
            for x in range(15):
                cells[x,y,0] = 1
            for z in range(12):
                cells[0,y,z] = 1
        for y in range(1,4):
            for z in range(2,7):
                cells[1,y,z] = 2
            for x in range(6,9):
                cells[x,y,3] = 3
            cells[6,y,2] = 6
            cells[8,y,2] = 7
        for x in range(9,14):
            for z in range(6,11):
                cells[x,1,z] = 4
                cells[x,0,z] = 7 if (x+z)%2 else 1
        cells[4,1,5] = 5
        cells[4,2,5] = 5
        cells[4,1,8] = 8
        blocks = [position("pos", xyz) + tag(3, "state", number(state)) + end
                  for xyz,state in cells.items()]
        save("lamp_"+lit+".nbt", position("size",(15,6,12))+palette+
             sequence("blocks",blocks)+sequence("entities",[]))

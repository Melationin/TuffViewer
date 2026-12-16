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

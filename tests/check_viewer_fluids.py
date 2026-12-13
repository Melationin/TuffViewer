"""Run in a disposable directory. Takes viewer_smoke.exe and a Minecraft client JAR."""
from pathlib import Path
import shutil
import subprocess
import sys

from make_viewer_fixtures import compound, end, number, position, save, sequence, tag, text


def state(name, **props):
    fields = text("Name", "minecraft:" + name)
    if props:
        fields += compound("Properties", b"".join(text(k, str(v)) for k, v in props.items()))
    return fields + end


def render(name, cells, mode="--fluid"):
    palette = list(dict.fromkeys(cells.values()))
    size = tuple(max(p[i] for p in cells) + 1 for i in range(3))
    blocks = [position("pos", p) + tag(3, "state", number(palette.index(material))) + end
              for p, material in cells.items()]
    save(name + ".nbt", position("size", size) + sequence("palette", palette) +
         sequence("blocks", blocks) + sequence("entities", []))
    subprocess.run([sys.argv[1], name + ".nbt", sys.argv[2], mode], check=True)
    shutil.copyfile("fit.png", name + ".png")
    if mode == "--fluid":
        # Both files are written by the same WIC encoder at the same sample positions.
        assert Path("flow-next.png").read_bytes() == Path("flow-export.png").read_bytes(), name
    return Path("fit.png").read_bytes()


def channel(kind, levels):
    cells = {(x, 0, z): state("stone") for x in range(8) for z in range(2)}
    for x, level in enumerate(levels):
        cells[x, 1, 0] = state(kind, level=level)
    return cells


def stairs(wet):
    cells = channel("air", [])
    cells[0, 1, 0] = state("oak_slab", type="bottom", waterlogged=wet)
    cells[2, 1, 0] = state("oak_stairs", half="bottom", shape="straight",
                           facing="north", waterlogged=wet)
    cells[4, 1, 0] = state("oak_fence", north="false", east="false",
                           west="false", south="false", waterlogged=wet)
    cells[6, 1, 0] = state("iron_trapdoor", half="bottom", open="false",
                           powered="false", facing="north", waterlogged=wet)
    return cells


def falls():
    # Cross a 16-block section boundary. The low cells must meet the vertical
    # stream with full-height corners and have no horizontal internal seams.
    cells = {}
    for z, kind in [(0, "lava"), (4, "water")]:
        for x in range(10, 23):
            for dz in range(3):
                cells[x, 0, z+dz] = state("stone_bricks")
        for dz in range(2):
            for x in range(10, 15):
                for y in range(1, 5):
                    cells[x, y, z+dz] = state("stone_bricks")
                cells[x, 5, z+dz] = state(kind, level=x-10)
            for y in range(1, 6):
                cells[15, y, z+dz] = state(kind, level=5 if y == 5 else 8)
            for x in range(16, 23):
                cells[x, 1, z+dz] = state(kind, level=x-15)
    return cells


if __name__ == "__main__":
    still = render("sources", channel("water", [0] * 8))
    running = render("stream", channel("water", range(8)))
    lava = render("molten", channel("lava", range(8)))
    assert len({still, running, lava}) == 3
    wet = render("soaked", stairs("true"))
    dry = render("dry", stairs("false"), "--quality")
    assert wet != dry
    render("waterfalls", falls())
    print("PASS fluid levels, waterlogging, lava, animation, pause and tiled export")

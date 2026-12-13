"""Summarize paired GPU draws. Run with the root containing result/ and abab/."""
import csv
import html
import math
import random
import statistics
import sys
from pathlib import Path

ROOT = Path(sys.argv[1])
MED = statistics.median
NAMES = {"ship": "帝国级歼星舰", "entities": "全部实体分区", "hopper": "漏斗球",
         "glass": "Stress_max_glass", "fluid": "流体样例"}
VIEWS = {"fit": "全景", "zoom": "中央放大", "shadow": "全景 + 阴影"}
VARIANTS = {"control": "AA 对照", "bounce": "单次漫反射"}
STAGES = ["16³ 区块", "4³ 子区块", "体素步进", "四边形", "流体", "其他命中", "AO 和光照", "阴影", "其他"]


def read(path):
    with path.open(encoding="utf-8-sig", newline="") as f:
        return list(csv.DictReader(f))


def paired(rows):
    rows = sorted(rows, key=lambda row: int(row["round"]))
    n = len(rows)
    if n < 4 or n % 2 or any(int(r["round"]) != i or r["order"] != ("ABAB", "BABA")[i % 2]
                              for i, r in enumerate(rows)):
        raise ValueError("Need complete, alternating blocks and an even round count")
    a, b = [[(float(r[t+"1_ms"])+float(r[t+"2_ms"]))/2 for r in rows] for t in "ab"]
    # Each forward/reverse pair is one sampling unit, never four independent draws.
    ratios = [y/x for x, y in zip(a, b)]
    blocks = [100*(1-math.sqrt(x*y)) for x, y in zip(ratios[::2], ratios[1::2])]
    rng = random.Random(12345)
    boot = sorted(MED(rng.choices(blocks, k=len(blocks))) for _ in range(10000))
    return dict(rounds=n, wins=sum(q < 1 for q in ratios), a_ms=MED(a), b_ms=MED(b),
                saving=MED(blocks), lo=boot[249], hi=boot[9749],
                diff=sum(int(r["differentPixels"]) for r in rows),
                delta=max(int(r["maxDelta"]) for r in rows))


def stages(counters):
    def ticks(name):
        return sum(int(r[name+"Ticks"]) for r in counters)
    t, s, b, u, h, q, f, ao, sh = map(ticks, ("total", "traversal", "brick", "sub", "hit",
                                               "quad", "fluid", "ao", "shadow"))
    # Subtract nested scopes before normalizing. Do not clamp inconsistent data.
    parts = [s-b, b-u, u-h, q, f, h-q-f, ao, sh, t-s-ao-sh]
    if not t or min(parts) < 0:
        return None
    return [100*x/t for x in parts]


def write_csv(file, records):
    with (ROOT/file).open("w", encoding="utf-8-sig", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=list(records[0]))
        writer.writeheader()
        writer.writerows(records)


def table(labels, rows):
    return ('<div class="scroll"><table><thead><tr>' + ''.join('<th>'+x+'</th>' for x in labels)
            + '</tr></thead><tbody>' + ''.join('<tr>'+''.join('<td>'+str(x)+'</td>' for x in row)
                                              + '</tr>' for row in rows) + '</tbody></table></div>')


def change(m):
    style = "gain" if m["lo"] > 0 else "loss" if m["hi"] < 0 else "noise"
    return (f'<b class="{style}">{m["saving"]:+.1f}%</b>'
            f'<small>[{m["lo"]:+.1f}, {m["hi"]:+.1f}] · {m["wins"]}/{m["rounds"]} 胜</small>')


scenes = sorted(p.name for p in (ROOT/"abab").iterdir() if (p/"pairs.csv").is_file())
page = []
ab_rows, stage_rows, round_rows = [], [], []
for view, title in VIEWS.items():
    speed, timings, cycles, work = [], [], [], []
    for key in scenes:
        name = html.escape(NAMES.get(key, key))
        base, test = ROOT/"result"/key, ROOT/"abab"/key
        samples = [r for r in read(test/"pairs.csv") if r["view"] == view]
        round_rows.extend(dict(scene=key, **r) for r in samples)
        perf = {}
        for variant in VARIANTS:
            m = paired([x for x in samples if x["variant"] == variant])
            perf[variant] = m
            ab_rows.append(dict(scene=key, view=view, variant=variant, **m))
        rt = perf["bounce"]
        speed.append([name, *[change(m) for m in perf.values()], f'{rt["a_ms"]:.3f}', f'{rt["b_ms"]:.3f}', perf["control"]["diff"]])
        if not (base/"frames.csv").is_file():
            continue
        frames = [r for r in read(base/"frames.csv") if r["view"] == view]
        probe = [r for r in read(base/"counters.csv") if r["view"] == view]
        first = [r for r in frames if r["pass"] == "1"]
        steady = [r for r in frames if r["pass"] != "1"]
        def med(k, rows=steady):
            return MED(float(r[k+"_ms"]) for r in rows)
        c = {k: int(v) for k, v in probe[0].items() if k not in ("view", "probeDdaMs")}
        dist = stages(probe)
        row = dict(scene=key, view=view, rays=c["rays"], first_gpu=med("gpu",first),
                   first_graphics=med("graphics",first), dda=med("dda"), graphics=med("graphics"),
                   readback=med("readback"), gpu=med("gpu"), wall=med("wall"), passes=len(steady),
                   probe_diff=sum(int(r["differentPixels"]) for r in probe))
        timings.append([name]+[f'{row[k]:.2f}' for k in ("first_gpu", "first_graphics", "dda", "graphics",
                                                        "readback", "gpu", "wall")])
        work.append([name, *[f'{c[k]:,}' for k in ("sections","voxels","quads","quadTexels","fluids","shadows")],
                     f'{100*c["emptySections"]/max(1,c["sections"]):.1f}%', c["stepLimit"]])
        row.update(zip(STAGES, dist or [""]*len(STAGES)))
        stage_rows.append(row)
        cells = [f'<span style="--p:{v:.1f}%">{v:.1f}</span>' for v in dist] if dist else ["—"]*len(STAGES)
        cycles.append([name]+cells)
    page.append(f'<section id="{view}"><h2>{title} · 单射线对照</h2>'
                '<p>正值表示 DDA 耗时下降。括号内为 95% 区间，胜数按整轮的平均耗时比较。灰色表示区间跨零。</p>')
    page.append(table(["场景", *VARIANTS.values(), "关闭 ms", "开启 ms", "AA 差异像素"], speed))
    if timings:
        page.append('<h2>原版 GPU 计时 · ms</h2><p>首轮绘制几何。静止细化沿用实体缓存，各列独立取中位数。墙钟时间包含 CPU 提交与等待，不含 ImGui 和显示。</p>')
        page.append(table(["场景","首轮 GPU","首轮图形","细化 DDA","细化合成","回读","细化 GPU","细化墙钟"], timings))
        page.append('<h2>原版着色器内部分布 · 估算 %</h2><p>独立探针按活跃子组计时，嵌套阶段扣除子阶段。四边形包括剔除、求交、UV 和纹理。插桩、并行等待与分支会影响占比，不能直接换算成毫秒。</p>')
        page.append(table(["场景",*STAGES],cycles))
        page.append('<h2>原版工作量 · 每张中心采样图</h2>')
        page.append(table(["场景","区块步数","体素步数","候选面","面纹理采样","流体检测","阴影射线","空区块率","触及步数上限"],work))
    page.append('</section>')
write_csv("paired.csv", ab_rows)
write_csv("rounds.csv", round_rows)
if stage_rows:
    write_csv("stages.csv", stage_rows)
page.append('''<h2>如何读这组实验</h2>
<p>全景采用 45° 垂直视场。放大保持机位并改为 22.5°。阴影组恢复全景且开启太阳阴影。</p>
<p>对照测试关闭实体和告示牌，每个像素发射一条主射线。预热 24 帧后每轮微调相机，轮内固定所有射线。AA 用同一着色器测噪声。光追开启后颜色会改变，只有 AA 对照要求像素完全相同。</p>''')
page.append('''
<p>每轮按 ABAB 或 BABA 交替，轮换两种实验的执行顺序。先对同一轮内的 A 和 B 分别求平均，再对相邻正反轮的 B/A 取几何平均。耗时降幅取各组中位数，按组重采样 10,000 次计算百分位区间。统计仅反映本次机器和视角，未做多重比较校正。</p>
<p><a href="rounds.csv">逐轮原始数据</a>　<a href="paired.csv">配对统计</a>''' +
            ('　<a href="stages.csv">阶段统计</a>' if stage_rows else '') + '</p>')
head = '''<!DOCTYPE html><html lang="zh-CN"><meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>DDA 单射线性能分析</title><style>
*{box-sizing:border-box}body{max-width:1280px;margin:32px auto 80px;padding:0 24px;background:#f5f7fa;color:#132739;font:15px/1.6 'Microsoft YaHei',sans-serif;font-variant-numeric:tabular-nums}
h1{font-size:31px;margin-bottom:14px}h2{margin:30px 0 6px;font-size:19px}p,small{color:#536775;margin:4px 0 12px}small{display:block;white-space:nowrap;margin:0;font-size:12px}
.scroll{overflow:auto;border:1px solid #dce4ea;border-radius:10px}table{border-collapse:collapse;background:white;width:100%;font-size:14px;text-align:right;white-space:nowrap}
th,td{padding:10px 13px;border-bottom:1px solid #e9eff3}th{font-weight:500;color:#445b73;background:#edf2f6}td:first-child,th:first-child{text-align:left;font-weight:600}
span{display:block;background:linear-gradient(to right,#abe5d9 var(--p),transparent var(--p));padding-right:4px}tr:hover td{background:#f4fafa}a,.gain{color:#007463}.loss,.invalid{color:#bb3f2e}.noise{color:#667582}
input{position:absolute;opacity:0}label{cursor:pointer;display:inline-block;background:#e4eaf1;padding:8px 18px;border-radius:20px;margin-right:5px;margin-bottom:6px}input:checked+label{background:#183c51;color:white}input:focus-visible+label{outline:3px solid #199c8b}
section{display:none}#vfit:checked~#fit,#vzoom:checked~#zoom,#vshadow:checked~#shadow{display:block}
@media print{section{display:block;break-before:page}section:first-of-type{break-before:auto}table{font-size:9px}td,th{padding:3px}.scroll{overflow:visible}label{display:none}}
</style><body><h1>DDA 单射线性能分析</h1>'''
tabs = ''.join(f'<input name="view" type="radio" id="v{k}" {"checked" if k=="fit" else ""}><label for="v{k}">{v}</label>'
               for k,v in VIEWS.items())
description = '<p>'+html.escape(sys.argv[2])+'</p>' if len(sys.argv)>2 and not sys.argv[2].startswith('--') else ''
(ROOT/"index.html").write_text(head+description+tabs+''.join(page)+'</body></html>',encoding="utf-8")

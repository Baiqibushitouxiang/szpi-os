"""离线估计横移时的增量送屏量。没有访问设备，不将主机耗时换算成板上帧率。"""
import re
from pathlib import Path
from statistics import mean

from PIL import Image, ImageChops, ImageDraw

W, H = 320, 174
ROOT = Path(__file__).resolve().parents[1]


def pages():
    source = (ROOT / "main/framework/assets/fw_icons.c").read_text(encoding="utf-8")
    icons = re.findall(r"uint8_t icon_home_\w+_map\[\] = \{([^}]+)\}", source)
    assert len(icons) >= 16
    canvas = Image.new("RGB", (W * 2, H), "#15191e")
    draw = ImageDraw.Draw(canvas)
    for i, raw in enumerate(icons[:16]):
        data = bytes(int(v, 16) for v in re.findall(r"0x([0-9a-fA-F]{2})\b", raw))
        assert len(data) == 4800
        rgb = Image.new("RGB", (40, 40))
        pixels = [int.from_bytes(data[k:k+2], "little") for k in range(0, 3200, 2)]
        rgb.putdata([((v >> 11) * 255 // 31, ((v >> 5) & 63) * 255 // 63,
                      (v & 31) * 255 // 31) for v in pixels])
        x = (i // 8) * W + 6 + (i % 4) * 78
        y = 5 + (i % 8 // 4) * 86
        draw.rounded_rectangle((x, y, x+72, y+75), 12, fill="#293038", outline="#545a60")
        canvas.paste(rgb, (x+16, y+7), Image.frombytes("L", (40, 40), data[3200:]))
        draw.text((x+13, y+53), f"App {i+1:02d}", fill="white")
    return canvas


def area(r):
    return (r[2]-r[0]) * (r[3]-r[1])


def plan(old, new, setup, limit=24):
    """setup 是每次设窗的等价像素成本。仅合并成本更低的相邻区域。"""
    diff = ImageChops.difference(old, new)
    rects = []
    w, h = new.size
    for y in range(0, h, 8):
        for x in range(0, w, 32):
            local = diff.crop((x, y, min(w,x+32), min(h,y+8))).getbbox()
            if local:
                a,b,c,d = local
                rects.append((x+a,y+b,x+c,y+d))
    for axis in (0, 1):
        other = 1-axis
        result = []
        for r in sorted(rects, key=lambda r: (r[other], r[other+2], r[axis])):
            if result and all(result[-1][i] == r[i] for i in (other, other+2)):
                prev = result[-1]
                merged = (min(prev[0],r[0]), min(prev[1],r[1]), max(prev[2],r[2]), max(prev[3],r[3]))
                if area(merged) <= area(prev)+area(r)+setup:
                    result[-1] = merged
                    continue
            result.append(r)
        rects = result
    full = (0,0,w,h)
    if len(rects) > limit or sum(map(area,rects)) + len(rects)*setup >= area(full)+setup:
        box = diff.getbbox()
        return [box] if box else []
    return rects


def ring_replay(canvas, step):
    """理想横向环形显存模型。固定的上下栏按每次重画计，不假设实物支持分区滚动。"""
    fixed = 240-H
    top = 28
    world = Image.new("RGB", (W*2,240))
    world.paste(canvas, (0,top))
    # 故意使用不具平移对称性的栏，确保漏重绘或错位会被检测出来。
    bar = Image.new("RGB", (W, fixed))
    for x in range(W):
        ImageDraw.Draw(bar).line((x,0,x,fixed-1), fill=(x%256,(7*x)%256,(31*x)%256))

    def expected(pos):
        out = world.crop((pos,0,pos+W,240))
        out.paste(bar.crop((0,0,W,top)),(0,0))
        out.paste(bar.crop((0,top,W,fixed)),(0,top+H))
        return out

    mem = expected(0)
    pos = start = 0
    offsets = list(range(0,W,step))+[W]
    payload = []
    for nxt in offsets[1:]+list(reversed(offsets[:-1])):
        delta = nxt-pos
        assert 0 < abs(delta) <= W
        start = (start+delta) % W
        ref = expected(nxt)
        lo,hi = (W-delta,W) if delta > 0 else (0,-delta)
        # 每段跨过物理末尾时拆成两个写窗口。
        for left,right,y0,y1 in ((lo,hi,top,top+H),(0,W,0,top),(0,W,top+H,240)):
            while left < right:
                at = (start+left) % W
                count = min(right-left,W-at)
                mem.paste(ref.crop((left,y0,left+count,y1)),(at,y0))
                left += count
        rebuilt = Image.new("RGB", mem.size)
        rebuilt.paste(mem.crop((start,0,W,240)),(0,0))
        if start:
            rebuilt.paste(mem.crop((0,0,start,240)),(W-start,0))
        assert rebuilt.tobytes() == ref.tobytes()
        payload.append(W*fixed+H*abs(delta))
        pos = nxt
    return 100*mean(payload)/(W*H)


def run():
    canvas = pages()
    for step in (1,4,16,40,80):
        positions = list(range(0, W, step)) + [W]
        forward = [canvas.crop((x, 0, x+W, H)) for x in positions]
        frames = forward + list(reversed(forward[:-1]))
        for setup in (32,128):
            pixels, windows = [], []
            for old,new in zip(frames,frames[1:]):
                rects = plan(old,new,setup)
                reconstructed = old.copy()
                for r in rects:
                    reconstructed.paste(new.crop(r), r)
                assert reconstructed.tobytes() == new.tobytes()
                pixels.append(sum(map(area,rects)))
                windows.append(len(rects))
            print(f"step={step:2} setup={setup:3} pixels_pct={100*mean(pixels)/(W*H):.1f} "
                  f"windows={mean(windows):.1f} max_windows={max(windows)}")
        print(f"step={step:2} hypothetical_ring_pct={ring_replay(canvas,step):.1f}")
    assert plan(forward[0],forward[0],128) == []


if __name__ == "__main__":
    run()

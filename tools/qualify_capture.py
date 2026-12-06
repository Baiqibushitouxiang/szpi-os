"""Check one saved camera UART run. Print JSON; exit 0 only for complete evidence."""
import argparse
import json
import math
import re
from dataclasses import dataclass
from pathlib import Path


PHASES = ("16a", "64a", "64b", "16b")
FRAME_BYTES = 320 * 240 * 2
TAG = re.compile(r"(?<![\w.])(check\.foreground|check\.resources|drv\.camera_rx|"
                 r"drv\.camera_block|drv\.camera|cam_hal):\s*(.*)")
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")


@dataclass
class Row:
    line: int
    tag: str
    msg: str
    fields: dict


class EvidenceError(ValueError):
    pass


def require(ok, description):
    if not ok:
        raise EvidenceError(description)


def one(rows, tag, prefix):
    matches = [r for r in rows if r.tag == tag and r.msg.startswith(prefix)]
    require(len(matches) == 1, f"{tag}: {prefix} expected once, found {len(matches)}")
    return matches[0]


def uint(row, key):
    value = row.fields.get(key, "")
    require(re.fullmatch(r"[0-9]{1,20}", value), f"line {row.line}: missing/invalid {key}")
    return int(value)


def equal(row, **expected):
    for key, value in expected.items():
        require(row.fields.get(key) == str(value), f"line {row.line}: expected {key}={value}")


def ratio(full, short):
    total = full + short
    return {"full": full, "short": short,
            "full_fraction": full / total if total else None,
            "short_fraction": short / total if total else None}


def histogram(summary, details, nodes, node_bytes, full, short):
    for row in details:
        equal(row, session=uint(summary, "session"))
    if not short:
        require(not details, "unexpected short-frame details for zero short frames")
        return {}
    first = one(details, "drv.camera_rx", f"session={uint(summary, 'session')} first_short_at=")
    start, end, run = (uint(first, k) for k in ("first_short_at", "last_short_at", "max_short_run"))
    require(1 <= start <= end <= full + short and 1 <= run <= short <= end - start + 1,
            "invalid short sequence or run")
    gaps = end - start + 1 - short
    require(run * (gaps + 1) >= short and (not gaps or run < short), "impossible short run")
    slots = first.fields.get("short_slot0/1/other", "").split("/")
    require(len(slots) == 3 and all(re.fullmatch(r"[0-9]{1,10}", s) for s in slots)
            and sum(map(int, slots)) == short and int(slots[2]) == 0, "invalid short counts by slot")
    first_idx, missing, frame, worst = (uint(first, k) for k in
                                         ("first_node", "node_missing", "frame_missing", "max_frame_missing"))
    require(0 < missing <= frame <= worst <= FRAME_BYTES and
            frame <= missing + (nodes - first_idx - 1) * node_bytes, "invalid frame deficit")
    bins = {}
    endpoints = set()
    for row in details:
        if row is first:
            continue
        idx, hits, lo, hi, a, b = (uint(row, k) for k in
                                   ("first_node", "hits", "node_missing_min", "node_missing_max",
                                    "first_at", "last_at"))
        require(idx < nodes and idx not in bins and 0 < lo <= hi <= min(node_bytes, worst)
                and start <= a <= b <= end and 1 <= hits <= b - a + 1
                and (hits > 1 or (a == b and lo == hi))
                and a not in endpoints and b not in endpoints, f"invalid histogram node {idx}")
        endpoints.update((a, b))
        bins[idx] = dict(hits=hits, first_at=a, last_at=b, missing_min=lo, missing_max=hi)
    initial = bins.get(first_idx, {})
    require(sum(v["hits"] for v in bins.values()) == short and initial.get("first_at") == start
            and end in endpoints and initial["missing_min"] <= missing <= initial["missing_max"],
            "histogram disagrees with short-frame summary")
    require(worst <= max(v["missing_max"] + (nodes - idx - 1) * node_bytes
                         for idx, v in bins.items()), "maximum frame deficit exceeds node evidence")
    return {"first_short_at": start, "last_short_at": end, "max_short_run": run,
            "max_frame_missing": worst, "short_by_slot": list(map(int, slots)), "bins": bins}


def session(rows, block):
    rx = [r for r in rows if r.tag == "drv.camera_rx"]
    summaries = [r for r in rx if "size" in r.fields]
    require(len(summaries) == 1, f"expected one camera session, found {len(summaries)}")
    s = summaries[0]
    cfg = one(rows, "drv.camera_block", "rx_block=")
    equal(cfg, rx_block=block, actual=block)
    node_bytes = uint(cfg, "bytes_per_node")
    nodes = uint(s, "nodes")
    equal(s, size="320x240", fb=2, histogram=1)
    require(nodes * node_bytes == FRAME_BYTES and node_bytes % block == 0, "invalid DMA geometry")
    geom = one(rows, "cam_hal", "buffer_size:")
    parsed = re.fullmatch(r"buffer_size: (\d+), half_buffer_size: (\d+), node_buffer_size: (\d+), "
                          r"node_cnt: (\d+), total_cnt: (\d+)", geom.msg)
    require(parsed and geom.line < cfg.line and int(parsed[1]) == FRAME_BYTES and
            int(parsed[3]) == node_bytes and int(parsed[4]) == nodes, "HAL DMA geometry mismatch")
    init = one(rows, "drv.camera", "initialized (")
    require(re.fullmatch(r"initialized \(PID 0x[\da-fA-F]+, format 0, 320x240, 20 MHz, "
                         r"2 fb in PSRAM, latest, direct=1\)", init.msg), "invalid preview configuration")
    alloc = [r for r in rows if r.tag == "cam_hal" and r.msg.startswith("Allocating ")]
    frames = [r for r in rows if r.tag == "cam_hal" and r.msg.startswith("Frame[")]
    require(len(alloc) == len(frames) == 2, "missing/extra frame buffers")
    addresses = []
    for i, (a, f) in enumerate(zip(alloc, frames)):
        size = re.fullmatch(r"Allocating (\d+) Byte frame buffer in PSRAM", a.msg)
        ptr = re.fullmatch(rf"Frame\[{i}\]: Offset: (\d+), Addr: (0x[\da-fA-F]+)", f.msg)
        require(size and ptr and cfg.line < a.line < f.line < init.line < s.line,
                f"invalid frame[{i}] allocation or event order")
        addr = int(ptr[2], 16)
        require(addr > 0 and addr % block == 0 and
                int(size[1]) >= FRAME_BYTES + int(ptr[1]), f"invalid frame[{i}] address/size")
        addresses.append(addr)
    require(abs(addresses[0] - addresses[1]) >= FRAME_BYTES, "frame buffers overlap")
    full, short = uint(s, "full"), uint(s, "short")
    irq, drop, idle, read, manual = (uint(s, k) for k in
                                      ("vsync_irq", "queue_drop", "task_idle", "task_read", "manual_sync"))
    elapsed = uint(s, "elapsed_us")
    require(full > 0 and elapsed > 0 and drop <= irq and full + short <= read and idle + read <= irq - drop,
            "invalid session counters")
    require(rx[0] is s, "session details precede summary")
    return {"session": uint(s, "session"), "summary_line": s.line, "actual": block, "fb": 2,
            "addresses": [hex(a) for a in addresses], "bytes_per_node": node_bytes, "nodes": nodes,
            **ratio(full, short), "elapsed_us": elapsed, "session_full_fps": 1e6 * full / elapsed,
            "vsync_irq": irq, "queue_drop": drop, "task_idle": idle, "task_read": read,
            "manual_sync": manual, **histogram(s, rx[1:], nodes, node_bytes, full, short)}


def timing(row, count):
    equal(row, intervals=count)
    fps = row.fields.get("fps", "")
    require(re.fullmatch(r"[0-9]{1,10}\.[0-9]{2}", fps) and float(fps) > 0, "invalid/missing FPS")
    median, p95 = uint(row, "median_us"), uint(row, "p95_us")
    require(0 < median <= p95, "invalid median/P95")
    return {"intervals": count, "fps": float(fps), "median_us": median, "p95_us": p95}


FG = "check.foreground"


def camera_evidence(row):
    return (row.tag in ("drv.camera_block", "drv.camera_rx") or
            (row.tag == "drv.camera" and row.msg.startswith("initialized (")) or
            (row.tag == "cam_hal" and row.msg.startswith(("buffer_size:", "Allocating ", "Frame["))))


def release_soak(rows, previous_session):
    # 每条 soak 标记消费其前的相机记录；只有预览或轮次结果前允许出现一个完整会话。
    events = iter(r for r in rows if camera_evidence(r) or
                  (r.tag == FG and r.msg.startswith("release_soak ")))

    def take(prefix, capture=False):
        evidence = []
        row = next(events, None)
        while capture and row and camera_evidence(row):
            evidence.append(row)
            row = next(events, None)
        require(row and row.tag == FG and row.msg.startswith("release_soak " + prefix),
                f"expected release_soak {prefix}, got {row.msg if row else 'end of log'}")
        return row, evidence

    begin, _ = take("begin ")
    equal(begin, block=64, seconds=90, cycles=8, wdt_monitor=1)
    require(previous_session is not None, "missing preceding A/B session")
    cycles, samples = [], []
    for i in range(9):
        row, evidence = take("cycle=" if i else "preview ", capture=True)
        try:
            cap = session(evidence, 64)
        except EvidenceError as exc:
            raise EvidenceError(f"line {row.line}, soak session {i}: {exc}") from exc
        require(cap["session"] == previous_session + i + 1,
                f"line {row.line}: nonconsecutive soak session {cap['session']}")
        equal(row, exited=1, lcd_errors=0, twdt=0, **{"pass": 1})
        if i:
            equal(row, cycle=i)
            cycles.append({"cycle": i, "first_screen_ms": uint(row, "first_screen_ms"), "capture": cap})
        else:
            equal(row, elapsed_ms=90000)
            frames, gap = uint(row, "frames"), uint(row, "max_gap_us")
            require(cap["elapsed_us"] >= 90_000_000 and 15 * 90 < frames - 1 and frames <= cap["full"],
                    "90 s window, displayed frame count or FPS threshold disagrees with evidence")
            require(0 < gap <= 500_000 and gap * frames >= 90_000_000, "invalid preview max gap")
            # 固件在固定窗口内用帧间隔数计算 FPS，截断至百分位。
            fps100 = (frames - 1) * 100 // 90
            equal(row, fps=f"{fps100 // 100}.{fps100 % 100:02d}")
            preview = {"elapsed_ms": 90000, "frames": frames, "fps": fps100 / 100,
                       "max_gap_us": gap, "capture": cap}
        sample, _ = take("home_sample=")
        equal(sample, home_sample=i)
        samples.append({key: uint(sample, key) for key in ("internal", "psram")})

    heap = {}
    for key in ("internal", "psram"):
        row, _ = take("heap=")
        values = [sample[key] for sample in samples]
        early, middle, late = (sorted(values[i:i+3])[1] for i in (0, 3, 6))
        equal(row, heap=key, early=early, middle=middle, late=late, stable=1)
        require(not early > middle > late, f"{key} heap medians continuously decreased")
        heap[key] = {"samples": values, "medians": [early, middle, late]}

    done, _ = take("complete=")
    equal(done, complete=1, preview=1, cycles="8/8", heap=1, twdt=0, prior_wdt=0, idle=1)
    require(next(events, None) is None, "unexpected camera evidence or release_soak marker after complete")
    return {"begin_line": begin.line, "complete_line": done.line, "preview": preview,
            "cycles": cycles, "heap": heap}


def image_checks(rows):
    def record(prefix, **fields):
        row = one(rows, FG, prefix)
        equal(row, **fields)
        return row

    record("capture_ab shutter ", block=64, fast=1)
    preview = record("preview pass=", **{"pass": 1})
    require(uint(preview, "valid") >= 24 and uint(preview, "live_intervals") >= 24 and
            uint(preview, "draw_intervals") >= 12 and uint(preview, "worker_invalidations") > 0,
            "insufficient live preview evidence")
    shot = record("shutter clicked=", clicked=1, buffer=1)
    digest = shot.fields.get("hash", "")
    require(re.fullmatch("[0-9a-fA-F]{8}", digest), "invalid shutter hash")
    saved = record("save committed=", committed=1, indexed=1)
    path = saved.fields.get("file", "")
    require(path.startswith("/sdcard/DCIM/") and path.lower().endswith(".bmp"), "missing photo path")
    record("bmp header=", header=1, rows=212, complete=1, unexpected_low_bits=0)
    for stage in ("bmp", "gallery", "reopen"):
        record(f"{stage} hash=", hash=digest, mismatches=0)
    record("saved=", saved=1, gallery=1, reopened=1, file=path, bmp=1, closed_to_grid=1, home=1)
    return {"file": path, "hash": digest}


def assess(lines):
    rows, errors = [], []
    started = False
    for n, raw in enumerate(lines, 1):
        line = ANSI.sub("", raw).strip()
        m = TAG.search(line)
        if m and m[1] == FG and m[2].startswith("capture_ab shutter "):
            started = True
        if started and re.search(r"ESP-ROM:|SZPI-OS Boot|Guru Meditation|assert failed:|"
                                 r"Task watchdog got triggered|A stack overflow in task", line):
            errors.append(f"line {n}: reset/fault during or after qualification")
        if m:
            pairs = re.findall(r"(?:^|\s)([\w/]+)=([^\s]+)", m[2])
            if started and len(dict(pairs)) != len(pairs):
                errors.append(f"line {n}: duplicate field")
            rows.append(Row(n, m[1], m[2], dict(pairs)))

    def checked(label, function, *args):
        try:
            return function(*args)
        except EvidenceError as exc:
            errors.append(f"{label}: {exc}")
            return None

    start = checked("start", one, rows, FG, "capture_ab shutter ")
    rows = [r for r in rows if start and r.line >= start.line]
    split = next((i for i, r in enumerate(rows) if r.tag == FG and r.msg.startswith("release_soak ")), len(rows))
    ab_rows = rows[:split]
    has_soak = split < len(rows) or any(r.tag == FG and "release_soak" in r.fields for r in rows)
    boundary = start.line if start else 0
    sessions = []
    order = []
    for row in ab_rows:
        phase = re.match(r"capture_ab (display|only) (\S+) pass=", row.msg) if row.tag == FG else None
        if row.tag == FG and row.msg.startswith("saved="):
            series, label, block = "shutter", "shutter", 64
        elif phase:
            series, label = phase.groups()
            order.append((series, label))
            block = 64 if label.startswith("64") else 16
        else:
            continue
        window = [r for r in ab_rows if boundary <= r.line <= row.line]
        data = checked(f"{series} {label}", session, window, block)
        entry = {"series": series, "phase": label, "line": row.line, "capture": data}
        sessions.append(entry)
        boundary = row.line + 1

    def verify():
        require(sessions and sessions[0]["series"] == "shutter" and
                sum(s["series"] == "shutter" for s in sessions) == 1, "missing/duplicate shutter session")
        only = any(r.msg.startswith(("capture_ab only ", "capture_ab sensor ", "capture_ab delivery "))
                   or "capture_only" in r.fields for r in rows if r.tag == FG)
        expected = [(series, p) for series in (("display", "only") if only else ("display",)) for p in PHASES]
        require(order == expected, f"phase order {order} differs from {expected}")
        ids = [s["capture"]["session"] for s in sessions if s["capture"]]
        require(ids and ids[0] > 0 and all(b == a+1 for a, b in zip(ids, ids[1:])),
                "missing, duplicated or out-of-order session IDs")
        require(not any(camera_evidence(r) and r.line >= boundary for r in ab_rows),
                "unassociated camera evidence after last phase")
        require(not any(r.tag == FG and r.msg.startswith("capture_ab ") for r in rows[split:]),
                "A/B evidence after release_soak started")
    checked("sessions", verify)

    def phase_metrics(entry, window):
        series, label = entry["series"], entry["phase"]
        prefix = f"capture_ab {series} {label} "
        status = one(window, FG, prefix + "pass=")
        equal(status, **{"pass": 1})
        if series == "only":
            equal(status, frames=66, intervals=64, err="ESP_OK", close="ESP_OK")
            require(not entry["capture"] or entry["capture"]["full"] >= uint(status, "frames"),
                    "delivered more frames than HAL accepted")
            return {name: timing(one(window, FG, f"capture_ab {name} {label} intervals="), 64)
                    for name in ("sensor", "delivery")}
        equal(status, attached=1, exited=1, lcd_errors=0, completed=66)
        require(uint(status, "requests") == sum(uint(status, k) for k in
                ("completed", "merged", "dropped", "pending")), "unaccounted display requests")
        return timing(one(window, FG, prefix + "intervals="), 64)

    for i, entry in enumerate(sessions):
        if entry["series"] == "shutter":
            continue
        limit = sessions[i+1]["line"] if i+1 < len(sessions) else math.inf
        window = [r for r in ab_rows if entry["line"] <= r.line < limit]
        entry["timing"] = checked(f"{entry['series']} {entry['phase']}", phase_metrics, entry, window)

    image = checked("image", image_checks, [r for r in rows if sessions and r.line <= sessions[0]["line"]])
    pooled = {}
    display = [s for s in sessions if s["series"] == "display"]
    only = [s for s in sessions if s["series"] == "only"]

    def pool(block):
        r = one(rows, FG, f"capture_ab display {block}_pooled intervals=")
        require(display and display[-1]["line"] < r.line, "pooled timing before display phases")
        t = timing(r, 128)
        phases = [s for s in display if s["phase"].startswith(str(block))]
        parts = [s["capture"] for s in phases if s["capture"]]
        if len(parts) == 2:
            t.update(ratio(sum(p["full"] for p in parts), sum(p["short"] for p in parts)))
        ts = [s["timing"] for s in phases if s["timing"]]
        if len(ts) == 2:
            # 两段等长。固件将每个 FPS 四舍五入到 0.01，按舍入区间核对调和平均。
            low, high = (2 / sum(1 / (v["fps"] + delta) for v in ts) for delta in (-.005, .005))
            require(low - .005001 <= t["fps"] <= high + .005001, "pooled FPS disagrees with phases")
            require(min(v["p95_us"] for v in ts) <= t["p95_us"] <= max(v["p95_us"] for v in ts),
                    "pooled P95 outside phase range")
        return t

    for block in (16, 64):
        pooled[str(block)] = checked(f"pooled {block}", pool, block)

    soak = None
    if has_soak:
        previous = sessions[-1]["capture"] if sessions else None
        soak = checked("release_soak", release_soak, rows[split:], previous["session"] if previous else None)

    def complete():
        done = one(rows, FG, "capture_ab display complete=")
        equal(done, complete=1, valid_phases="4/4", restored=1)
        for block in (16, 64):
            require(one(rows, FG, f"capture_ab display {block}_pooled ").line < done.line,
                    "display complete before pooled timings")
        final = one(rows, FG, "complete pass=")
        equal(final, scripts=1, capture_display=1, **{"pass": 1})
        if only or "capture_only" in final.fields:
            equal(final, capture_only=1)
            tail = one(rows, FG, "capture_ab only complete=")
            equal(tail, complete=1, valid_phases="4/4", restored16=1)
            require(only and done.line < only[0]["line"] <= only[-1]["line"] < tail.line,
                    "invalid capture-only boundaries")
            done = tail
        acceptance = one(rows, FG, "acceptance pass=")
        if has_soak:
            equal(final, release_soak=1)
            require(soak and done.line < soak["begin_line"] < soak["complete_line"] < acceptance.line,
                    "missing or out-of-order release_soak evidence")
        equal(acceptance, preview=1, shutter=1, saved=1, bmp=1, gallery=1, reopen=1, scripts=1, **{"pass": 1})
        resources = one(rows, "check.resources", "complete pass=")
        equal(resources, cold=1, audio=1, wifi=1, ble=1, **{"pass": 1})
        require(done.line < acceptance.line < final.line < resources.line, "invalid completion order")
        return {"foreground_line": final.line, "resources_line": resources.line}

    results = checked("complete", complete)
    comparison = None
    if not errors:
        base, candidate = pooled["16"], pooled["64"]
        comparison = {"fps_ratio_64_to_16": candidate["fps"] / base["fps"],
                      "p95_change_us": candidate["p95_us"] - base["p95_us"],
                      "short_change_percentage_points": 100 * (candidate["short_fraction"] - base["short_fraction"])}
    return {"passed": not errors, "conclusion": "PASS" if not errors else "NOT_QUALIFIED",
            "errors": errors, "image": image, "sessions": sessions, "display_pooled": pooled,
            "display_comparison": comparison, "capture_only_phases": [s["phase"] for s in only],
            "complete": results, "release_soak": soak}


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("log", type=Path)
    args = cli.parse_args()
    with args.log.open(encoding="utf-8-sig", errors="replace") as stream:
        result = assess(stream)
    print(json.dumps(result, indent=2))
    return 0 if result["passed"] else 1


if __name__ == "__main__":
    raise SystemExit(main())

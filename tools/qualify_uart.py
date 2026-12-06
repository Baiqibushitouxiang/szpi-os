"""Summarize one SZPI qualification log. Exit 0 only for a completed full run."""
import argparse
import json
import math
import re
import statistics
from collections import Counter
from pathlib import Path


def assess(lines):
    steps = Counter()
    values = {}
    faults = []
    drags = []
    swipes = []
    opened = []
    returned = []
    boots = sleeps = wakes = 0
    asleep = False
    phase_sleep_seen = False
    elapsed_ms = lcd_errors = render_stack = None
    completed = False
    for number, line in enumerate(lines, 1):
        if "szpi-os: ===== SZPI-OS Boot =====" in line:
            boots += 1
        if any(s in line for s in ("assert failed:", "Guru Meditation", "Task watchdog got triggered",
                                    "A stack overflow in task", "DMA TX underflow", "flush failed:")):
            faults.append(number)
        fields = dict(re.findall(r"(\w+)=([\w.\-]+)", line))
        if "board.endurance:" in line and "step" in fields:
            step = fields["step"]
            if fields.get("err") != "ESP_OK":
                faults.append(number)
            else:
                steps[step] += 1
                values[step] = int(fields["value"])
            elapsed_ms = int(fields["ms"])
        if "ui.bench:" in line and "swipe" in fields:
            swipes.append(int(fields["swipe"]))
            if fields.get("reached") != "1" or int(fields["frames"]) == 0:
                faults.append(number)
            if int(fields["swipe"]) >= 100:
                us = int(fields["release_us"])
                if us <= 0:
                    faults.append(number)
                else:
                    drags.append(us)
        if "ui.bench: about round=" in line or "ui.bench: home round=" in line:
            (opened if "about round=" in line else returned).append(int(fields["round"]))
            if fields.get("err") != "ESP_OK" or int(fields["large_frames"]) == 0:
                faults.append(number)
        in_swipes = len(returned) == 30 and len(swipes) < 200
        if "svc.power: sleep" in line:
            asleep = True
            if in_swipes:
                phase_sleep_seen = True
                sleeps += 1
        if "svc.power: wake" in line:
            if in_swipes and asleep:
                # The board can enter the first requested cycle already asleep.
                if not phase_sleep_seen and wakes == 0:
                    sleeps += 1
                wakes += 1
            asleep = False
        if "ui.bench: lcd_errors=" in line:
            lcd_errors = int(fields["lcd_errors"])
        if "ui.bench: complete passed=" in line:
            completed = fields["passed"] == "1"
            if "render_stack_min" in fields:
                render_stack = int(fields["render_stack_min"])
    drags.sort()
    median = statistics.median(drags) / 1000 if drags else None
    p95 = drags[math.ceil(len(drags) * 0.95) - 1] / 1000 if drags else None
    checks = {
        "single_boot": boots == 1,
        "full_duration": values.get("qualifier.begin") == 7200 and steps["qualifier.end"] == 1
            and elapsed_ms is not None and elapsed_ms >= 7_200_000,
        "recording": values.get("meeting.seconds") == 3600 and values.get("meeting.segments") == 12
            and values.get("meeting.committed") == 230_400_000 and steps["wav.verify"] == 12,
        "camera_and_reader": steps["gallery.pixels"] == steps["reader.page"] == steps["camera.close"] == 30,
        "navigation": opened == returned == list(range(30)) and swipes == list(range(200))
            and sleeps >= 20 and wakes >= 20,
        "latency": len(drags) == 100 and median <= 180 and p95 <= 220,
        "display": lcd_errors == 0,
        "firmware_pass": completed,
        "no_faults": not faults,
    }
    return {
        "passed": all(checks.values()), "checks": checks, "elapsed_ms": elapsed_ms,
        "camera_cycles": steps["camera.close"], "verified_wavs": steps["wav.verify"],
        "swipes": len(swipes), "drag_median_ms": median, "drag_p95_ms": p95,
        "sleep_wake_counts": [sleeps, wakes], "render_stack_min_bytes": render_stack,
        "fault_lines": faults,
    }


if __name__ == "__main__":
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("log", type=Path)
    args = cli.parse_args()
    with args.log.open(encoding="utf-8", errors="replace") as stream:
        result = assess(stream)
    print(json.dumps(result, indent=2))
    raise SystemExit(0 if result["passed"] else 1)

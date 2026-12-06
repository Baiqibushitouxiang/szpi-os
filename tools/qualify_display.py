"""检查一次 display_check 的 UART 记录，输出 JSON，完整通过时返回 0。"""
import argparse
import json
import re
from pathlib import Path


LAYERS = (0, 1, 2, 3, 4, 4, 3, 2, 1, 0)
CONFIG = ((0, 0), (1, 0), (1, 1), (1, 1), (2, 1))
GESTURES = ("slow", "reverse", "normal")
MEMORY = ("idle_internal", "dma_largest", "idle_psram")
ROWS = (
    "round lcd total_pixels direct_hits direct_fallbacks",
    "round layer lcd home period_ms pass targets wake lcd_errors",
    "round large flushes gesture_pixels large_pixels slowest_frame_us slowest_pixels max_gap_us",
    "round gap_n gap_p95_us compose_p95_us transfer_p95_us release_n release_p95_us "
    "reverse_p95_us slow_p95_us normal_p95_us",
    "round requests duplicate_requests empty_refresh idle_internal dma_largest idle_psram",
)
ANSI = re.compile(r"\x1b\[[0-?]*[ -/]*[@-~]")
TAG = re.compile(r"(?<![\w.])check\.display:\s*(.*)$")
LOG_TIME = re.compile(r"\bI\s*\((\d{1,12})\)\s*$")
FAULT = re.compile(r"Guru Meditation|assert failed:|stack overflow in task|watchdog got triggered|"
                   r"DMA TX underflow|flush failed:|direct SPI drain failed|Brownout detector",
                   re.IGNORECASE)


class EvidenceError(ValueError):
    pass


def require(condition, message):
    if not condition:
        raise EvidenceError(message)


def fields(message):
    result = {}
    for token in message.split():
        key, sep, value = token.partition("=")
        require(sep and key not in result, f"invalid or duplicate field {token!r}")
        if key in ("targets", "phases"):
            require(re.fullmatch(r"[0-9]{1,5}/[0-9]{1,5}", value), f"invalid {token}")
            result[key] = value
        else:
            require(re.fullmatch(r"[0-9]{1,20}", value), f"invalid {token}")
            result[key] = int(value)
    return result


def check_round(r, index, original_ms):
    layer = LAYERS[index]
    lcd, home = CONFIG[layer]
    require((r["layer"], r["lcd"], r["home"]) == (layer, lcd, home), "layer or mode mismatch")
    require(r["period_ms"] == (20 if layer >= 3 else original_ms) and original_ms > 0,
            "refresh period mismatch")
    require(r["pass"] == r["wake"] == 1 and r["lcd_errors"] == 0, "wake, LCD or round failure")
    require(r["targets"] == "15/15" and r["release_n"] == 15, "incomplete gesture targets")
    require(0 < r["gap_n"] == r["large"] - 15 and r["large"] <= 1536, "invalid frame/gap counts")
    require(r["large"] <= r["flushes"] and
            0 < r["slowest_pixels"] <= r["large_pixels"] <= r["gesture_pixels"] <= r["total_pixels"],
            "inconsistent flush/pixel counts")
    for key in ("compose_p95_us", "transfer_p95_us"):
        require(0 < r[key] <= r["slowest_frame_us"], f"invalid {key}")
    require(0 < r["gap_p95_us"] <= r["max_gap_us"], "invalid frame gap")
    releases = [r[f"{kind}_p95_us"] for kind in GESTURES]
    require(min(releases) > 0 and max(releases) == r["release_p95_us"],
            "inconsistent nearest-rank release P95")
    require(r["duplicate_requests"] <= r["requests"], "invalid duplicate requests")
    require(all(r[key] > 0 for key in MEMORY), "empty memory measurement")
    if lcd == 2:
        require(r["direct_hits"] > 0, "direct transfer path never hit")
    else:
        require(r["direct_hits"] == r["direct_fallbacks"] == 0, "unexpected direct transfer activity")


def compare(rounds):
    comparisons = []
    for layer in range(len(CONFIG)):
        forward, mirror = rounds[layer], rounds[-layer-1]
        pair = [forward, mirror]
        baselines = [rounds[0], rounds[-1]]
        # 每类单段 5 次、合计 10 次，最近秩 P95 在两种情况下都是最大值。
        release = {}
        for gesture in GESTURES:
            key = f"{gesture}_p95_us"
            observed = max(r[key] for r in pair)
            baseline = max(r[key] for r in baselines)
            release[gesture] = {"samples": 10, "pooled_p95_us": observed,
                                "delta_vs_baseline_us": observed - baseline}
        metrics = {}
        metric_keys = ["release_p95_us", "gap_p95_us", "compose_p95_us", "transfer_p95_us",
                       "slowest_frame_mpix_s"]
        if all("report_window_mpix_s" in r for r in rounds):
            metric_keys.append("report_window_mpix_s")
        for key in metric_keys:
            metrics[key] = {"per_round": [r[key] for r in pair],
                            "delta_vs_baseline": [r[key] - b[key] for r, b in zip(pair, baselines)]}
        comparisons.append({"layer": layer, "rounds": [r["round"] for r in pair],
                            "release_by_gesture": release, "paired_metrics": metrics})
    return comparisons


def assess(lines):
    rounds, errors, rows = [], [], []
    footer = None
    end_ms = None
    for line_no, raw in enumerate(lines, 1):
        line = ANSI.sub("", raw).strip()
        if FAULT.search(line) or (rows or rounds) and (
                "===== SZPI-OS Boot =====" in line or "ESP-ROM:esp32" in line):
            errors.append(f"line {line_no}: {line}")
        match = TAG.search(line)
        if not match:
            continue
        message = match[1]
        try:
            require(footer is None, "unexpected display evidence after completion")
            stamp = LOG_TIME.search(line[:match.start()])
            uart_ms = int(stamp[1]) if stamp else None
            if message.startswith("complete "):
                footer = fields(message.removeprefix("complete "))
                end_ms = uart_ms
                require(not rows and len(rounds) == 10, "incomplete ten-round run")
                require(footer.get("pass") == footer.get("restored") == 1 and
                        footer.get("phases") == "10/10" and footer.get("elapsed_ms", 0) > 0,
                        "firmware completion or restore failed")
                continue
            require(len(rounds) < len(LAYERS), "extra round")
            r = fields(message)
            require(r.get("round") == len(rounds) + 1, "out-of-order round")
            missing = set(ROWS[len(rows)].split()) - r.keys()
            require(not missing, f"missing {sorted(missing)} in record: {message}")
            if not rows and uart_ms is not None:
                r["report_ms"] = uart_ms
            for earlier in rows:
                for key in earlier.keys() & r.keys():
                    require(earlier[key] == r[key], f"conflicting {key} across records")
            rows.append(r)
            if len(rows) == len(ROWS):
                direct, summary, frame, timing, memory = rows
                rows = []
                require(direct["lcd"] == summary["lcd"], "conflicting LCD modes")
                result = {**direct, **summary, **frame, **timing, **memory}
                original_ms = rounds[0]["period_ms"] if rounds else result["period_ms"]
                check_round(result, len(rounds), original_ms)
                # 像素/微秒等于 MPix/s，分子分母来自同一最慢帧。
                result["slowest_frame_mpix_s"] = result["slowest_pixels"] / result["slowest_frame_us"]
                rounds.append(result)
        except EvidenceError as exc:
            errors.append(f"line {line_no}: {exc}")
            # 记录错位后不尝试用后续轮次补齐。
            break
    if footer is None:
        errors.append("missing display completion")
    full = len(rounds) == len(LAYERS)
    if full and footer and end_ms is not None and footer.get("elapsed_ms", 0) > 0 and all(
            "report_ms" in r for r in rounds):
        # 日志边界精度为毫秒。窗口含设置、等待和打印开销，不能当作 SPI 独占时长。
        previous_ms = end_ms - footer["elapsed_ms"]
        for r in rounds:
            interval_ms = r["report_ms"] - previous_ms
            if interval_ms <= 0:
                errors.append(f"round {r['round']}: UART timestamp did not advance")
                break
            r["report_window_ms"] = interval_ms
            r["report_window_mpix_s"] = r["total_pixels"] / (interval_ms * 1000)
            previous_ms = r["report_ms"]
    report = {"passed": False, "errors": errors, "rounds": rounds, "complete": footer,
              "comparisons": compare(rounds) if full else [],
              "frame_metric_scope": "large frames across all three gestures in each round",
              "min_free_bytes": {key: min(r[key] for r in rounds) for key in MEMORY} if rounds else {}}
    if full and footer and footer.get("elapsed_ms", 0) > 0:
        report["run_mpix_s_including_idle"] = sum(r["total_pixels"] for r in rounds) / (
            footer["elapsed_ms"] * 1000)
    # cfg 和传入 setter 的周期只能证明请求值。缺少独立实读字段时保留比较结果。
    readback_keys = ("actual_lcd", "actual_home", "actual_period_ms")
    requested_keys = ("lcd", "home", "period_ms")
    for r in rounds:
        if not all(k in r for k in readback_keys):
            r["mode_readback"] = "missing"
        elif any(r[a] != r[b] for a, b in zip(readback_keys, requested_keys)):
            r["mode_readback"] = "mismatch"
        else:
            r["mode_readback"] = "verified"
    report["mode_readback_verified"] = full and all(r["mode_readback"] == "verified" for r in rounds)
    if full and not report["mode_readback_verified"]:
        errors.append("LCD/Home/refresh-period readback missing or mismatched in rounds " +
                      ", ".join(str(r["round"]) for r in rounds if r["mode_readback"] != "verified"))
    report["passed"] = full and footer is not None and not errors
    return report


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

"""离线相机 UART 证据检查。不依赖设备、构建产物或历史日志。"""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import qualify_capture as qc


def camera(i, block):
    short = 4 if block == 16 else 0
    rows = [
        "cam_hal: buffer_size: 153600, half_buffer_size: 3840, node_buffer_size: 3840, node_cnt: 40, total_cnt: 41",
        f"drv.camera_block: rx_block={block} actual={block} bytes_per_node=3840",
        "cam_hal: Allocating 157504 Byte frame buffer in PSRAM",
        "cam_hal: Frame[0]: Offset: 64, Addr: 0x3C000040",
        "cam_hal: Allocating 157504 Byte frame buffer in PSRAM",
        "cam_hal: Frame[1]: Offset: 32, Addr: 0x3C080040",
        "drv.camera: initialized (PID 0x9b, format 0, 320x240, 20 MHz, 2 fb in PSRAM, latest, direct=1)",
        f"drv.camera_rx: session={i} elapsed_us=4000000 size=320x240 fb=2 nodes=40 vsync_irq=80 "
        f"queue_drop=0 task_idle=1 task_read={70+short} manual_sync=80 full=70 short={short} histogram=1",
    ]
    if short:
        rows += [
            f"drv.camera_rx: session={i} first_short_at=2 first_node=38 node_missing=32 frame_missing=64 "
            "last_short_at=11 max_frame_missing=96 max_short_run=2 short_slot0/1/other=3/1/0",
            f"drv.camera_rx: session={i} first_node=38 hits=2 node_missing_min=32 node_missing_max=64 first_at=2 last_at=3",
            f"drv.camera_rx: session={i} first_node=39 hits=2 node_missing_min=32 node_missing_max=64 first_at=9 last_at=11",
        ]
    return rows


def fixture(only=True):
    fg = "check.foreground: "
    path = "/sdcard/DCIM/IMG_001.bmp"
    rows = [fg + "capture_ab shutter block=64 fast=1", *camera(1, 64)]
    rows += [fg + line for line in [
        "preview pass=1 valid=32 live_intervals=30 draw_intervals=28 worker_invalidations=32",
        "shutter clicked=1 buffer=1 hash=00000012", f"save committed=1 indexed=1 file={path}",
        "bmp header=1 rows=212 complete=1 unexpected_low_bits=0", "bmp hash=00000012 mismatches=0",
        "gallery hash=00000012 mismatches=0", "reopen hash=00000012 mismatches=0",
        f"saved=1 gallery=1 reopened=1 file={path} bmp=1 closed_to_grid=1 home=1",
    ]]
    timings = "fps=20.00 median_us=50000 p95_us=52000"
    for i, name in enumerate(("16a", "64a", "64b", "16b")):
        rows.extend(camera(i + 2, int(name[:2])))
        rows += [fg + f"capture_ab display {name} pass=1 attached=1 requests=68 completed=66 "
                 "merged=1 dropped=1 pending=0 lcd_errors=0 exited=1",
                 fg + f"capture_ab display {name} intervals=64 {timings}"]
    for block in (16, 64):
        rows.append(fg + f"capture_ab display {block}_pooled intervals=128 {timings}")
    rows.append(fg + "capture_ab display complete=1 valid_phases=4/4 restored=1")
    if only:
        for i, name in enumerate(("16a", "64a", "64b", "16b")):
            rows.extend(camera(i + 6, int(name[:2])))
            rows.append(fg + f"capture_ab only {name} pass=1 frames=66 intervals=64 err=ESP_OK close=ESP_OK")
            for kind in ("sensor", "delivery"):
                rows.append(fg + f"capture_ab {kind} {name} intervals=64 {timings}")
        rows.append(fg + "capture_ab only complete=1 valid_phases=4/4 restored16=1")
    rows += [fg + "acceptance pass=1 preview=1 shutter=1 saved=1 bmp=1 gallery=1 reopen=1 scripts=1",
             fg + "complete pass=1 scripts=1 capture_display=1 " + ("capture_only=1 " if only else "") + "dma_free=12345",
             "check.resources: complete pass=1 cold=1 audio=1 wifi=1 ble=1 ble_state=1 dma_free=4567"]
    return "\n".join(f"I ({100+i}) {line}" for i, line in enumerate(rows))


def soak_records():
    fg = "check.foreground: release_soak "
    rows = [fg + "begin block=64 seconds=90 cycles=8 wdt_monitor=1"]
    internal = [97, 104, 101, 115, 111, 118, 116, 123, 120]
    psram = [6401, 6400, 6399, 6450, 6440, 6460, 6410, 6420, 6400]
    for i in range(9):
        cam = camera(i + 10, 64)
        if i == 0:
            cam[-1] = (cam[-1].replace("elapsed_us=4000000", "elapsed_us=90290391")
                       .replace("vsync_irq=80", "vsync_irq=1805").replace("task_read=70", "task_read=1804")
                       .replace("full=70", "full=1804"))
        rows.extend(cam)
        if i:
            rows.append(fg + f"cycle={i} first_screen_ms=500 exited=1 lcd_errors=0 twdt=0 pass=1")
        else:
            rows.append(fg + "preview pass=1 elapsed_ms=90000 frames=1800 fps=19.98 max_gap_us=77234 "
                        "lcd_errors=0 twdt=0 exited=1")
        rows.append(fg + f"home_sample={i} internal={internal[i]} psram={psram[i]}")
    rows += [fg + "heap=internal early=101 middle=115 late=120 stable=1",
             fg + "heap=psram early=6400 middle=6450 late=6410 stable=1",
             fg + "complete=1 preview=1 cycles=8/8 heap=1 twdt=0 prior_wdt=0 idle=1"]
    return "\n".join(rows)


def release_fixture(soak):
    rows = fixture().splitlines()
    pos = next(i for i, r in enumerate(rows) if "acceptance pass=" in r)
    rows[pos:pos] = soak.splitlines()
    return "\n".join(rows).replace("capture_only=1 dma_free=", "capture_only=1 release_soak=1 dma_free=")


class QualifyCaptureTest(unittest.TestCase):
    def test_complete_with_and_without_capture_only(self):
        for only in (False, True):
            with self.subTest(only=only):
                result = qc.assess(fixture(only).splitlines())
                self.assertTrue(result["passed"], result["errors"])
                self.assertIsNone(result["release_soak"])
                self.assertEqual(result["capture_only_phases"], list(qc.PHASES) if only else [])
                self.assertEqual([s["capture"]["session"] for s in result["sessions"]],
                                 list(range(1, 10 if only else 6)))
                pooled = result["display_pooled"]["16"]
                self.assertEqual((pooled["full"], pooled["short"], pooled["p95_us"]), (140, 8, 52000))
                self.assertAlmostEqual(pooled["short_fraction"], 8/148)
                self.assertEqual(result["display_comparison"]["fps_ratio_64_to_16"], 1.0)
                if only:
                    self.assertEqual(result["sessions"][-1]["timing"]["delivery"]["fps"], 20)

    def test_reject_corrupt_evidence(self):
        text = fixture()
        for old, new in (
            ("actual=64", "actual=16"), ("fb=2", "fb=1"), ("direct=1", "direct=0"),
            ("3C080040", "3C000040"), ("3C080040", "3C080020"), ("Frame[1]", "Frame[0]"),
            ("node_cnt: 40", "node_cnt: 41"), ("nodes=40", "nodes=39"), ("histogram=1", "histogram=0"),
            ("first_node=38 hits=2", "first_node=38 hits=1"), ("first_node=39 hits=2", "first_node=38 hits=2"),
            ("node_missing_min=32", "node_missing_min=96"), ("first_at=9", "first_at=2"),
            ("short_slot0/1/other=3/1/0", "short_slot0/1/other=2/1/0"),
            ("max_short_run=2", "max_short_run=4"), ("session=2 elapsed", "session=1 elapsed"),
            ("16a pass=1", "64a pass=1"), ("requests=68", "requests=66"), ("lcd_errors=0", "lcd_errors=1"),
            ("p95_us=52000", "p95_us=0"), ("16_pooled intervals=128", "16_pooled intervals=64"),
            ("16_pooled intervals=128 fps=20.00", "16_pooled intervals=128 fps=23.00"),
            ("16_pooled intervals=128 fps=20.00 median_us=50000 p95_us=52000",
             "16_pooled intervals=128 fps=20.00 median_us=50000 p95_us=54000"),
            ("rows=212", "rows=211"), ("gallery hash=00000012", "gallery hash=00000013"),
            ("mismatches=0", "mismatches=1"), ("bmp=1 closed_to_grid=1", "bmp=1 closed_to_grid=0"),
            ("capture_display=1", "capture_display=0"), ("capture_only=1", "capture_only=0"),
            ("complete pass=1 cold=1", "complete pass=0 cold=1"), ("restored16=1", "restored16=0"),
        ):
            with self.subTest(old=old):
                self.assertIn(old, text)
                result = qc.assess(text.replace(old, new, 1).splitlines())
                self.assertFalse(result["passed"], result)
                self.assertTrue(result["errors"])

    def test_cannot_borrow_or_invent_evidence(self):
        rows = fixture().splitlines()
        for marker in ("drv.camera_block:", "Frame[1]", "session=2 first_node=38 hits=",
                       "16a intervals=64", "64_pooled intervals=", "capture_ab delivery 16b",
                       "capture_ab shutter ", "capture_ab only complete=", "gallery hash=", "acceptance pass=",
                       "check.foreground: complete pass=", "check.resources: complete"):
            with self.subTest(marker=marker):
                damaged = rows.copy()
                damaged.pop(next(i for i, line in enumerate(rows) if marker in line))
                self.assertFalse(qc.assess(damaged)["passed"])
        self.assertFalse(qc.assess(rows + rows)["passed"])
        self.assertFalse(qc.assess(rows + ["ESP-ROM:esp32s3"])["passed"])
        self.assertFalse(qc.assess([])["passed"])

    def test_release_soak(self):
        result = qc.assess(release_fixture(soak_records()).splitlines())
        self.assertTrue(result["passed"], result["errors"])
        soak = result["release_soak"]
        self.assertEqual(soak["preview"]["capture"]["session"], 10)
        self.assertEqual(soak["preview"]["frames"], 1800)
        self.assertEqual(soak["preview"]["fps"], 19.98)
        self.assertEqual([(c["cycle"], c["capture"]["session"], c["capture"]["actual"])
                          for c in soak["cycles"]], [(i, 10+i, 64) for i in range(1, 9)])
        self.assertEqual(soak["heap"]["internal"]["medians"], [101, 115, 120])
        self.assertEqual(soak["heap"]["psram"]["medians"], [6400, 6450, 6410])

    def assert_unqualified(self, text):
        result = qc.assess(text.splitlines())
        self.assertFalse(result["passed"], result)
        self.assertEqual(result["conclusion"], "NOT_QUALIFIED")
        self.assertTrue(result["errors"])

    def test_soak_missing_evidence(self):
        rows = soak_records().splitlines()
        for idx, row in enumerate(rows):
            # 每个会话、结果和样本均逐条删除，不能从相邻轮或总通过标记补齐。
            with self.subTest(idx=idx, row=row):
                self.assert_unqualified(release_fixture("\n".join(rows[:idx] + rows[idx+1:])))
        self.assert_unqualified(release_fixture(""))
        self.assert_unqualified(release_fixture(soak_records()).replace(" release_soak=1", ""))
        self.assert_unqualified(release_fixture(soak_records()).replace(" release_soak=1", " release_soak=0"))

    def test_soak_tampered_counters_and_heap(self):
        original = soak_records()
        for old, new in (
            ("begin block=64", "begin block=16"), ("seconds=90", "seconds=89"), ("cycles=8 ", "cycles=7 "),
            ("wdt_monitor=1", "wdt_monitor=0"), ("actual=64", "actual=16"),
            ("session=18 ", "session=17 "), ("elapsed_us=90290391", "elapsed_us=89999999"),
            ("full=1804", "full=1799"), ("elapsed_ms=90000", "elapsed_ms=89999"),
            ("frames=1800 fps=19.98", "frames=1351 fps=15.00"), ("fps=19.98", "fps=19.99"),
            ("max_gap_us=77234", "max_gap_us=500001"), ("max_gap_us=77234", "max_gap_us=1"),
            ("cycle=3 ", "cycle=2 "), ("first_screen_ms=500", "first_screen_ms=-1"),
            ("exited=1", "exited=0"), ("lcd_errors=0", "lcd_errors=1"), ("twdt=0", "twdt=1"),
            ("home_sample=4", "home_sample=3"), ("internal=101 ", "internal=98 "),
            ("middle=6450", "middle=6451"), ("heap=psram", "heap=internal"), ("stable=1", "stable=0"),
            ("complete=1", "complete=0"), ("preview=1 cycles=8/8", "preview=0 cycles=8/8"),
            ("cycles=8/8", "cycles=7/8"), ("heap=1 ", "heap=0 "), ("prior_wdt=0", "prior_wdt=1"),
            ("idle=1", "idle=0"),
        ):
            with self.subTest(old=old, new=new):
                self.assertIn(old, original)
                self.assert_unqualified(release_fixture(original.replace(old, new)))
        rows = original.splitlines()
        for i in range(9):
            j = next(j for j, r in enumerate(rows) if f"home_sample={i} " in r)
            rows[j] = rows[j].split("internal=")[0] + f"internal={130-i//3} psram=" + rows[j].split("psram=")[1]
        j = next(j for j, r in enumerate(rows) if "heap=internal" in r)
        rows[j] = rows[j].split("early=")[0] + "early=130 middle=129 late=128 stable=1"
        self.assert_unqualified(release_fixture("\n".join(rows)))

    def test_soak_cannot_borrow_or_repeat_records(self):
        rows = soak_records().splitlines()
        sample = next(i for i, r in enumerate(rows) if "home_sample=3 " in r)
        register = next(i for i in range(sample, len(rows)) if "rx_block=" in rows[i])
        moved = rows.copy()
        moved.insert(sample, moved.pop(register))
        self.assert_unqualified(release_fixture("\n".join(moved)))
        for marker in ("begin ", "actual=64", "session=10 ", "cycle=1 ", "home_sample=2 ",
                       "heap=psram", "complete=1"):
            i = next(i for i, r in enumerate(rows) if marker in r)
            with self.subTest(marker=marker):
                self.assert_unqualified(release_fixture("\n".join(rows[:i] + [rows[i]] + rows[i:])))
        self.assert_unqualified(release_fixture("\n".join(rows + camera(19, 64))))

    def test_cli_exit_code_and_json(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "uart.log"
            for log, code in ((fixture(), 0), (fixture().rsplit("\n", 1)[0], 1),
                              (release_fixture(soak_records()), 0), (release_fixture(""), 1)):
                path.write_text("\x1b[32m" + log.replace("\n", "\x1b[0m\n\x1b[32m") + "\x1b[0m", encoding="utf-8")
                cli = subprocess.run([sys.executable, qc.__file__, str(path)], capture_output=True, text=True)
                self.assertEqual(cli.returncode, code, cli.stderr)
                self.assertEqual(json.loads(cli.stdout)["passed"], code == 0)


if __name__ == "__main__":
    unittest.main()

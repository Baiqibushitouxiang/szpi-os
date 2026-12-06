"""显示 UART 离线回归，保留实板日志的分行和字段顺序。"""
import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import qualify_display as qd


def fixture(readback=True):
    lines = []
    for index, layer in enumerate((0, 1, 2, 3, 4, 4, 3, 2, 1, 0), 1):
        lcd = (0, 1, 1, 1, 2)[layer]
        home = int(layer >= 2)
        period = 20 if layer >= 3 else 33
        prefix = f"I ({index * 13000}) check.display: round={index} "
        extra = f" actual_lcd={lcd} actual_home={home} actual_period_ms={period}" if readback else ""
        lines += [
            prefix + f"lcd={lcd} total_pixels=18045440 direct_hits={250 if lcd == 2 else 0} "
                     f"direct_fallbacks={16 if lcd == 2 else 0}",
            prefix + f"layer={layer} lcd={lcd} home={home} period_ms={period} pass=1 targets=15/15 "
                     f"wake=1 lcd_errors=0{extra}",
            prefix + "large=266 flushes=266 gesture_pixels=18045440 large_pixels=18045440 "
                     "slowest_frame_us=52492 slowest_pixels=67840 max_gap_us=62683",
            prefix + f"gap_n=251 gap_p95_us=61220 compose_p95_us={31000+index} transfer_p95_us=19921 "
                     f"release_n=15 release_p95_us={180000+index} reverse_p95_us={180000+index} "
                     f"slow_p95_us={170000+index} normal_p95_us={160000+index}",
            prefix + "requests=266 duplicate_requests=0 empty_refresh=0 idle_internal=135039 "
                     "dma_largest=110592 idle_psram=7837132",
        ]
    lines.append("I (130010) check.display: complete pass=1 phases=10/10 restored=1 elapsed_ms=130000")
    return lines


class DisplayTest(unittest.TestCase):
    def test_mirror_statistics_and_units(self):
        report = qd.assess(fixture())
        self.assertTrue(report["passed"], report["errors"])
        baseline, layer = report["comparisons"][:2]
        self.assertEqual(layer["rounds"], [2, 9])
        self.assertEqual(baseline["release_by_gesture"]["slow"]["pooled_p95_us"], 170010)
        self.assertEqual(layer["release_by_gesture"]["normal"]["delta_vs_baseline_us"], -1)
        self.assertEqual(layer["paired_metrics"]["compose_p95_us"]["per_round"], [31002, 31009])
        self.assertEqual(layer["paired_metrics"]["compose_p95_us"]["delta_vs_baseline"], [1, -1])
        self.assertNotIn("pooled_p95_us", layer["paired_metrics"]["compose_p95_us"])
        self.assertAlmostEqual(report["rounds"][0]["slowest_frame_mpix_s"], 67840 / 52492)
        self.assertAlmostEqual(report["run_mpix_s_including_idle"], 18045440 * 10 / 130000000)
        self.assertAlmostEqual(layer["paired_metrics"]["report_window_mpix_s"]["per_round"][0],
                               18045440 / 13000000)
        self.assertEqual(report["min_free_bytes"]["dma_largest"], 110592)

    def test_readback_missing_or_mismatched(self):
        report = qd.assess(fixture(False))
        self.assertFalse(report["passed"])
        self.assertEqual(len(report["comparisons"]), 5)
        self.assertEqual(report["rounds"][4]["mode_readback"], "missing")
        for field in ("actual_period_ms=33", "actual_lcd=0", "actual_home=0"):
            with self.subTest(field=field):
                rows = fixture()
                rows[1] = rows[1].replace(field, field.split("=")[0] + "=9")
                report = qd.assess(rows)
                self.assertFalse(report["passed"])
                self.assertEqual(report["rounds"][0]["mode_readback"], "mismatch")

    def test_order_and_boundaries(self):
        rows = fixture()
        for sequence in (rows[5:], rows[:-2] + [rows[-1]], rows[:-1], rows + rows,
                         rows[:5] + rows[:5] + rows[5:], [rows[1], rows[0]] + rows[2:],
                         rows[:10] + ["ESP-ROM:esp32s3-20210327"] + rows[10:]):
            with self.subTest(lines=len(sequence)):
                self.assertFalse(qd.assess(sequence)["passed"])

    def test_reversed_uart_time_and_conflicting_records(self):
        rows = fixture()
        rows[5] = rows[5].replace("I (26000)", "I (12000)")
        report = qd.assess(rows)
        self.assertFalse(report["passed"])
        self.assertNotIn("report_window_mpix_s", report["comparisons"][0]["paired_metrics"])
        rows = fixture()
        rows[4] += " targets=14/15"
        self.assertIn("conflicting targets", qd.assess(rows)["errors"][0])

    def test_firmware_pass_cannot_hide_bad_evidence(self):
        for old, new in (
            ("targets=15/15", "targets=14/15"), ("lcd_errors=0", "lcd_errors=1"), ("wake=1", "wake=0"),
            ("layer=4", "layer=3"), ("direct_hits=250", "direct_hits=0"),
            ("period_ms=33", "period_ms=0"), ("release_n=15", "release_n=14"),
            ("gap_n=251", "gap_n=260"), ("release_p95_us=180001", "release_p95_us=17"),
            ("direct_hits=0", "direct_hits=1"), ("requests=266", "requests=266 requests=266"),
            ("dma_largest=110592", "dma_largest=0"), ("idle_psram=7837132", "idle_psram=broken"),
            ("idle_internal=135039", "idle_internal=-1"), ("restored=1", "restored=0"),
            ("phases=10/10", "phases=9/10"), ("pass=1", "pass=0"),
        ):
            with self.subTest(old=old, new=new):
                original = "\n".join(fixture())
                self.assertIn(old, original)
                self.assertFalse(qd.assess(original.replace(old, new, 1).splitlines())["passed"])

    def test_faults_noise_and_cli(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "capture.log"
            for additional, exit_code in (("I (123) svc.power: wake", 0),
                                         ("E (999) lcd: flush failed: ESP_FAIL", 1)):
                rows = fixture()
                rows.insert(3, additional)
                path.write_text("\r\n".join("\x1b[32m" + s + "\x1b[0m" for s in rows), encoding="utf-8")
                cmd = subprocess.run([sys.executable, "-B", qd.__file__, str(path)],
                                     capture_output=True, text=True)
                self.assertEqual(cmd.returncode, exit_code, cmd.stderr)
                self.assertEqual(json.loads(cmd.stdout)["passed"], exit_code == 0)


if __name__ == "__main__":
    unittest.main()

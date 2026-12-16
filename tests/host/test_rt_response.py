"""Synthetic tests only. No board timing data is embedded here."""
import hashlib
import json
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

HARDWARE = Path(__file__).resolve().parents[1] / "hardware"
sys.path.insert(0, str(HARDWARE))
from check_gpio import COUNT, DEADLINE_NS, PERIOD_NS, trace
from rt_response import analyze


class ResponseTest(unittest.TestCase):
    def setUp(self):
        self.sha = hashlib.sha256(b"test").hexdigest()
        self.model = dict(board="test", image_sha256=self.sha, bounds_source="synthetic",
                          period_ns=PERIOD_NS, deadline_ns=DEADLINE_NS,
                          path_wcet_ns=750000, release_jitter_ns=50000, blocking_ns=100000,
                          interference=[dict(name="timer", min_interval_ns=1000000,
                                             wcet_ns=100000, jitter_ns=0)])

    def evaluate(self, **changes):
        return analyze(json.dumps(dict(self.model, **changes)), "test", self.sha,
                       PERIOD_NS, DEADLINE_NS)

    def test_boundary(self):
        self.assertEqual(self.evaluate()["conditional_bound_ns"], 1000000)
        self.model["interference"][0]["jitter_ns"] = 1
        bound = self.evaluate()
        self.assertEqual(bound["conditional_bound_ns"], 1100000)
        self.assertEqual(bound["interference_ns"], {"timer": 200000})
        self.assertEqual(self.evaluate(interference=[], path_wcet_ns=1850000)["margin_ns"], 0)

    def test_invalid_model(self):
        for changes in [dict(board="other"), dict(image_sha256="other"), dict(deadline_ns=1),
                        dict(period_ns=1), dict(bounds_source=""), dict(blocking_ns=-1),
                        dict(path_wcet_ns=True), dict(release_jitter_ns=1.0), dict(typo=1),
                        dict(interference=self.model["interference"] * 2),
                        dict(interference=[{}]), dict(path_wcet_ns=1800000)]:
            with self.subTest(changes=changes), self.assertRaises(ValueError):
                self.evaluate(**changes)

    def test_board_trace(self):
        log = ("BBB_RT timer=2 hz=24000000 irq=68 gpio=98 pll=1234 m2=1\n"
               "BBB_BUDGET grant_us=500 used_us=525 irq=1\n"
               "BBB_LOCK max_ticks=4 samples=32\n"
               "BBB_TIMING masked_ticks=7 late_ticks=16 faults=0 stress=0\n"
               "BBB_CONTROLLER faults=0\n")
        log += "".join(f"BBB_EDGE {i} 50 {i} 70\n" for i in range(1, COUNT+1))
        self.assertEqual(trace(log, 77, "baseline")["at_worst_external_event"]["control_ns"], 77)
        stress = log.replace("stress=0", "stress=1")
        success = "BBB_LAB PASS copies=20000 bytes=16384 reports=34 pru=1002 watchdog=stopped\n"
        self.assertEqual(trace(stress+success, 1, "stress")["dma_bytes"], 20000*16384)
        for bad in (log.replace("EDGE 1 ", "EDGE 2 "), log.replace("used_us=525", "used_us=1200"),
                    log.replace("max_ticks=4", "max_ticks=12"),
                    log.replace("faults=0", "faults=1"), log.replace("98 pll", "96 pll"),
                    log + success, log + log, stress, stress + success.replace("20000", "1")):
            with self.assertRaises(ValueError):
                trace(bad, 1, None)

    def test_cli(self):
        with tempfile.TemporaryDirectory() as directory:
            d = Path(directory)
            (d / "image").write_bytes(b"test")
            (d / "serial").write_text("GPIO READY input=12 output=13\n"
                                      "RT_LOOP PASS source=irq samples=1000\n")
            (d / "model").write_text(json.dumps(self.model))
            with (d / "edges").open("w") as stream:
                print("timestamp_ns,channel,level", file=stream)
                for i in range(COUNT):
                    t = i * PERIOD_NS
                    print(f"{t},in,1\n{t+999999},out,{1 - i % 2}", file=stream)
            command = [sys.executable, HARDWARE / "check_gpio.py",
                       "edges", "--image", "image", "--serial", "serial", "--board-id", "test",
                       "--model", "model", "--uncertainty-ns"]
            report = json.loads(subprocess.check_output(command + ["1"], cwd=d))
            self.assertEqual(report["observed_upper_ns"], report["analysis"]["conditional_bound_ns"])
            rejected = subprocess.run(command + ["2"], cwd=d, capture_output=True)
            self.assertNotEqual(rejected.returncode, 0)
            self.assertIn(b"exceeds the model bound", rejected.stderr)


if __name__ == "__main__":
    unittest.main()

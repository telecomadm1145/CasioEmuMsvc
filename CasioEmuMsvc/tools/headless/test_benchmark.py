"""Protect paired benchmark ordering and cross-engine correctness checks."""
import contextlib
import io
import json
import pathlib
import sys
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import benchmark


class BenchmarkTests(unittest.TestCase):
    def test_counts_keep_integer_precision(self):
        output = ("ticks 9007199254740993\ninstructions 9007199254740995\n"
                  "wall time 1.0\nticks/s 2.0\nMIPS 3.0\ntime in CPU 4.0\nstate hash abc\n")
        with patch.object(benchmark.subprocess, "run", return_value=SimpleNamespace(returncode=0, stdout=output)):
            run = benchmark.run_benchmark("tool", "model", {"boot": 0, "ticks": 1, "keys": []}, "reference")
        self.assertEqual(run["ticks"], 9007199254740993)
        self.assertEqual(run["instructions"], 9007199254740995)

    def run_case(self, root, extra, fake_run):
        root = pathlib.Path(root)
        tool = root / "tool.exe"
        tool.touch()
        model = root / "models" / "test"
        model.mkdir(parents=True)
        (model / "config.json").write_text("{}", encoding="utf-8")
        out = root / "report.json"
        argv = ["benchmark.py", "--tool", str(tool), "--models", str(model.parent),
                "--out", str(out), "--workload", "boot", *extra]
        with patch.object(sys, "argv", argv), patch.object(benchmark, "run_benchmark", side_effect=fake_run):
            with contextlib.redirect_stdout(io.StringIO()):
                benchmark.main()
        return json.loads(out.read_text(encoding="utf-8"))

    @staticmethod
    def sample(engine):
        return {"ticks": 100, "instructions": 20, "wall_seconds": 1 if engine == "reference" else 0.8,
                "mticks_per_second": 0.1, "mips": 0.02, "cpu_percent_estimate": 10,
                "state_hash": "abc", "stdout": "raw output"}

    def test_alternating_pairs_and_speedup(self):
        calls = []

        def fake_run(tool, model, workload, engine):
            calls.append(engine)
            return self.sample(engine)

        with tempfile.TemporaryDirectory() as root:
            report = self.run_case(root, ["--compare-engines", "--repeat", "4"], fake_run)
        self.assertEqual(calls, ["reference", "predecoded", "predecoded", "reference"] * 2)
        self.assertTrue(report["complete"])
        self.assertEqual([len(result["runs"]) for result in report["results"]], [4, 4])
        self.assertEqual(report["comparisons"][0]["median_speedup_percent"], 25)
        self.assertEqual(report["comparisons"][0]["orders"][1], ["predecoded", "reference"])

    def test_state_or_count_mismatch_leaves_report_incomplete(self):
        for field, value in (("state_hash", "def"), ("instructions", 21), ("ticks", 101)):
            with self.subTest(field=field), tempfile.TemporaryDirectory() as root:
                def fake_run(tool, model, workload, engine):
                    result = self.sample(engine)
                    if engine == "predecoded":
                        result[field] = value
                    return result

                with self.assertRaisesRegex(RuntimeError, "state/count mismatch"):
                    self.run_case(root, ["--compare-engines", "--repeat", "2"], fake_run)
                report = json.loads((pathlib.Path(root) / "report.json").read_text(encoding="utf-8"))
                self.assertFalse(report["complete"])

    def test_single_engine_still_runs_requested_repetitions(self):
        calls = []

        def fake_run(tool, model, workload, engine):
            calls.append(engine)
            return self.sample(engine)

        with tempfile.TemporaryDirectory() as root:
            report = self.run_case(root, ["--engine", "predecoded", "--repeat", "3"], fake_run)
        self.assertEqual(calls, ["predecoded"] * 3)
        self.assertEqual(report["engine"], "predecoded")
        self.assertEqual(report["comparisons"], [])
        self.assertTrue(report["complete"])

    def test_scheduler_pairs_hold_engine_fixed(self):
        calls = []

        def fake_run(tool, model, workload, engine, scheduler):
            calls.append((engine, scheduler))
            return self.sample("reference" if scheduler == "tick" else "predecoded")

        with tempfile.TemporaryDirectory() as root:
            report = self.run_case(root, ["--engine", "reference", "--compare-schedulers", "--repeat", "4"], fake_run)
        self.assertEqual(calls, [("reference", scheduler) for scheduler in ["tick", "events", "events", "tick"] * 2])
        self.assertEqual(report["comparisons"][0]["dimension"], "scheduler")
        self.assertEqual(report["comparisons"][0]["median_speedup_percent"], 25)
        self.assertEqual(report["scheduler"], "paired")


if __name__ == "__main__":
    unittest.main()

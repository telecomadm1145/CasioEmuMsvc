"""Checks that regression failures cannot silently create or replace references."""
import contextlib
import io
import pathlib
import sys
import tempfile
import unittest
from unittest.mock import patch
from types import SimpleNamespace

import regress


class RegressionTests(unittest.TestCase):
    def test_first_difference_reports_previous_checkpoint(self):
        with tempfile.TemporaryDirectory() as root:
            a, b = pathlib.Path(root) / "a", pathlib.Path(root) / "b"
            a.write_text("# old header\nC 1\nC 2\nE 3\n", encoding="utf-8")
            b.write_text("# new header\n# extra header\nC 1\nC 9\nE 3\n", encoding="utf-8")
            self.assertEqual(regress.first_difference(a, b), ("C 1", "C 2", "C 9"))
            b.write_text("C 1\nC 2\n", encoding="utf-8")
            self.assertEqual(regress.first_difference(a, b), ("C 2", "E 3", "<eof>"))

    def test_incomplete_and_paused_traces_fail(self):
        with tempfile.TemporaryDirectory() as root:
            out = pathlib.Path(root) / "result.trace"
            for trace in ("", "C 1\n", "E 1 2 ab cd paused\n"):
                out.write_text(trace, encoding="utf-8")
                with patch.object(regress.subprocess, "run") as run:
                    run.return_value.returncode = 0
                    with self.assertRaises(RuntimeError):
                        regress.run_trace("tool", "model", {"boot": 0, "ticks": 1, "keys": []}, out)

    def test_missing_reference_and_same_output_are_rejected(self):
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            tool = root / "tool.exe"
            tool.touch()
            model = root / "models" / "test"
            model.mkdir(parents=True)
            (model / "config.json").write_text("{}", encoding="utf-8")
            golden = root / "golden"
            base = ["regress.py", "--tool", str(tool), "--models", str(model.parent),
                    "--golden", str(golden), "--workload", "boot"]
            for extra in ([], ["--out", str(golden), "--update"], ["--model", "typo"],
                          ["--workload", "typo"]):
                with patch.object(sys, "argv", base + extra), patch.object(regress, "run_trace") as run:
                    with contextlib.redirect_stderr(io.StringIO()), self.assertRaises(SystemExit) as result:
                        regress.main()
                    self.assertEqual(result.exception.code, 2)
                    run.assert_not_called()
            self.assertFalse(golden.exists())

    def test_custom_key_timing_is_forwarded(self):
        args = regress.workload_args({"boot": 0, "ticks": 1, "keys": ["0x60"], "hold": 17, "gap": 23})
        self.assertEqual(args[args.index("--hold") + 1], "17")
        self.assertEqual(args[args.index("--gap") + 1], "23")

    def test_menu_keys_are_chosen_per_model(self):
        workload = {"boot": 0, "ticks": 1, "menu": ["0x46"], "menu_by_model": {"other": ["0x35", "0x20"]},
                    "keys": ["0x60"]}
        args = regress.workload_args(workload, "fx-82CN CW")
        self.assertEqual(args[args.index("--keys") + 1], "0x46,0x60")
        args = regress.workload_args(workload, "other")
        self.assertEqual(args[args.index("--keys") + 1], "0x35,0x20,0x60")
        args = regress.workload_args({"boot": 0, "ticks": 1, "keys": []})
        self.assertNotIn("--keys", args)

    def test_engine_difference_fails_without_changing_golden(self):
        with tempfile.TemporaryDirectory() as root:
            root = pathlib.Path(root)
            tool = root / "tool.exe"
            tool.touch()
            model = root / "models" / "test"
            model.mkdir(parents=True)
            (model / "config.json").write_text("{}", encoding="utf-8")
            golden = root / "golden"
            golden.mkdir()
            reference = golden / "test.boot.trace"
            reference.write_text("E 1 1 ab cd\n", encoding="utf-8")
            argv = ["regress.py", "--tool", str(tool), "--models", str(model.parent),
                    "--golden", str(golden), "--workload", "boot", "--compare-engines"]

            def fake_trace(tool, model, workload, out, extra_args=()):
                # v1 agrees with the golden; only the newly compared state differs.
                different = "--full-state" in extra_args and "predecoded" in extra_args
                out.write_text("E 1 1 ff cd\n" if different else "E 1 1 ab cd\n", encoding="utf-8")
                return 0.0

            with patch.object(sys, "argv", argv), patch.object(regress, "run_trace", side_effect=fake_trace) as run:
                with contextlib.redirect_stdout(io.StringIO()), self.assertRaises(SystemExit) as result:
                    regress.main()
                self.assertEqual(result.exception.code, 1)
                self.assertEqual(run.call_count, 3)
            self.assertEqual(reference.read_text(encoding="utf-8"), "E 1 1 ab cd\n")

    def test_failed_or_missing_scheduler_check_cannot_pass(self):
        for returncode, output in ((1, "scheduler check passed:"), (0, "no check ran")):
            with self.subTest(returncode=returncode), tempfile.TemporaryDirectory() as root:
                root = pathlib.Path(root)
                tool = root / "tool.exe"
                tool.touch()
                model = root / "models" / "test"
                model.mkdir(parents=True)
                (model / "config.json").write_text("{}", encoding="utf-8")
                golden = root / "golden"
                golden.mkdir()
                reference = golden / "test.boot.trace"
                reference.write_text("E 1 1 ab cd\n", encoding="utf-8")
                argv = ["regress.py", "--tool", str(tool), "--models", str(model.parent),
                        "--golden", str(golden), "--workload", "boot", "--compare-schedulers"]

                def fake_trace(tool, model, workload, out, extra_args=()):
                    out.write_text("E 1 1 ab cd\n", encoding="utf-8")
                    return 0.0

                with patch.object(sys, "argv", argv), patch.object(regress, "run_trace", side_effect=fake_trace), \
                     patch.object(regress.subprocess, "run", return_value=SimpleNamespace(
                         returncode=returncode, stdout=output, stderr="failure")):
                    with contextlib.redirect_stdout(io.StringIO()), self.assertRaisesRegex(RuntimeError, "scheduler check failed"):
                        regress.main()
                self.assertEqual(reference.read_text(encoding="utf-8"), "E 1 1 ab cd\n")


if __name__ == "__main__":
    unittest.main()

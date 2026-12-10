#!/usr/bin/env python3
"""Run the headless workloads and compare their traces against golden traces.

Golden traces depend on ROMs that are not in the repository, so they live in a
local directory chosen by the caller. Typical use:

  # once, with a known-good build
  python regress.py --tool path/to/cemu_headless --models D:/models --golden D:/golden --update

  # after every change
  python regress.py --tool path/to/cemu_headless --models D:/models --golden D:/golden

Every subdirectory of --models that contains a config.json/config.bin is a
model. Use --model NAME (repeatable) to restrict the run, and --workload NAME
(repeatable) to pick workloads from workloads.json.

A workload's keys are its "menu" keys followed by "keys". Models whose HOME or
menu layout differs get their own menu keys in "menu_by_model", keyed by model
directory name.
"""
import argparse
import json
import pathlib
import shutil
import subprocess
import sys
import time

HERE = pathlib.Path(__file__).resolve().parent


def find_models(root, names):
    models = []
    for d in sorted(pathlib.Path(root).iterdir()):
        if not d.is_dir():
            continue
        if not ((d / "config.json").exists() or (d / "config.bin").exists()):
            continue
        if names and d.name not in names:
            continue
        models.append(d)
    return models


def workload_keys(workload, model=None):
    """Keys for a model directory name: its menu keys (or the default), then keys."""
    menu = workload.get("menu_by_model", {}).get(model, workload.get("menu", []))
    return [*menu, *workload["keys"]]


def workload_args(workload, model=None):
    args = ["--boot", str(workload["boot"]), "--ticks", str(workload["ticks"]),
           "--checkpoint", str(workload.get("checkpoint", 100000)),
           "--state-every", str(workload.get("state_every", 10))]
    keys = workload_keys(workload, model)
    if keys:
        args += ["--keys", ",".join(keys)]
    for option in ("hold", "gap"):
        if option in workload:
            args += [f"--{option}", str(workload[option])]
    return args


def run_trace(tool, model, workload, out, extra_args=()):
    cmd = [str(tool), "trace", str(model), str(out), *workload_args(workload, pathlib.Path(model).name), *extra_args]
    start = time.perf_counter()
    proc = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True, errors="replace")
    elapsed = time.perf_counter() - start
    if proc.returncode != 0:
        raise RuntimeError(f"{' '.join(cmd)} failed ({proc.returncode}):\n{proc.stderr[-2000:]}")
    lines = out.read_text(encoding="utf-8").splitlines()
    if not lines or not lines[-1].startswith("E ") or lines[-1].endswith(" paused"):
        raise RuntimeError(f"incomplete or paused trace: {out}")
    return elapsed


def first_difference(a, b):
    la = [l for l in a.read_text(encoding="utf-8").splitlines() if not l.startswith("#")]
    lb = [l for l in b.read_text(encoding="utf-8").splitlines() if not l.startswith("#")]
    prev = ""
    for x, y in zip(la, lb):
        if x != y:
            return prev, x, y
        prev = x
    if len(la) != len(lb):
        return prev, la[len(lb)] if len(la) > len(lb) else "<eof>", lb[len(la)] if len(lb) > len(la) else "<eof>"
    return None


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--tool", required=True, help="path to cemu_headless")
    ap.add_argument("--models", required=True, help="directory containing unpacked model folders")
    ap.add_argument("--golden", required=True, help="directory holding golden traces")
    ap.add_argument("--out", help="directory for fresh traces (default: <golden>/../traces-latest)")
    ap.add_argument("--model", action="append", default=[], help="only run this model folder name")
    ap.add_argument("--workload", action="append", default=[], help="only run this workload")
    ap.add_argument("--update", action="store_true", help="overwrite the golden traces with this run")
    ap.add_argument("--engine", choices=("reference", "predecoded", "jit"), help="select the U8 engine")
    ap.add_argument("--compare-jit", action="store_true",
                    help="also run engine-check: predecoded vs JIT with batches, compared every 100000 ticks")
    ap.add_argument("--compare-engines", action="store_true",
                    help="also compare reference/predecoded v2 full-state traces for every workload")
    ap.add_argument("--compare-schedulers", action="store_true",
                    help="also compare variable-size event slices against single ticks, including clock/IRQ state")
    args = ap.parse_args()

    tool = pathlib.Path(args.tool).resolve()
    if not tool.exists():
        sys.exit(f"tool not found: {tool}")
    args.tool = tool
    workloads = json.loads((HERE / "workloads.json").read_text(encoding="utf-8"))["workloads"]
    unknown = set(args.workload) - workloads.keys()
    if unknown:
        ap.error(f"unknown workload(s): {', '.join(sorted(unknown))}")
    if args.workload:
        workloads = {k: v for k, v in workloads.items() if k in args.workload}
    models = find_models(args.models, set(args.model))
    unknown = set(args.model) - {m.name for m in models}
    if unknown:
        ap.error(f"unknown model(s): {', '.join(sorted(unknown))}")
    if not models or not workloads:
        sys.exit("nothing to run (check --models/--model/--workload)")

    golden = pathlib.Path(args.golden).resolve()
    out_dir = pathlib.Path(args.out).resolve() if args.out else golden.parent / "traces-latest"
    if out_dir == golden:
        ap.error("--out must differ from --golden so a run cannot overwrite its reference")
    if not args.update:
        missing = [golden / f"{model.name}.{name}.trace" for model in models for name in workloads
                   if not (golden / f"{model.name}.{name}.trace").is_file()]
        if missing:
            ap.error(f"missing {len(missing)} golden trace(s), starting with {missing[0]}; "
                     "use --update explicitly with a known-good build")
    golden.mkdir(parents=True, exist_ok=True)
    out_dir.mkdir(parents=True, exist_ok=True)

    failures = 0
    for model in models:
        for name, workload in workloads.items():
            trace_name = f"{model.name}.{name}.trace"
            fresh = out_dir / trace_name
            elapsed = run_trace(args.tool, model, workload, fresh,
                                ["--engine", args.engine] if args.engine else [])
            ref = golden / trace_name
            if args.update:
                shutil.copyfile(fresh, ref)
                status = "UPDATED"
            else:
                diff = first_difference(ref, fresh)
                if diff is None:
                    status = "ok"
                else:
                    failures += 1
                    status = "DIFF\n    last equal: %s\n    golden:     %s\n    this run:   %s" % diff
            end = fresh.read_text(encoding="utf-8").splitlines()[-1]
            print(f"{model.name:28} {name:6} {elapsed:6.2f}s  {status}  [{end}]")
            if args.compare_engines:
                paths = [out_dir / f"{model.name}.{name}.{engine}.full.trace"
                         for engine in ("reference", "predecoded")]
                for engine, path in zip(("reference", "predecoded"), paths):
                    run_trace(args.tool, model, workload, path, ["--engine", engine, "--full-state"])
                diff = first_difference(*paths)
                if diff is not None:
                    failures += 1
                    print("    engine DIFF\n    last equal: %s\n    reference:  %s\n    predecoded: %s" % diff)
                else:
                    print("    engines agree (v2 full CPU state and serialized machine state)")
            if args.compare_jit:
                proc = subprocess.run([str(args.tool), "engine-check", str(model), *workload_args(workload, model.name),
                                       "--engine", "jit"], capture_output=True, text=True, errors="replace")
                if proc.returncode or "engine check passed:" not in proc.stdout:
                    raise RuntimeError(f"JIT engine check failed: {model.name}/{name}\n"
                                       f"{proc.stdout[-1500:]}\n{proc.stderr[-1500:]}")
                summary = next(line for line in proc.stdout.splitlines() if line.startswith("engine check passed:"))
                print(f"    jit: {summary}")
            if args.compare_schedulers:
                engines = ("reference", "predecoded") if args.compare_engines else (args.engine or "reference",)
                for engine in engines:
                    proc = subprocess.run([str(args.tool), "schedule-check", str(model), *workload_args(workload, model.name),
                                           "--engine", engine], capture_output=True, text=True, errors="replace")
                    if proc.returncode or "scheduler check passed:" not in proc.stdout:
                        raise RuntimeError(f"scheduler check failed: {model.name}/{name}/{engine}\n"
                                           f"{proc.stdout[-1500:]}\n{proc.stderr[-1500:]}")
                    summary = next(line for line in proc.stdout.splitlines() if line.startswith("scheduler check passed:"))
                    print(f"    {engine}: {summary}")
    if failures:
        print(f"{failures} trace(s) differ; rerun `cemu_headless trace ... --detail A:B` around the first difference")
        sys.exit(1)
    print(f"{len(models) * len(workloads)} trace(s) {'updated' if args.update else 'passed'}" +
          (f"; {len(models) * len(workloads)} full-state engine comparison(s) passed" if args.compare_engines else "") +
          (f"; scheduler checks passed ({'both engines' if args.compare_engines else 'selected engine'})"
           if args.compare_schedulers else "") +
          (f"; {len(models) * len(workloads)} JIT engine check(s) passed" if args.compare_jit else ""))


if __name__ == "__main__":
    main()

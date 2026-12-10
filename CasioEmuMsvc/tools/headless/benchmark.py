#!/usr/bin/env python3
"""Benchmark each selected workload serially; save raw output and median metrics."""
import argparse
import datetime
import json
import pathlib
import platform
import re
import statistics
import subprocess

from regress import HERE, find_models, workload_args


def run_benchmark(tool, model, workload, engine, scheduler=None):
    cmd = [str(tool), "bench", str(model), *workload_args(workload, pathlib.Path(model).name)]
    if engine:
        cmd += ["--engine", engine]
    if scheduler:
        cmd += ["--scheduler", scheduler]
    proc = subprocess.run(cmd, capture_output=True, text=True, errors="replace")
    if proc.returncode:
        raise RuntimeError(f"benchmark failed ({proc.returncode}): {cmd}\n{proc.stderr[-2000:]}")
    fields = {}
    for field, pattern in {
        "ticks": r"^ticks\s+(\d+)",
        "instructions": r"^instructions\s+(\d+)",
        "wall_seconds": r"^wall time\s+([\d.]+)",
        "mticks_per_second": r"^ticks/s\s+([\d.]+)",
        "mips": r"^MIPS\s+([\d.]+)",
        "cpu_percent_estimate": r"^time in CPU\s+([\d.]+)",
        "state_hash": r"^state hash\s+([0-9a-f]+)",
    }.items():
        match = re.search(pattern, proc.stdout, re.MULTILINE)
        if not match:
            raise RuntimeError(f"missing {field}:\n{proc.stdout}")
        value = match.group(1)
        fields[field] = (value if field == "state_hash" else
                         int(value) if field in ("ticks", "instructions") else float(value))
    return {**fields, "stdout": proc.stdout}


def run_identity(run):
    return run["state_hash"], run["ticks"], run["instructions"]


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("--tool", required=True)
    ap.add_argument("--models", required=True)
    ap.add_argument("--out", required=True, help="JSON report path")
    ap.add_argument("--model", action="append", default=[])
    ap.add_argument("--workload", action="append", default=[])
    ap.add_argument("--repeat", type=int, default=3)
    engines_arg = ap.add_mutually_exclusive_group()
    engines_arg.add_argument("--engine", choices=("reference", "predecoded", "jit"), help="select the U8 engine")
    engines_arg.add_argument("--compare-engines", action="store_true",
                             help="run both engines serially, reversing their order each repetition")
    scheduler_arg = ap.add_mutually_exclusive_group()
    scheduler_arg.add_argument("--scheduler", choices=("tick", "events"))
    scheduler_arg.add_argument("--compare-schedulers", action="store_true",
                               help="run adjacent tick/events pairs, reversing order each repetition")
    args = ap.parse_args()
    if args.repeat < 1:
        ap.error("--repeat must be positive")
    if args.compare_engines and args.compare_schedulers:
        ap.error("compare one dimension at a time; fix the other with --engine or --scheduler")
    tool = pathlib.Path(args.tool).resolve()
    if not tool.is_file():
        ap.error(f"tool not found: {tool}")
    models = find_models(args.models, set(args.model))
    workloads = json.loads((HERE / "workloads.json").read_text(encoding="utf-8"))["workloads"]
    unknown = set(args.model) - {m.name for m in models}
    unknown_workloads = set(args.workload) - workloads.keys()
    if unknown or unknown_workloads or not models:
        ap.error(f"check model/workload selection: models={sorted(unknown)}, workloads={sorted(unknown_workloads)}")
    if args.workload:
        workloads = {k: v for k, v in workloads.items() if k in args.workload}
    report = {
        "created_utc": datetime.datetime.now(datetime.timezone.utc).isoformat(),
        "platform": platform.platform(), "processor": platform.processor(),
        "tool": str(tool), "engine": "paired" if args.compare_engines else args.engine or "default",
        "scheduler": "paired" if args.compare_schedulers else args.scheduler or "default",
        "repeat": args.repeat, "complete": False, "results": [], "comparisons": [],
    }
    out = pathlib.Path(args.out)
    out.parent.mkdir(parents=True, exist_ok=True)

    def save_report():
        out.write_text(json.dumps(report, indent=2, ensure_ascii=False) + "\n", encoding="utf-8")

    save_report()
    for model in models:
        for name, workload in workloads.items():
            variants = ([(engine, args.scheduler) for engine in ("reference", "predecoded")]
                        if args.compare_engines else
                        [(args.engine, scheduler) for scheduler in ("tick", "events")]
                        if args.compare_schedulers else [(args.engine, args.scheduler)])
            runs_by_variant = {variant: [] for variant in variants}
            orders = []
            for repetition in range(args.repeat):
                order = variants[::-1] if repetition % 2 else variants
                orders.append([scheduler if args.compare_schedulers else engine for engine, scheduler in order])
                for engine, scheduler in order:
                    run = (run_benchmark(tool, model, workload, engine, scheduler) if scheduler else
                           run_benchmark(tool, model, workload, engine))
                    runs_by_variant[engine, scheduler].append(run)
                    identities = {run_identity(r) for runs in runs_by_variant.values() for r in runs}
                    if len(identities) != 1:
                        raise RuntimeError(f"state/count mismatch across runs or engines: {model.name}/{name}")
            for (engine, scheduler), runs in runs_by_variant.items():
                median = {field: statistics.median(r[field] for r in runs)
                          for field in runs[0] if field not in ("state_hash", "stdout")}
                report["results"].append({"model": model.name, "workload": name,
                                          "engine": engine or "default", "options": workload,
                                          "scheduler": scheduler or "default",
                                          "median": median, "runs": runs})
                print(f"{model.name:28} {name:6} {engine or 'default':10}/{scheduler or 'default':6} {median['mips']:6.2f} MIPS  "
                      f"{median['mticks_per_second']:6.2f} Mtick/s  "
                      f"CPU ~{median['cpu_percent_estimate']:4.1f}%", flush=True)
            if args.compare_engines or args.compare_schedulers:
                differences = [100 * (r["wall_seconds"] / p["wall_seconds"] - 1)
                               for r, p in zip(runs_by_variant[variants[0]], runs_by_variant[variants[1]])]
                report["comparisons"].append({"model": model.name, "workload": name,
                                               "dimension": "scheduler" if args.compare_schedulers else "engine",
                                               "orders": orders, "paired_speedup_percent": differences,
                                               "median_speedup_percent": statistics.median(differences)})
                print(f"  paired median speedup: {statistics.median(differences):+.2f}%", flush=True)
            save_report()
    report["complete"] = True
    save_report()


if __name__ == "__main__":
    main()

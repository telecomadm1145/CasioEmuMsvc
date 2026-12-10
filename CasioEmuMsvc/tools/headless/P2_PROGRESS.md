# P2 progress: predecode and differential checks

2026-11-14, Windows x64 Release, based on the P1 working tree. **P2 is in
progress.** The original interpreter remains the default. No DSL is involved.

## Implemented

- `U8Decoder.hpp/.cpp` builds static operand/hint/operation entries for all
  65,536 fetched words from the existing C++ opcode definitions. Its matching
  algorithm is independent of the reference table's permutation builder.
- `CPUInterpreter.cpp` uses those entries and a direct C++ switch for all 54
  operations. Existing `OP_*` semantics are shared; arithmetic, load/store,
  control and stack implementations are unchanged. DSR chains retain their
  runtime order, single tick and single instruction event. Long immediates,
  CSR masking, PC alignment/wrap and `CorruptByDSR` still use `CPU::Fetch()`.
- The cache key is the actual fetched word. No instruction address, register
  value or external immediate is cached, so live ROM/flash changes and mapping
  changes remain visible through the existing MMU path.
- `U8State` is a trivial, standard-layout CPU transfer value. Capture/restore
  preserves all legacy raw register slots, retained DSR, unusual fetch stride,
  run status and maskable-interrupt inhibition. This is not yet the live
  register bank and is not a machine snapshot or save-file format.
- Retained DSR now starts at zero on construction instead of being
  uninitialized. Reset/reload behavior and the serialized save format remain
  unchanged. Existing public register fields retain their types and offsets;
  the appended interpreter selector can change `sizeof(CPU)`.
- Headless `--engine reference|predecoded` selects the pipeline. Trace
  `--full-state` adds a v2 per-instruction rolling hash covering CR, exception
  registers and retained execution state. v1 golden files remain unchanged.
- `regress.py --compare-engines` checks both v2 traces as well as the normal
  golden regression. A Python test verifies that a v2-only mismatch fails even
  when the v1 golden agrees, without modifying the reference file.

## Validation

Build and checks, from the repository root:

```powershell
& ../build-tools/build-p0.cmd
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-95CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-991CN CW' '../build-tools/p2-synthetic'
python -u CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p2 --engine predecoded --compare-engines
python -m unittest discover -s CasioEmuMsvc/tools/headless -p test_regress.py -v
```

Results:

- Desktop and headless Release targets built successfully.
- All 65,536 decode entries match the reference: 53,826 valid, 11,710 unknown.
- Every valid encoding executes under U8/U16 × small/large memory modes:
  215,304 differential cases per invocation, passed with both real-hardware
  and emulator-clock model configurations. Tests compare CPU fields, temporary
  operands/flags, ordered bus transactions, instruction/function/reset events,
  debug stacks and pause state. Focused checks cover DSR chains, register DSR,
  long-immediate fetch across PC wrap, fetch corruption, unknown-op fallback,
  stopped execution, hook-requested pause and raw register transfer.
- All 21 existing ROM/workload golden traces match with the predecoded path.
  All 21 reference/predecoded v2 trace pairs also match. Final serialized
  machine hashes match, and no golden files were updated.
- The P1 U8/EPS/T4x adapter checks and all five Python harness tests pass.
- `git diff --check` passes.

Local logs are in `../../../../build-tools/`: `build-p2.log`, `u8-check-p2.log`,
`u8-check-p2-sample.log`, `core-check-p2.log` and `regress-p2.log` (the log
directory is outside this repository).
The paired traces live in the sibling `traces-p2` directory.

## Initial performance comparison

Both engines used the same binary and fx-991CN CW workloads, with three serial
repetitions per workload and the existing three-pass benchmark checks. All runs
completed and agreed on instruction/tick counts and final state across engines.

| Workload | Reference Mticks/s | Predecoded Mticks/s | Difference |
|---|---:|---:|---:|
| boot | 33.57 | 37.82 | +12.66% |
| type | 31.54 | 31.81 | +0.86% |
| int | 28.96 | 27.91 | -3.63% |

These are local medians, not a general speedup claim. Collection ran the
reference batch before the predecoded batch, so order, thermal and frequency
effects remain. Boot spends little time executing CPU instructions; its large
whole-run change cannot be attributed to dispatch alone. The CPU-heavy workload
regressed, so the predecoded engine is opt-in pending further work.

Raw data: sibling `build-tools/benchmark-p2-reference.json` and
`build-tools/benchmark-p2-predecoded.json`. Reproduce by adding
`--engine reference` or `--engine predecoded` to the README benchmark command,
using distinct `--out` paths and `--model 'fx-991CN CW' --repeat 3`.

## Compact decoder follow-up

The opcode is now kept only in the table index and `CPU::impl_opcode`, removing
the redundant copy from each decoded entry. `sizeof(DecodedInsn)` is checked at
eight bytes: the shared table shrinks from 640 KiB to 512 KiB (20%). Byte-register
operand reads and writeback have direct paths; multibyte operands retain the
original loops. The reference interpreter and public register layout are unchanged.

`benchmark.py --compare-engines` now runs adjacent pairs, alternating AB/BA
order, validates state hashes and exact integer instruction/tick counts across
both engines, and records raw timings and per-pair speedups. Four repetitions
per engine/workload produced the following local medians on fx-991CN CW:

| Workload | Before: paired speedup | Compact: paired speedup |
|---|---:|---:|
| boot | +3.36% | +0.36% |
| type | +1.87% | +0.08% |
| int | -0.68% | +2.00% |

Speedup is `reference wall seconds / predecoded wall seconds - 1`, calculated
per adjacent pair, then reduced to the median. It is not the ratio of two
independent medians. Each engine uses the same binary within a collection;
the before and compact collections ran serially, without overlapping builds or
other project checks. Every invocation's three internal passes, all repetitions
and both engines agreed on final state and instruction/tick counts.

These small whole-run differences still vary with workload and collection.
The table footprint reduction is established; a stable runtime improvement or
the contribution of either code change is not. Keep the reference default.
Raw data: sibling `build-tools/benchmark-p2-before-paired.json` and
`build-tools/benchmark-p2-compact-paired.json`.

Follow-up validation:

- Desktop and headless Release targets built successfully.
- All 65,536 decodes and 215,304 execution cases passed for each of fx-991CN CW
  and fx-95CN CW. Seeded R/CR/EPSW raw slots now include nonzero upper bytes,
  exercising plugin-visible raw values as well as normal byte-register values.
- All 21 original golden regressions and all 21 reference/predecoded full-state
  trace pairs passed again; no golden files changed. The follow-up traces are
  in sibling `traces-p2-compact`, with `regress-p2-compact.log` in `build-tools`.
- Nine Python tests pass, including alternating order, mismatched state/count
  rejection, incomplete-report handling, single-engine compatibility and exact
  count parsing beyond the precision of a floating-point integer.
- `git diff --check` passes. Build and synthetic-check logs in `build-tools`:
  `build-p2-compact-final.log`, `u8-check-p2-compact-raw.log` and
  `u8-check-p2-compact-raw-sample.log`.

Reproduce the paired benchmark:

```powershell
python -u CasioEmuMsvc/tools/headless/benchmark.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --out ../build-tools/paired-p2.json --model 'fx-991CN CW' --compare-engines --repeat 4
python -m unittest discover -s CasioEmuMsvc/tools/headless -p 'test_*.py' -v
```

## Remaining P2 work and limits

- Migrate live execution registers into the POD bank while resolving the
  existing GUI/plugin raw-register access contract. Current register objects
  and their names still exist; a transfer snapshot does not complete that work.
- Optimize and measure the new dispatcher before changing the default.
- Remove the reference pipeline and its per-CPU table after the replacement
  engine and live-state migration meet the acceptance criteria. The handler
  mapping and switch are temporary parallel representations during this stage.
- Synthetic checks share the original instruction handlers. They detect decode
  and dispatch regressions, not preexisting ISA-semantic bugs. Private CW
  pending-interrupt bookkeeping is reset around system-op tests but is not
  directly compared. The synthetic bus does not validate model MMU quirks.
- Actual firmware coverage remains the seven local CN CW models. ES+, CX,
  5800P flash, TI and non-Windows platforms still need their own validation.
  Full machine clock/interrupt snapshots remain a prerequisite for P3.

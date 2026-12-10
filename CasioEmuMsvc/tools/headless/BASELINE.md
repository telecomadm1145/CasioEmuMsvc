# P0 baseline — 2026-11-14

Measured locally on Intel Core Ultra 7 255HX, Windows x64, MSVC 14.44.35207,
Release `/O2 /Ob2 /DNDEBUG` with `_CL_=/Z7`. Source: `9f214ed` plus the P0 working
tree changes. All 21 model/workload combinations ran serially three times;
the table gives medians. Each invocation checked that three passes reached the
tick budget and agreed on serialized final state. Repetitions also agreed on
instruction/tick counts and final hashes. Four models
use real-hardware clocks; three use emulator clocks. Model names below identify
folder names because several packages share the same internal display name.

[BASELINE.json](BASELINE.json) records each measurement, model/config SHA-256,
and executable SHA-256. The full report including raw stdout is local at
`../../../../build-tools/baseline-p0.json`, outside the repository. See
[README.md](README.md) for commands and coverage limits.

| Model folder | Workload | Instructions | MIPS | Mticks/s | CPU share estimate |
|---|---|---:|---:|---:|---:|
| fx-82CN CW | boot | 560,323 | 1.29 | 36.70 | 4.6% |
| fx-82CN CW | type | 2,559,884 | 3.75 | 30.49 | 15.0% |
| fx-82CN CW | int | 3,770,887 | 2.29 | 33.15 | 9.2% |
| fx-95CN CW | boot | 572,662 | 1.28 | 35.82 | 3.8% |
| fx-95CN CW | type | 2,905,282 | 4.09 | 29.30 | 13.4% |
| fx-95CN CW | int | 5,142,056 | 2.98 | 31.59 | 9.6% |
| fx-991CN CW | boot | 584,887 | 1.31 | 35.96 | 5.1% |
| fx-991CN CW | type | 2,584,547 | 3.76 | 30.29 | 15.1% |
| fx-991CN CW | int | 10,923,751 | 5.38 | 26.87 | 21.6% |
| fx-991CN CW Sample | boot | 582,258 | 1.24 | 34.13 | 4.3% |
| fx-991CN CW Sample | type | 2,914,974 | 4.24 | 30.24 | 13.5% |
| fx-991CN CW Sample | int | 12,019,575 | 6.14 | 27.91 | 20.5% |
| fx-999CN CW | boot | 616,584 | 1.46 | 37.96 | 5.0% |
| fx-999CN CW | type | 2,616,552 | 3.84 | 30.51 | 15.0% |
| fx-999CN CW | int | 10,957,230 | 5.57 | 27.75 | 21.7% |
| fx-999CN CW Sample | boot | 613,911 | 1.33 | 34.56 | 4.1% |
| fx-999CN CW Sample | type | 2,946,999 | 4.19 | 29.56 | 13.3% |
| fx-999CN CW Sample | int | 12,053,364 | 6.21 | 28.11 | 20.5% |
| FY528A | boot | 637,294 | 1.44 | 36.22 | 5.3% |
| FY528A | type | 2,553,078 | 3.82 | 31.11 | 14.7% |
| FY528A | int | 11,030,581 | 5.46 | 27.04 | 21.7% |

CPU share is an approximate instrumented measurement and includes CPU-side MMU
accesses and warning output. Per-instruction timestamp reads add overhead;
the remaining time includes clock generation, peripherals, interrupts, and the
headless driver. These results support investigating per-tick overhead before
JIT work; they do not establish a predicted JIT speedup. The `int` input sequence
only exercises integration on models that provide the function.

Validation completed:

- Both the desktop executable and `cemu_headless` rebuilt successfully.
- All 21 traces matched the pre-existing local golden traces, without refreshing them.
- Four Python harness tests passed, including missing references, incomplete traces,
  output/reference aliasing, typo selections, and divergence diagnostics.
- A deliberately corrupted real reference produced exit code 1 and was preserved.
- Negative tick counts and raw key codes above 255 were rejected.
- FY528A typing passed 20 consecutive three-pass invocations after the initialization fix.
- The fx-991CN CW final screen showed the intended integral of sin(x) from 0 to 100
  and result 67.24508721 in the model's current angle mode.

The three-pass check exposed three uninitialized emulator keyboard registers
serialized even in real-hardware mode. Before the fix a reproduced mismatch was
confined to snapshot bytes 21–23 (KIEmulator, KOEmulator, ReadyEmulator), with
allocator data such as `f0 5a 30` replacing zeroes. Zero-initializing these fields
removes that source of nondeterministic saves and leaves the save layout intact.
The existing 21 golden traces still match after the fix.

This is regression coverage for the current interpreter, not a new-engine
conformance result. The snapshots omit some private scheduler/interrupt state,
and the per-instruction v1 hash omits CR/exception registers and retained DSR.
Those checks must be extended before the P2/P3 changes described in JIT_PLAN.md.

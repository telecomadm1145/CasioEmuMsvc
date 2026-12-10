# nX-U8/U16 headless baseline tools

`cemu_headless` runs the existing interpreter without an SDL window or the GUI
timer thread. It supports nX-U8/U16 models; EPS and T4x are rejected. ROMs and
golden traces stay outside the repository.

## Build

From the repository root, in an MSVC x64 developer shell:

```powershell
git submodule update --init --recursive
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_EXECUTABLE=ON -DCASIOEMU_BUILD_HEADLESS_TOOLS=ON
cmake --build build-rel --target cemu_headless CasioEmuMsvc -j 8
```

The executable is `build-rel/CasioEmuMsvc/cemu_headless.exe`. The headless target
is opt-in. Tick profiling and disabling RAM image persistence apply only to this
target. Desktop input retains its normal minimum press duration.

On this machine MSVC's PDB manager failed with C1902. Setting `$env:_CL_='/Z7'`
before the build avoids that manager by putting debug information in object
files. `../build-tools/build-p0.cmd` reproduces the local build with this setting.
The Windows build was verified; the Apple/Linux link settings and the non-x86
profiling fallback have not been built here.

## Prepare models

Each subdirectory of `--models` must contain `config.json` or `config.bin` and the
ROM files named by that configuration. Existing model folders work directly.
For a ROM package:

```powershell
# Set CEMU_PKG_PASSWORD separately if the package is encrypted.
build-rel/CasioEmuMsvc/cemu_headless.exe unpack path/to/model.package ../models/model-name
build-rel/CasioEmuMsvc/cemu_headless.exe info ../models/model-name
```

## Regression traces

Only create or refresh references deliberately, using a known-good build:

```powershell
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --update
```

After a code change, omit `--update`:

```powershell
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden
```

Use repeatable `--model NAME` and `--workload NAME` to restrict either axis. A
missing reference, unknown selection, interrupted trace, or mismatch fails the
run. `--out` must differ from `--golden`. Python harness checks require no ROM:

```powershell
python -m unittest discover -s CasioEmuMsvc/tools/headless -p test_regress.py -v
```

Trace `C` lines contain instruction count, zero-based tick of the instruction,
post-instruction PC, rolling CPU hash, and an optional snapshot hash. `E` lines
contain total instruction/tick counts and final hashes. The v1 CPU hash covers
R0-R15, PC/CSR, SP, EA, PSW, DSR, and LR. The snapshot hash uses the existing
`SaveStateAll` serialization, which also includes CR and exception registers,
RAM, and serialized peripheral state. It is not a complete representation of
every private clock/interrupt field. Header comments are ignored when comparing.

To locate a divergence, rerun the two builds with the same workload and
`--detail A:B`, where A is the last equal checkpoint's instruction count and B
is the first different one. This writes a register dump for each instruction
in that interval. `cemu_headless diff a.trace b.trace` compares the results.
`--screen final.pgm` exports the final LCD for visual inspection.

## U8 predecoded interpreter (P2 in progress)

The reference interpreter remains the default. Select `--engine predecoded` for
the new C++ switch dispatcher, or `--engine reference` for the original pipeline.
Both retain the existing instruction handlers and live MMU fetches. The decoder
caches static operands by the fetched 16-bit word, so code changes and remapping
do not require an address-cache invalidation protocol. DSR prefix chains still
execute with their final instruction in one tick and emit one instruction event.
Each decoded entry occupies eight bytes (512 KiB shared across CPU instances);
the table does not duplicate the fetched opcode. Byte-register operand reads
and writeback bypass the generic multibyte loop.

```powershell
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-991CN CW'
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p2 --engine predecoded --compare-engines
```

`u8-check` compares all 65,536 opcode decodes and executes every valid encoding
under U8/U16 and small/large memory configurations against the reference. It also
checks DSR chains, external immediates, PC wrap, irregular fetch increments,
stopping, hooks, register transfer, memory transaction order and debug stacks.
The synthetic bus isolates these checks from firmware; it does not validate
instruction semantics against hardware or replace model-specific MMU testing.

`--compare-engines` first runs the normal v1 golden regression, then compares two
additional v2 traces with `--full-state`, one per engine. The extended hash adds
all raw R/CR/exception register slots, retained DSR, fetch increment, CPU run flag
and interrupt inhibition. Original v1 golden files remain unchanged. Extra trace
names end in `.reference.full.trace` and `.predecoded.full.trace`.

`U8State` currently transfers CPU state at instruction boundaries. Live registers
still use the existing public objects so their offsets and raw-address access
remain compatible. Migrating live storage into the POD state and removing the
reference pipeline are outstanding P2 work. Neither this state nor v2 traces are
a complete scheduler/peripheral snapshot. See `P2_PROGRESS.md` for results.

## Event scheduler (P3 in progress)

U8 `Run()` now uses `RunSlice(budget)`. The event path batches quiet HALT/STOP
intervals in the validated ClassWiz II family; running CPU instructions retain the original tick pipeline. Select
`--scheduler tick` for the reference loop or `--scheduler events` (default) for
idle advancement. Other U8 families retain the reference pipeline until their
ROM timing is covered, and EPS/T4x keep
their native scheduling units and adapters.

Peripherals expose `NextEventIn()` in their own clock domain and `Advance(n)`.
Unmodelled active peripherals conservatively require the next edge. Event ticks
retain peripheral iteration order, interrupt acceptance and CPU execution.
Real-clock spans end before LSCLK edges, HTBR transitions, forced clock edges
and register resets. Quiet HSCLK/SYSCLK counters advance arithmetically. Every
deadline is recomputed after events and external calls; no MMIO values are cached.
Pending interrupts, active battery tests, BCD work and host stdin polling retain
ordinary ticks. Pending SDL key-release timers also prevent quiet advancement.
Failed batching probes back off while ordinary ticks continue unchanged.

Callers must bound slices at external inputs and emulator-clock timer events.
The headless replay splits at key transitions, 25 ms EmulatorTick boundaries
and its requested endpoint. `RunSlice` returns the exact ticks consumed on pause.
`Tick()` remains an explicit reference tick for legacy callers.

```powershell
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-95CN CW'
python CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p3 --compare-engines --compare-schedulers
```

`schedule-unit` checks clock division, LS/HS timer prescalers, forced LTBR/HTBR
edges, STOP, level-triggered requests, MI inhibition and hook-pause accounting.
A real-clock STOP case advances 2^32 ticks in one quiet span with unchanged state.
It also runs a small program from scratch ROM space that uses BCD registers,
commands and macros (including a command written during a macro, which stalls
the CPU) and display RAM inside CPU batches, where those registers sync only
their own peripheral; event scheduling with the predecoded interpreter and with
the JIT must match the reference at 160 uneven slice boundaries.
`schedule-check <model> [run options]` compares variable slice sizes against the
reference. It checks full CPU state at every instruction, instruction/IRQ tick
positions, serialized machine state and extra clock/IRQ/peripheral timing state
at each slice boundary. `regress.py --compare-schedulers --compare-engines` runs
this check under both interpreters, as well as the original golden/v2 checks.
Timing inspection is separate from the unchanged save-file format; it does not
make legacy saves a complete machine restore point. See `P3_PROGRESS.md`.

## Benchmarks

```powershell
python CasioEmuMsvc/tools/headless/benchmark.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --out ../build-tools/baseline-p0.json --repeat 3
python CasioEmuMsvc/tools/headless/benchmark.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --out ../build-tools/paired-p2.json --model 'fx-991CN CW' --compare-engines --repeat 4
python CasioEmuMsvc/tools/headless/benchmark.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --out ../build-tools/paired-p3.json --model 'fx-991CN CW' --engine reference --compare-schedulers --repeat 4
```

The runner executes workloads serially and saves raw output plus median MIPS,
Mticks/s, elapsed time, and an estimated CPU time share. Every `bench` invocation
uses three freshly seeded sessions: an untimed instruction count, timing with no
instruction hook, and a profiled run. All three must reach the requested tick
budget and produce the same serialized final state. Repetitions must also agree
on state hash and instruction/tick counts.
`--compare-engines` runs adjacent reference/predecoded pairs and reverses their
order each repetition (AB, BA, AB, BA). Use an even repetition count to balance
which engine runs first. State hashes and exact integer counts must agree
across both engines and all repetitions. The report retains each run, execution
order and per-pair speedup (`reference seconds / predecoded seconds - 1`).
Its median paired speedup can differ from the ratio of the two engine medians.
This reduces ordering bias but does not eliminate frequency or thermal noise.
`--compare-schedulers` similarly alternates tick/events order while keeping the
CPU engine fixed. Fix the scheduler with `--scheduler` when comparing CPU engines;
compare one dimension at a time. `bench` reports skipped idle ticks and span counts.
The JSON report is saved after every completed workload; `complete` is true only
after the entire selected suite succeeds. Failed/partial reports are not baselines.

CPU time share is an instrumented estimate: per-instruction timestamp reads add
overhead, the x86 TSC reads are not serialized, and the denominator includes the
headless driver. It is useful for locating broad bottlenecks, not for precise
attribution or predicting JIT speedup. Timing retains MMU warning output and any active debugging consumers; P4 skips
U8 backtrace maintenance when no consumer requests it. This is not a stripped
release engine. Avoid running other benchmarks or builds during collection.

## Determinism and workload coverage

The tool fixes the random seed and otherwise uninitialized CPU registers,
disables loading/saving `ram.dmp`, and schedules key presses/releases in emulated
ticks. For non-real-hardware models it also schedules `EmulatorTick()` at the
equivalent 25 ms emulated interval. It disables the keyboard's wall-clock
minimum press filter. The headless target also defines
`CASIOEMU_DETERMINISTIC_HEADLESS`: LCD activation establishes the scan rate
synchronously, and background rendering does not run. This removes a transient
0-to-6 refresh-rate save-state race found by the P3 checkpoints. Desktop and Web
builds retain their renderer behavior. This is not a hardware LCD timing model.
`--hold` and `--gap` default to 200,000 ticks; workload
JSON can override them.

The cross-pass checks exposed uninitialized emulator keyboard registers that
were still serialized in real-hardware mode. These now start at zero for both
desktop and headless builds, without changing the save format. The existing 21
golden traces still match; FY528A's typing workload also passed 20 consecutive
three-pass benchmark invocations after the fix.

`workloads.json` provides boot/idle, typing/history, repeated integration and
function-table inputs for the CN ClassWiz CW key layout. These raw key codes are not portable
to arbitrary models. fx-82CN CW / fx-95CN CW have no integral: there the `int`
keys type `0100Pol(sin(x)` and every EXE ends in a syntax error, so it is a
repeatable input workload with no computation. The final screens of the other
five models show the intended integral and its result (67.24508721).
`trace --screen` falls back to the display RAM when the frame is blank (desktop
builds render it on the screen's update thread).

`table` is the computation workload every model has, fx-82CN CW and
fx-95CN CW included: the Table app with
f(x) = sin(sin(sin(x)))+cos(cos(cos(x)))+tan(tan(x)) for x = 1..30, generated
once (about 6.3M instructions; CPU-bound for about 13M ticks on real-clock
models). The HOME and menu layouts differ, so the keys that open Table and
Define f(x) come from `menu`, or from `menu_by_model` for fx-999CN CW (Table
is the fifth HOME item) and FY528A (menu items are chosen by digit). All seven
final screens show the same table.

Current local coverage is seven CN CW models, four workloads each. Four use
`real_hardware=true` and three use the emulator clock path. It does not
yet cover ES+, CX, 5800P flash, TI, exhaustive clock/interrupt timing or JIT
execution. U8 decode/dispatch now has exhaustive encoding checks with seeded
states; this is not an independent ISA conformance suite. Before changing a different
CPU family or model, add an appropriate ROM/workload and reference. P3's extra
clock and interrupt inspection validates idle advancement; CPU-running event
batching, full machine restore and hardware LCD timing still require further work.


## P4 core debugger

`Core().Debug()` now provides U8 execution control and memory watchpoints as well
as the existing EPS/T4x adapters. `debug-check` runs synthetic debugger boundary
checks against both U8 interpreters, including the real MMU and exact slice stop
accounting. It does not need GUI callbacks to stop execution.

```powershell
build-rel/CasioEmuMsvc/cemu_headless.exe debug-check '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe debug-check '../models/fx-95CN CW'
```

U8 execution breakpoints stop before fetch; DSR prefix chains remain atomic.
Watchpoints report the accessed data and stop after the complete instruction.
Step-over supports direct/register BL and checks return PC, SP and exception
level. Step-out needs a valid frame collected while backtrace tracking is on.
Debugger inspection defaults to non-software memory access. Shared core hooks
coexist with the legacy plugin symbols; save-file formats are unchanged.
Backtrace tracking is now optional, so headless benchmarks with no consumers
omit debug stack maintenance. Compare performance within the same binary and
options; do not infer an additional P4 speedup from older P0/P3 binaries.
See `P4_PROGRESS.md` for API behavior, validation and remaining coverage limits.

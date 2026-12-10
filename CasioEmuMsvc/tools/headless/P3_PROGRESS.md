# P3 progress: event-bounded idle advancement

2026-11-14, Windows x64 Release. **P3 is in progress.** This increment implements
HALT/STOP batching for the validated ClassWiz II U8 family. Other U8 models and
CPU-running intervals still execute
the original per-tick pipeline. P2's live POD migration and reference removal
remain deferred, not completed; neither is required to advance idle time safely.

## Implemented

- `Chipset::RunSlice(budget)` returns the exact U8 ticks consumed before pause.
  The U8 adapter's `Run()` uses it. Explicit `Tick()` remains the reference path.
  `Scheduler::Events` is the default; `Scheduler::Tick` selects the old loop.
- Peripherals report `NextEventIn()` in local clock edges and implement
  `Advance(n)`. Unknown active behavior uses a conservative one-edge deadline.
  Peripherals without tick work default to `CLOCK_STOPPED`; UART and SPI select
  their original SYSCLK domain explicitly. Existing real tick implementations
  were audited for clock selection.
- Only spans without CPU instructions or pending accepted-interrupt requests
  advance quietly. Real-clock spans end before LSCLK edges, HTBR transitions,
  forced edges and resets. Quiet HSCLK/SYSCLK counters advance arithmetically;
  event ticks keep the old peripheral order, interrupt acceptance and CPU order.
- Idle BCD, inactive battery detection, stable keyboard/external inputs and
  inactive SPI/watchdog work can advance without repeated empty calls. Active
  tests/macros, level-sensitive requests and UART stdin polling remain
  conservative. Pending SDL key-release timers prevent quiet advancement, with
  atomic completion flags published after their input changes finish.
- Spans shorter than eight ticks use ordinary ticks. Repeated unsuccessful
  batching probes back off up to 64 ticks; this delays only the optimization
  probe. All clock/peripheral/IRQ work continues on its original tick.
- No register reads, MMIO writes or CPU execution are deferred. Deadlines are
  rebuilt after events and external entries, so reset, save load, input and
  clock-register changes cannot leave an address/deadline cache stale.
- The headless replay bounds slices at key transitions, its endpoint and the
  existing 25 ms emulator-clock boundaries. Desktop `Run()` retains its existing
  lock and externally supplied cycle budget. Standalone EPS/T4x scheduling is
  unchanged. U8 families without ROM baselines, including TI MathPrint,
  deliberately use reference ticks even when the Events selector is set.

## Timing inspection and regression tools

`SaveTimingState()` is a U8-only inspection payload, separate from the legacy
save format. It covers run/standby state, pending and active interrupt requests,
MI inhibition, clock registers/dividers/counters/outputs/reset flags, peripheral
clock selection and extra timer/watchdog/base-counter/keyboard/battery/BCD/UART
timing state. `U8State` separately covers full raw CPU register/execution state.
These checks do not implement a complete machine save/restore operation.

`schedule-check` replays the requested real ROM workload twice, first with
reference ticks, then with events. It varies slice sizes over
`1, 2, 127, 128, 129, 1023, 8191, 65536, 17, 4096`, compares full CPU state and
instruction/IRQ tick positions continuously, and checks saved machine state and
the timing payload at every slice boundary. The checkpoint counts for the
standard boot/type/int workloads are 2,018 / 2,628 / 6,890 per engine comparison.

The new checkpoints found a preexisting headless nondeterminism: serialized LCD
refresh rate could change from 0 to 6 on a wall-clock render worker between
otherwise identical ticks. Byte-level inspection identified the refresh-rate
field, while CPU and timing payloads matched. The headless target now defines
`CASIOEMU_DETERMINISTIC_HEADLESS`, establishes scan rate synchronously at LCD
activation, and does not launch the renderer worker. Three repeated fx-95 int
scheduler comparisons passed after that fix. Desktop/Web renderer behavior is
unchanged. This adjustment is not a hardware LCD timing model.

Reproduce from the repository root:

```powershell
& ../build-tools/build-p0.cmd
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-95CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-991CN CW' '../build-tools/p3-synthetic'
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-991CN CW'
python -u CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p3 --compare-engines --compare-schedulers
python -m unittest discover -s CasioEmuMsvc/tools/headless -p 'test_*.py' -v
```

## Validation results

- Windows Release desktop and headless builds pass.
- Both fx-991CN CW (real clock) and fx-95CN CW (emulator clock) pass 158 boundary
  cases each, plus the real-clock 2^32-tick STOP check.
- All 21 original golden traces match; all 21 reference/predecoded v2 trace
  pairs match. No golden files were updated.
- All 42 variable-slice scheduler comparisons pass (21 workloads under both
  CPU interpreters), covering 161,504 matching checkpoints. Real-clock models
  skip idle work; UART-limited emulator-clock models correctly skip none.
- The U8 exhaustive decoder / 215,304 execution cases and the U8/EPS/T4x core
  adapter checks pass. All 11 Python harness tests pass, including failed or
  missing scheduler-check rejection and paired scheduler ordering.
- `git diff --check` passes.

Local logs are in sibling `build-tools`: `build-p3-final.log`,
`schedule-p3-unit.log`, `schedule-p3-unit-sample.log`, `core-check-p3.log`,
`u8-check-p3.log` and `regress-p3.log`. Generated traces are in sibling `traces-p3`.

## Performance

Same-binary, serial paired tick/events benchmarks, fixed reference CPU engine,
four repetitions per workload, alternating AB/BA order. Each invocation's three
passes and all repetitions/schedulers agreed on final serialized state and exact
instruction/tick counts. No builds or correctness checks overlapped collection.

| Model | Workload | Tick Mticks/s | Events Mticks/s | Median paired speedup |
|---|---|---:|---:|---:|
| fx-991CN CW | boot | 40.22 | 259.95 | +553.27% (6.53x) |
| fx-991CN CW | type | 34.43 | 82.52 | +139.30% (2.39x) |
| fx-991CN CW | int | 28.76 | 48.73 | +65.83% (1.66x) |
| fx-95CN CW | boot | 42.38 | 44.39 | +2.98% |
| fx-95CN CW | type | 39.25 | 38.48 | -1.11% |
| fx-95CN CW | int | 38.58 | 37.29 | -2.31% |

Paired speedup is the median of `tick seconds / events seconds - 1`, not the
ratio of the two independent throughput medians. Values are local measurements
with rounding/frequency/thermal noise, not platform-wide guarantees. The first
fx-991 runs skipped 14,509,228 / 15,306,577 / 32,361,266 idle ticks respectively.
fx-95 skipped zero: its emulator-clock UART requires every SYSCLK edge. Small
changes there do not establish a speedup; CPU-running work is not accelerated.

An initial version without probe backoff was about 28% slower on fx-95 because
it queried event deadlines on every tick despite being unable to skip any.
Backoff removed that large regression. The final paired data is in sibling
`build-tools/benchmark-p3-backoff-paired.json`; the initial report
`benchmark-p3-paired.json` is retained for comparison. These compare scheduler
paths in the same binary and should not be treated as direct P0/P2 comparisons.

```powershell
python -u CasioEmuMsvc/tools/headless/benchmark.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --out ../build-tools/paired-p3.json --model 'fx-991CN CW' --model 'fx-95CN CW' --engine reference --compare-schedulers --repeat 4
```

## Remaining work

- CPU-running event batches require MMIO synchronization and debug/hook exit
  boundaries; they remain per tick in this version. Host input polling also
  limits batching in some models.
- TI/ES+/CX/5800P firmware, flash/bank changes, non-Windows execution and hardware
  LCD timing need their own coverage before enabling more aggressive paths.
- Timing inspection does not upgrade old save files into complete snapshots.
  Full clock/interrupt/peripheral restoration remains separate work.
- GUI delayed-release timing and long interactive sessions have not been
  validated against hardware; their pending timers retain the old tick path.
- Keep the reference tick scheduler and CPU interpreter as differential oracles.

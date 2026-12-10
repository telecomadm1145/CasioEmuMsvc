# P5 groundwork: fixed memory layout and batched CPU spans

2026-11-14, Windows x64 Release. **P5 (the JIT) has not started.** This step
builds the two things the JIT relies on: a memory map that compiled code may
treat as constant, and an execution loop that runs many U8 instructions
without the per-tick peripheral pipeline. The interpreters are unchanged and
both remain selectable.

## Fixed memory layout

The old MMU stored one `MMURegion*` per byte (512 KiB per segment) and regions
were registered and unregistered at run time: BLKCON writes and the display
power register called `Uninitialise()` / `Initialise()`, tearing SFR regions
down and installing them again. That conflated shutdown with power gating.

- **Page table.** 256-byte pages, allocated per segment. A page owned by a single
  region stores that region; only pages shared by several regions or partly
  unmapped keep a per-byte owner table. A page wholly owned by a region that
  declared *direct access* also stores a host pointer, and reads and writes
  use it without calling the region. `MMU::PageAt()` exposes the entries.
- **Direct regions.** Battery-backed RAM (read/write) and ROM windows (read only;
  writes keep the ignore / `strict_memory` callback) declare direct access. ROM
  edits (flash programming, reload) change `rom_data` in place, so the pointers
  stay valid.
- **Seal.** `Chipset::SetupU8Internals()` seals the MMU after every peripheral is
  initialised. After that, installing, moving or killing a region, adding a
  segment, changing direct access or disabling a direct region throws
  `std::logic_error("MMU layout: ...")`. The chipset unseals only for teardown.
  Page entries, host pointers and per-byte tables therefore never change
  while a machine runs.
- **Power gating.** `Peripheral::PowerOn()` / `PowerOff()` are separate from
  `Initialise()` / `Uninitialise()`. BLKCON calls the power functions; the timer
  disables its SFRs instead of killing them and the buzzer pauses its device.
  The display power register calls `Screen::PowerOn/PowerOff`. CW/CWII display
  SFRs are installed at startup, disabled while the panel is off, and enabled
  at power-on. A disabled region keeps its page entries and reads/writes as
  unmapped, exactly as a missing region did before. Calling `Setup()` again on
  an installed region with the same range re-enables it.
- Plugins cannot register regions (the plugin `IMMU` exposes byte/word access
  only), so the seal does not affect the plugin ABI. `MMURegion`'s layout is
  unchanged.

## Batched CPU spans

`RunU8Slice` previously advanced only HALT/STOP spans without ticks. It now
also runs `RM_RUN` spans as CPU batches on the ClassWiz II family:

- A batch covers the ticks before the next peripheral, clock or interrupt event
  (`NextIdleEventIn() - 1`). Instructions execute at the ticks where the
  reference loop would run them: every tick with emulator clocks, and every
  SYSCLK edge (phase from the HSCLK/SYSCLK counters, period `2 × ClockDiv`)
  with real clocks.
- Peripherals and clocks lag behind the CPU. Any bus access not served by a
  direct page calls `Chipset::SyncCpuBatch()`, which advances them to the tick
  of the executing instruction before the access. The batch then ends after
  that instruction, so new deadlines, standby requests and interrupts go
  through the ordinary loop. RAM and ROM accesses need no sync.
- Batches are disabled while instruction or memory hooks are installed or the
  U8 debugger needs boundary checks. `schedule-check` opts in through
  `SetObservedBatches(true)`; `GetScheduleStats().ticks` reports the reference
  tick of each batched instruction.
- The UART's host stdin poll is now lazy (`NextEventIn() = NoEvent`). Polled
  characters and status are visible only through its SFRs, which sync first.
  It no longer pins every deadline to the next SYSCLK edge, so emulator-clock
  models can also skip idle spans.

## Validation

Reproduce from the repository root after `& ../build-tools/build-p0.cmd`:

```powershell
build-rel/CasioEmuMsvc/cemu_headless.exe mmu-check (Get-ChildItem ../models -Directory).FullName
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe schedule-unit '../models/fx-95CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe u8-check '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe debug-check '../models/fx-991CN CW'
build-rel/CasioEmuMsvc/cemu_headless.exe core-check '../models/fx-991CN CW' '../build-tools/p5-synthetic'
python -u CasioEmuMsvc/tools/headless/regress.py --tool build-rel/CasioEmuMsvc/cemu_headless.exe --models ../models --golden ../golden --out ../traces-p5 --compare-engines --compare-schedulers
python -m unittest discover -s CasioEmuMsvc/tools/headless -p 'test_*.py'
```

- New `mmu-check` (all 7 local models): every mapped byte's page owner matches
  the region list; mixed/uniform page representation is correct; each direct
  page has one enabled owner; direct reads equal the region callback for every
  byte, and writes through the bus and through the region are visible to each
  other (RAM restored afterwards). The layout snapshot (segments, page entries,
  host pointers, per-byte table pointers, per-byte owners) is identical after
  construction, after 16M ticks of firmware, across display power off/on and
  BLKCON timer power off/on, and after the checks. Disabled display SFRs read
  as unmapped. A new region, a moved region, a kill, a direct-access change,
  disabling a direct region and a new segment are each rejected and leave the
  layout unchanged. CW models: 107–111 regions, 16 segments, 2,904–3,120 direct pages.
- All 21 original golden traces match; all 21 reference/predecoded v2
  full-state pairs match; no golden file changed.
- All 42 scheduler comparisons (21 workloads × both interpreters) pass with
  CPU batches enabled while observed: CPU state, the reference tick of every
  instruction and interrupt, serialized machine state and timing state agree at
  every checkpoint (2,018 / 2,628 / 6,890 per boot/type/int run). An `int`
  workload executes about 10 M instructions inside about 0.7–1.05 M batches.
- `schedule-unit` (158 boundary cases, both clock models), `u8-check`
  (both models), `debug-check` (321 assertions), `core-check` and the 11 Python
  harness tests pass. Log: sibling `build-tools/validate-p5-mmu.log`.

## Performance

`benchmark.py --compare-schedulers --repeat 3`, alternating paired runs of the
same binary (reference interpreter), all runs agreeing on counts and final state.
Speedup is the median of per-pair `tick seconds / events seconds - 1`.

| Model | Workload | tick Mticks/s | events Mticks/s | Paired speedup | P3 (idle only) |
|---|---|---:|---:|---:|---:|
| fx-991CN CW | boot | 38.96 | 524.32 | +1274% | 6.53× |
| fx-991CN CW | type | 32.59 | 231.13 | +626% | 2.39× |
| fx-991CN CW | int | 28.27 | 125.58 | +340% | 1.66× |
| fx-95CN CW | boot | 42.60 | 1718.71 | +4022% | none skipped |
| fx-95CN CW | type | 35.85 | 175.04 | +384% | none skipped |
| fx-95CN CW | int | 38.13 | 196.10 | +426% | none skipped |

Raw data: sibling `build-tools/benchmark-p5-batch.json`. Local medians, not a
general claim. Real-clock batches average about 10 instructions (HTBR edges
and MMIO polling end them), so per-batch overhead now dominates fx-991 `int`;
the estimated CPU share there is about 8%, against 29% for fx-95 `int`.

## Limits and next steps

- Real-clock batches end at every HTBR transition (128 HSCLK edges), so they
  hold at most about 64 instructions; MMIO polling ends them earlier. Making
  the HTBR counter lazy would lengthen them.
- Batching is still limited to the ClassWiz II family with ROM baselines.
- The JIT can now bake page-table pointers and direct host pointers into code,
  and must call the MMU slow path (which syncs the batch) for other pages.

## Update: lazy HTBR, in-batch resync and the first JIT

2026-11-14, Windows x64 Release.

### Longer batches

- **Lazy HTBR.** Only the HTBR output bit the watchdog observes
  (`HTBRObservedOutputs`, bit 5) is an event. `AdvanceQuietClocks` applies
  several HTBR increments at once, with `HTBCReset` and `HSCLK_output` exact.
- **In-batch resync.** A slow-path access (`SyncCpuBatch`) no longer ends the
  batch. After the instruction the batch recomputes `NextIdleEventIn()`,
  shrinks its span, re-derives the next CPU tick from the clock counters and
  continues. BCD coprocessor accesses stay time-ordered, which the BCD
  cycle model needs. fx-95 `int` went from about 730k batches to 1,195.
- Fixed on the way: `Keyboard::input_filter` was uninitialised (rare
  run-to-run mismatch), and headless builds no longer poll host stdin for
  the UART.

### JIT

- `src/Chipset/U8Jit.{hpp,cpp}`, `U8JitEmitter.hpp`, and one emitter file per
  instruction group (`U8JitAlu/Shift/Mem/Branch.cpp`). asmjit `x86::Assembler`,
  fixed registers (CPU, context, page table, budget), basic blocks of up to 32
  units that end at branches, PSW writes, a slow-path access that dirtied the
  batch, or the batch budget. Instruction *i* of a block runs at batch tick
  `t0 + i * step`, so slow-path accesses sync to the same tick as the
  interpreter.
- Inline fast path through `MMU::PageAt` host pointers; other pages call the
  MMU, which syncs the batch. Unhandled forms and DSR-prefixed units call
  the interpreter for that unit. Exceptions are caught in helpers and
  rethrown after the block.
- Selected with `--engine jit` (`CPU::Interpreter::Jit`); used only inside CPU
  batches and only when no debugger checks, stack tracking, function hooks,
  instruction or memory hooks are active. Elsewhere the predecoded
  interpreter runs.
- Invalidation is explicit: `Chipset::InvalidateCode()` (ROM reload, TI code
  write, flash programming, plugin `rom_data` writes) flushes the cache at the
  next batch. There is no per-block code check, by design. Plugin writes
  through the raw `GetRom()` pointer are not seen; this waits for the plugin
  API rework.
- Native coverage: 163 of 165 forms. CTRL kinds 6/7 (they write PSW from
  the exception state) and every DSR-prefixed unit use the interpreter.
  On real firmware 97.8–99.0% of the compiled instructions are native.

### Validation

- `jit-check <model> [--group alu|shift|mem|branch|all]`: random sequences
  from random states, run as one block and through `CPU::Next()`, comparing
  full CPU state, RAM and the debugger instruction count. Callback
  (SFR) regions are disabled during the check so that computed addresses
  hitting them read 0 in both runs. All groups: 4 × 50,000 sequences on
  fx-991CN CW (lengths 8 and 16) and 30,000 on each other model, all agree.
- `engine-check <model> [run options]`: the same workload with batches, first
  predecoded, then JIT; CPU state and serialized machine state compared every
  checkpoint. `regress.py --compare-jit`: 21 of 21 pass.
- Full acceptance unchanged (`build-tools/validate-p5-jit.log`): mmu-check,
  schedule-unit, u8-check, debug-check (321 assertions), core-check, 11
  Python tests, 21 golden traces, 21 engine and 42 scheduler comparisons.

### Performance

Events scheduler, median of 5 runs, same binary
(`build-tools/benchmark-p5-jit-*.json`):

| Model | Workload | predecoded s | jit s | Change |
|---|---|---:|---:|---:|
| fx-991CN CW | boot | 0.024 | 0.024 | ±0% |
| fx-991CN CW | type | 0.084 | 0.071 | +18% |
| fx-991CN CW | int | 0.405 | 0.286 | +42% |
| fx-95CN CW | boot | 0.011 | 0.005 | +120% |
| fx-95CN CW | type | 0.120 | 0.097 | +24% |
| fx-95CN CW | int | 0.282 | 0.259 | +9% |

Blocks are short: about 3.3 instructions per block run on fx-991 `int`
(10.6M instructions in 3.3M runs), so entry/exit and the table lookup per
block dominate. Next: block chaining inside a batch, flag liveness, native
DSR-prefixed accesses.

## Update: native DSR prefixes, CTRL 6/7, block linking

2026-11-14, Windows x64 Release.

- **DSR prefixes are native.** The core emits each prefix (`impl_last_dsr`,
  `reg_dsr`) and clears `reg_dsr` after the unit, as
  `CPU::CompleteInstruction` does. With a nonzero DSR the MMU uses segment
  DSR and the low 16 bits for every access, so `Emitter::LookupPage` indexes
  the page table of that segment: a constant table when the DSR is known at
  compile time (immediate prefix, also tracked across units of a block),
  otherwise `reg_dsr` at run time. Segments the MMU remaps (real ClassWiz II
  hardware, segment >= 0x10; the fx-5800P hook at 0x100000) always take the
  slow path; a slow access that corrupts the fetch stride ends the block.
- **CTRL 6/7** (`MOV PSW, Rm/#imm`) are native terminators.
- Native coverage: 165 of 165 forms. On real firmware 98.8–99.3% of compiled
  instructions are native (the rest: POPL, RTI, SWI, BRK, ICE instructions).
- **Block linking.** A block ending at a native branch, a PSW write or its unit
  limit jumps through the entry table (`Impl::segments`) straight into the
  compiled block at the new CSR:PC, after charging the budget. It returns to
  the batch loop when the budget is used up, the target is not compiled yet,
  CSR/PC would need normalization, or an interrupt is pending (PSW writers then
  return so the loop can re-check acceptance). Helpers compute the tick of a
  unit from `ctx.done` (instructions run by earlier blocks of the chain).
- **Dormant interrupts.** Maskable interrupts pending while MIE is clear or
  ELEVEL > 1 (`Chipset::InterruptAcceptable`) no longer prevent or end CPU
  batches; `AcceptInterrupt` does nothing for them until PSW changes.
- Code invalidated during a batch (flash programming) now flushes before the
  next block runs.
- New counters: `bench` prints JIT slow-path accesses / interpreted
  instructions and why RUN ticks were not batched.

### Validation

- `jit-check` now adds 0–2 random DSR prefixes to about a quarter of the
  instructions, starts from random `reg_dsr`/`impl_last_dsr`, and restores
  writable pages of all segments. fx-991CN CW: 4 × 50,000 sequences; every
  other model 30,000; all pass, 165/165 forms native.
- `regress.py --compare-jit`: 21 of 21 pass. Full acceptance unchanged
  (`build-tools/validate-p5-link.log`).

### Performance and where the time goes

Median of 5, same binary (`build-tools/benchmark-p5-link-*.json`; this run
was slower overall than the previous one, compare within a row):

| Model | Workload | predecoded s | jit s | Change |
|---|---|---:|---:|---:|
| fx-991CN CW | boot | 0.025 | 0.025 | ±0% |
| fx-991CN CW | type | 0.082 | 0.076 | +8% |
| fx-991CN CW | int | 0.412 | 0.314 | +31% |
| fx-95CN CW | boot | 0.010 | 0.005 | +100% |
| fx-95CN CW | type | 0.138 | 0.117 | +18% |
| fx-95CN CW | int | 0.378 | 0.323 | +17% |

Linking cut block entries from C++ (fx-991 `int`: 3.3M to 1.17M; fx-95 `int`:
480k to 76k) but barely changed wall time: compiled code is no longer the
bottleneck.

- fx-991CN CW `int`: 1.16M MMU slow-path accesses (the BCD coprocessor), 829k
  of them resynchronize peripherals; batch resyncs take about 21% of the time.
- fx-95CN CW `int` (emulator clock): only 2.53M of 5.14M instructions run in
  batches. Maskable interrupt 5 is accepted about 3.9M times in the run and
  re-raised right after each return, so ticks with an acceptable interrupt
  fall back to the tick loop. Accepting interrupts inside the batch (as
  `TickU8` would at the next tick) is the next step for these models.

## Update: interrupts accepted inside CPU batches

2026-11-15, Windows x64 Release.

- **In-batch acceptance.** `TickU8` calls `AcceptInterrupt` at the start of
  every tick while an interrupt is pending, before the CPU. Inside a batch span
  the ticks between two instructions do nothing else (no peripheral or clock
  event; `TickAfterInterrupts` has no override), so `RunCpuBatch` now handles
  ticks `last + 1 .. t` itself before each instruction
  (`Chipset::AcceptBatchInterrupts`): it accepts once per tick while one is
  taken, and stops at the first that is masked or blocked by `isMIBlocked`
  (nothing changes until the next instruction). Before taking one it syncs
  peripherals to that tick (their part of the tick precedes acceptance), then
  recomputes the deadline, since peripheral deadlines may depend on the pending
  flags. Reset, break and emulator interrupts still end the batch
  (`BatchTakesInterrupts`); batches no longer refuse to start because an
  interrupt is acceptable.
- `AcceptInterrupt` is split into `SelectInterrupt` (which interrupt, and
  whether it is taken) and the raise itself; behaviour is unchanged.
- **Emulator keyboard deadline.** On emulator-clock models the keyboard
  re-raises EXI0INT every tick while its ready status is above 1, so it
  reported an event at every tick. `Chipset::MaskableRaiseIsIdle` tells whether
  that `TryRaise` would change nothing (request latched and pending or masked,
  no `on_interrupt` hook); the keyboard then reports no event.
- **Short batches back off.** A batch that ran fewer than 8 instructions counts
  as a missed probe. In the fx-95 interrupt storm (interrupt 5 is taken about
  every three instructions and raised again on the next tick) each in-batch
  acceptance shortens the span to one tick, and entering/leaving batches cost
  more than ordinary ticks (0.41 s vs 0.25 s for `int`).
- Bug found while doing this: the batch end must be the span after the loop
  (it shrinks at syncs), not the span on entry; the scheduler comparison caught
  it at once.
- `bench` prints interrupts accepted inside batches.

### Validation

- Full acceptance unchanged (`build-tools/validate-p5-irq.log`): 21 golden
  traces, 21 full-state engine comparisons, scheduler comparisons with both
  engines, `mmu-check`, `schedule-unit`, `u8-check`, `debug-check`,
  `core-check`, Python tests. `regress.py --compare-jit`: 21 of 21
  (`build-tools/regress-p5-irq-jit.log`).
- Before the backoff was added, the version that accepted 1.3M interrupts in
  batches on fx-95 `int` passed `schedule-check` (3028 checkpoints) with both
  engines.

### Performance

Paired runs of the previous and the new binary, alternating order, median of 5,
`--engine jit`, identical final state hashes (`build-tools/benchmark-p5-irq-paired.*`):

| Model | Workload | before s | after s | Change |
|---|---|---:|---:|---:|
| fx-991CN CW | boot | 0.022 | 0.023 | noise |
| fx-991CN CW | type | 0.068 | 0.065 | +5% |
| fx-991CN CW | int | 0.275 | 0.283 | noise |
| fx-95CN CW | boot | 0.006 | 0.006 | ±0% |
| fx-95CN CW | type | 0.110 | 0.091 | +21% |
| fx-95CN CW | int | 0.289 | 0.243 | +19% |
| fx-82CN CW | boot | 0.022 | 0.022 | ±0% |
| fx-82CN CW | type | 0.072 | 0.072 | ±0% |
| fx-82CN CW | int | 0.098 | 0.096 | +2% |

The fx-95 storm phases still run as ordinary ticks (about 2.6M ticks in probe
backoff); handling them faster needs cheaper event ticks, not more batching.
fx-991CN CW remains bound by BCD coprocessor syncs (about 21% of `int`): every
slow access advances all peripherals and recomputes every deadline.

## Update: registers synced for their own peripheral

2026-12-09, Windows x64 Release.

Counting bus accesses inside CPU batches showed where the fx-991CN CW `int`
syncs came from: about 89% were BCD coprocessor registers (`BCDCMD` writes,
register A-D reads and writes, `BCDFLG`), about 11% display RAM writes; every
one advanced all peripherals and the clocks, recomputed every deadline and
ended the JIT block.

- **`MMURegion::sync_owner`.** A peripheral may name itself as the owner of a
  region whose handlers read and change only its own state (they may stop the
  CPU, but not touch clocks, interrupts, the run mode or other peripherals),
  provided its `Advance` does not read the chipset clocks. Inside a batch an
  access to such a region advances only the owner to the executing tick
  (`Chipset::SyncCpuBatch(owner)`); the owner then leads the rest of the
  machine by `Peripheral::batch_lead` ticks, and later full syncs and the batch
  end (`SyncBatchTo`) advance each peripheral from its own lead. Calls are
  counted from the synced clock state, so the split is exact. After the access
  `CheckBatchOwner` ends the JIT block only if the access stopped the CPU or
  moved the owner's deadline (taken with the clock phase at the access tick)
  into the span; otherwise the block goes on.
- Owners: all BCD registers, and display RAM (`Screen/Buffer`,
  `Screen/Buffer1`; the screen has no clock, so nothing is advanced).
- **BCD macros step lazily.** A running macro changes only BCD registers, which
  are brought up to date on access (above) or when a quiet span is skipped
  (`Advance`). Its steps are events only while the CPU waits for it (a command
  or macro request written during the macro is pending). The workloads below
  use `BCDCMD` only, so this has no measured effect on them.
- **Fix:** `BCDREG` was never initialised (not by `Reset` either), so a macro
  reading a register before any write used heap contents; it is now zeroed once
  at construction. The new check found this (the reference run differed from
  itself); ROM workloads write the registers before use.
- `bench` reports owner-only syncs next to full bus syncs.

### Validation

- `schedule-unit` runs a new program from scratch ROM space (as in
  `jit-check`): BCD register and command traffic, display RAM writes, a macro
  started inside a batch and polled, and a command written during a macro
  (the CPU stalls until it ends). Event scheduling with the predecoded
  interpreter and with the JIT must match the reference at 160 uneven slice
  boundaries; it asserts that owner-only syncs happened. Passes on fx-991CN CW
  and fx-95CN CW.
- Mutation check: advancing each peripheral by the whole span at a full sync
  (ignoring its lead) fails at checkpoint 4 on both models. Skipping the
  deadline update in `CheckBatchOwner` passes, as expected: for BCD it is an
  equivalent mutant (its state is exact whenever it is observed, and its only
  external effect, resuming a stalled CPU, happens outside batches).
- Full acceptance unchanged (`build-tools/validate-p5-owner.log`): 21 golden
  traces, 21 full-state engine comparisons, scheduler comparisons with both
  engines, `mmu-check`, `schedule-unit`, `u8-check`, `debug-check`,
  `core-check`, Python tests. `regress.py --compare-jit`: 21 of 21
  (`build-tools/regress-p5-owner-jit.log`).

### Performance

Full syncs and their share of time (`bench`, `--engine jit`):

| Model | Workload | full syncs before | after (+ owner-only) | resync time before | after |
|---|---|---:|---:|---:|---:|
| fx-991CN CW | int | 829,509 | 10,815 (+1,144,895) | 21.5% | 0.4% |
| fx-991CN CW | type | 60,458 | 8,849 (+87,011) | 6.6% | 1.2% |
| fx-82CN CW | int | 92,163 | 11,425 (+130,512) | 7.5% | 1.1% |
| fx-82CN CW | type | 60,458 | 8,855 (+86,971) | 6.2% | 1.2% |

JIT block runs on fx-991CN CW `int` fell from 1,174,437 to 375,653.

Paired runs of the previous and the new binary, alternating order, median of 5,
`--engine jit`, identical final state hashes (`build-tools/benchmark-p5-owner-paired.*`):

| Model | Workload | before s | after s | Change |
|---|---|---:|---:|---:|
| fx-991CN CW | boot | 0.023 | 0.024 | noise |
| fx-991CN CW | type | 0.069 | 0.065 | +6% |
| fx-991CN CW | int | 0.293 | 0.230 | +27% |
| fx-95CN CW | boot | 0.005 | 0.006 | noise (1 ms) |
| fx-95CN CW | type | 0.093 | 0.091 | +2% |
| fx-95CN CW | int | 0.249 | 0.243 | +2% |
| fx-82CN CW | boot | 0.022 | 0.022 | ±0% |
| fx-82CN CW | type | 0.067 | 0.066 | +2% |
| fx-82CN CW | int | 0.095 | 0.091 | +4% |

Remaining on fx-991CN CW `int`: batches average 41 instructions (259,208
batches, 262,803 ordinary ticks next to an event). From the counts, most
boundaries are LSCLK edges (32.768 kHz, one per 128 ticks on real-clock
models; about 173,000 fall in RUN time) and HALT/wake transitions; this split
is an estimate, not measured per source. Slow-path bus accesses still cost a
helper call each (1.16 million).

### Note: `int` on fx-82CN CW and fx-95CN CW

These two models have no integral. On them the `int` keys type
`0100Pol(sin(x)` and every EXE ends in a syntax error (final screens checked
with `trace --screen`), so their `int` rows in the tables of this file measure
that error-screen input sequence, not an integration. The other five models,
including fx-991CN CW, compute the integral (67.24508721).

## Update: `table` workload

2026-12-09. fx-82CN CW and fx-95CN CW had no computation workload (`int` is a
syntax error there), so `workloads.json` gains `table`, which every CN CW model
can run: the Table app with f(x) = sin(sin(sin(x)))+cos(cos(cos(x)))+tan(tan(x))
for x = 1..30, generated once (about 6.3M instructions; about 13M CPU-bound
ticks on real-clock models). The keys that open Table and Define f(x) differ
by HOME/menu layout, so a workload may now give `menu` keys and per-model
`menu_by_model` overrides (fx-999CN CW and its Sample: Table is the fifth HOME
item; FY528A: menu items are chosen by digit). `regress.workload_args` takes
the model directory name; `benchmark.py` passes it too; a unit test covers the
selection. All seven final screens were checked to show the same table.

Validation: seven new golden traces (now 28 in total); for `table` the
reference/predecoded full-state comparison, the JIT engine check and the
scheduler check with both engines pass on all seven models
(`build-tools/regress-table-check.log`).

Paired runs of the binary before and after owner-only sync, alternating order,
median of 5, `--engine jit`, identical final state hashes
(`build-tools/benchmark-p5-owner-table-paired.*`):

| Model | Workload | before s | after s | Change |
|---|---|---:|---:|---:|
| fx-991CN CW | table | 0.294 | 0.227 | +30% |
| fx-95CN CW | table | 0.152 | 0.105 | +45% |
| fx-82CN CW | table | 0.280 | 0.218 | +28% |

Full syncs on `table` (`bench`): fx-82CN CW 882,499 to 13,960, fx-95CN CW
892,198 to 2,431, fx-991CN CW 883,446 to 13,905; their share of time fell from
22-28% to under 1%. In the same run fx-991CN CW `int` was again +27%;
fx-82CN CW `type`/`int` measured +12%/+13% here against +2%/+4% in the earlier
run, so those two vary between runs by about ten points.

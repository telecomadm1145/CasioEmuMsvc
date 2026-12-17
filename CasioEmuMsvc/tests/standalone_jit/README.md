# ePS and T4x JIT

CasioEmuMsvc can now translate supported operations on ePS6800, ePS6009, ePS9500, ePS6800W192 and TI MultiView/T4x to x86-64 or AArch64 machine code. Use the existing Enable JIT setting. All other instruction and debugging paths retain the reference interpreter.

- T4x caches PC-keyed blocks (at most 24 words) that end at a control transfer or fallback. The launcher respects the remaining instruction budget; code edits and ROM loads invalidate cached blocks. Calls, I/O, pending interrupts and debugging features that need per-instruction observation use the interpreter.
- ePS emits one instruction per original timer boundary. Fetched opcode determines native code; the branch operand, next PC and RAM bank are live inputs. MMIO, indirect memory, pending interrupts, repeated instructions, trace and idle/sleep paths that cannot use the native boundary fall back.
- Caches are per emulator and never serialized. Unsupported hosts or a build with JIT disabled use the regular interpreter.

## Reproducible, ROM-free checks

CMake ≥ 3.24, a C17/C++20 toolchain, and the bundled AsmJit submodule are sufficient; SDL is not required for this test target.

```sh
cmake -S CasioEmuMsvc/tests/standalone_jit -B out -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build out --parallel
ctest --test-dir out --output-on-failure
./out/cemu_cpu_jit_check all --exhaustive --seed 0xf17e
```

On Windows use the Visual Studio generator (`-A x64`), `--config Release` to build, `-C Release` for CTest and `out\Release\cemu_cpu_jit_check.exe`. Add `--bench` to time an explicitly synthetic steady-state loop or use `--iterations N` to vary randomized coverage. `--exhaustive` enumerates every supported **native opcode word**, not all inputs or the entire ISA. `-DCEM_TEST_INTERPRETER_ONLY=ON` tests the no-JIT build.

For a desktop headless build (`-DBUILD_EXECUTABLE=ON -DCASIOEMU_BUILD_HEADLESS_TOOLS=ON`):

```text
cemu_headless run <model-directory> --rom <image> --engine jit --boot 0 --ticks 40000
cemu_headless engine-check <model-directory> --rom <image> --engine jit --checkpoint 4000
cemu_headless core-check <nX-model-directory> <scratch-directory> --jit
```

The core-check extension creates its own ePS/T4x images and compares the warmed
debugger on every core. The model directory can also be synthetic. Use
`python3 CasioEmuMsvc/tests/standalone_jit/cli_smoke.py <path-to-cemu_headless>`
to run it with automatically generated models. The model command may populate
the model directory's config cache; give it a copy. Zero native instructions
do not count as successful verification of the native path.

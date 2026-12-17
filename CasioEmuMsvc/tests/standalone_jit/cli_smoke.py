#!/usr/bin/env python3
"""Exercise the real optional headless CLI with generated (not vendor) ROMs."""
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile


def words(*ops):
    return b"".join(op.to_bytes(2, "little") for op in ops)


def model(parent, name, hardware, rom, u16=False):
    path = parent / name
    path.mkdir()
    cfg = {
        "model_name": name, "hardware_id": hardware, "csr_mask": 15,
        "real_hardware": True, "pd_value": 0, "interface_path": "",
        "rom_path": "toy.bin", "flash_path": "", "ink_color": {"r": 0, "g": 0, "b": 0},
        "enable_new_screen": False, "is_sample_rom": False, "legacy_ko": False,
        "u16_mode": u16, "large_model": True, "ml620_mirroring": False, "buttons": [], "sprites": {},
    }
    if hardware == 13:
        cfg["status"] = [{"sprite": "test", "byte": 0, "bit": 0}]
    (path / "config.json").write_text(json.dumps(cfg), encoding="utf-8")
    (path / "toy.bin").write_bytes(rom)
    return path


def main(exe):
    env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy")
    with tempfile.TemporaryDirectory(prefix="cemu-cli-") as d:
        root = Path(d)

        def run(*args, expect=0, has=None):
            proc = subprocess.run([exe, *map(str, args)], cwd=root, env=env,
                                  text=True, capture_output=True, timeout=45)
            if proc.returncode != expect or has and has not in proc.stdout + proc.stderr:
                raise RuntimeError(f"{args}: exit {proc.returncode}: {proc.stdout}\n{proc.stderr}")
            return proc.stdout

        run("--help", has="cemu_headless run")
        run("help", "run", has="--rom FILE")
        run("engine-check", "--help", has="--checkpoint N")
        run("run", expect=2, has="missing arguments")
        run("not-a-cemu-command", "anything", expect=2, has="unknown command")
        run("run", "unused", "--rom", expect=2, has="missing value")

        nx_rom = bytearray(0x60000)
        nx_rom[0:4] = words(0x9000, 0x0100)
        nx_rom[0x100:0x104] = words(0x0042, 0xCEFE)
        cwii = model(root, "cwii", 5, nx_rom, True)
        eps = model(root, "eps", 9, words(0x4E12, 0x2180, 0xC000).ljust(0x20000, b"\0"))
        t4x = model(root, "t4x", 13, words(0x5013, 0x8091, 0xF000).ljust(0x20000, b"\0"))
        run("run", cwii, "--rom", "missing.bin", expect=2, has="cannot open ROM image")
        run("run", eps, "--engine", "predecoded", expect=2, has="nX-U8/U16")
        for path in (cwii, eps, t4x):
            run("run", path, "--engine", "reference", "--boot", 0, "--ticks", 16000, has="completed ")
            checked = run("engine-check", path, "--engine", "jit", "--boot", 0, "--ticks", 32000,
                          "--checkpoint", 4000, "--rom", "toy.bin", has="engine check passed")
            print(f"{path.name}: {checked.strip().splitlines()[-1]}")
        override = bytearray(nx_rom)
        override[0x100] = 0x61
        (root / "override.bin").write_bytes(override)
        run("run", cwii, "--rom", "override.bin", "--boot", 0, "--ticks", 20000, has="completed ")
        run("core-check", cwii, root / "suite", "--jit", has="PASS cpu-jit-debug-check")
        run("core-check", cwii, root / "formats", "--rom-formats", has="[abs-check] ALL CHECKS PASSED")
    print("PASS headless CLI smoke")


if __name__ == "__main__":
    if len(sys.argv) != 2:
        raise SystemExit("usage: cli_smoke.py <path-to-cemu_headless>")
    main(str(Path(sys.argv[1]).resolve(strict=True)))

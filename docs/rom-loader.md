# Program ROM image loader
The selected model identifies the hardware. Boot and hot reload use the same
`DecodeRomImage` path; it prepares normalized ROM bytes and optional symbols,
entry address, target name and source identity without changing the machine.
Only a successful hot reload publishes the new metadata, invalidates code and
resets the selected machine. The stock ROM reset vector is still authoritative;
a declared ELF or HEX entry is metadata, not a host-side jump.

| Format | Accepted models | Placement |
|---|---|---|
| Raw binary | Existing nX-U8/U16, ePS and T4x models | Unchanged per-model ROM encoding; the separate Flash path is unchanged |
| LAPIS OMFU8 absolute .abs | nX-U8/U16 | Existing nX code/table and hardware alias mapping; relocatable inputs are rejected |
| LAPIS U16_U8CORE ELF32 little-endian ET_EXEC | nX model with a compatible program | LMA from the Harvard image; not a generic OS ELF loader |
| Intel HEX .hex/.ihex | nX-U8/U16 | Byte-addressed code ROM, FF-filled gaps, checksummed records 00–05 |

The loader does not infer the calculator model from a filename or OMF target
string. Program code must be written for the configured core, model and
memory map. Structured formats are not generic ePS or T4x ROM encodings.
Initialized data load images may occupy program ROM at their ELF LMA, but
the emulator does not copy them to RAM or initialize BSS for the program.
S-record files remain a test comparison input only. Third-party SDK tools and
ROM images are not bundled.

Load a file using **Hardware Controller → Advanced → Load ROM image**, select
it as the model ROM, or use `cemu_headless run ./model --rom ./program.hex --engine jit`. The Code Viewer and Labels windows use
the current ROM image's symbols, when provided.

Run `cemu_headless core-check <nX-model-directory> <scratch-directory> --rom-formats` for synthetic fixtures
generated in memory and through the model startup path. When legitimately
available, add `--omf`, `--omf-nodbg`, `--elf` or `--srec` for the existing
official-toolchain fixture checks. Those files are not required for the
synthetic suite; use the compatibility alias `abs-check` for these optional inputs.

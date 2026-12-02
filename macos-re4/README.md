# Resident Evil 4 (CUSA33388) on shadPS4 for macOS

This branch is a known-good setup: the game boots to the title screen on an Apple Silicon Mac (M5 Max, macOS 27).

- Emulator: shadPS4 at commit `8317cf4` (nightly `Pre-release-shadPS4-2026-11-30-8317cf4`). This branch makes no changes to the emulator code.
- Game version: 01.00 (`APP_VER 01.00`).

## Why it crashed on macOS

macOS reserves virtual addresses `0x1000000000`–`0x6FFFFFFFFF` in every process, both native and Rosetta, so `mmap` there fails with EPERM. RE Engine hard-codes two GPU virtual-address allocators inside that range:

| Allocator | Base | Size | Set at (eboot VA) |
|---|---|---|---|
| Main | `0x2000000000` | `0x1C00000000` | `0x767f8e3` |
| Secondary | `0x1E00000000` | `0x200000000` | `0x76800c7` |

The first fixed mapping (`sceKernelBatchMap`, called from eboot VA `0x768f77d`) lands at `0x2000000000` and fails:

```
address_space.cpp:801 Map: Assertion Failed! mmap failed: Permission denied
```

## The patch

`RE4_macOS_memory_patch.xml` moves both bases up by `+0x8000000000`, to `0xA000000000` and `0x9E00000000`. Shifting by exactly this amount leaves address bits 0–38 unchanged, so the engine's own range checks, such as `(addr & 0x3000000000) == 0x2000000000`, still match.

The `Address` values in shadPS4 patch files are absolute guest addresses, meaning the eboot VA plus `0x400000`.

## Running

```
shadps4 -p macos-re4/RE4_macOS_memory_patch.xml -g /path/to/CUSA33388
```

## Extracting the game

LibOrbisPkg's `PFSCReader` decompresses each sector with a single `DeflateStream.Read`. On .NET 6 and later that call can return a short read, which leaves zero-filled gaps in the output: in this game, about 1,200 corrupted assets in `re_chunk_000.pak`, which crashes the game during resource loading. Use the fixed fork: https://github.com/zeescriptdev/LibOrbisPkg (tag `re4-macos-v0.1.0`).

## Known issues

- Graphics are degraded. The shader recompiler logs errors such as `flatten_extended_userdata_pass.cpp: Failed to compute offset for SRT walker`.
- Gameplay past the title screen has not been verified yet.

## tools/

These are SELF parsing and disassembly helpers used to trace the issue. They need `pip install capstone`. Set `RE4_EBOOT=/path/to/eboot.bin` and run them as `python tool.py <tools_dir> ...`.

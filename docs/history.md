# RE4 on shadPS4 / macOS — history (superseded detail, chronological; current state is in HANDOFF.md)

Project root: `/Users/zee/Games/shadps4-re4/` (docs in `docs/`, logs in `logs/`, tools in `tools/`, launcher `run-re4.sh`). Game files: `/Users/zee/Games/CUSA33388`.

## State (2026-12-02)
- Game at `/Users/zee/Games/CUSA33388` (first extraction was CORRUPT, see below). Re-extraction with the fixed tool goes to `/Users/zee/Games/CUSA33388.fix`, then its `uroot/*` replaces the game files (keep `sce_sys` metadata added by hand: param.sfo, icon0/pic0/pic1, snd0.at9, playgo-*, pronunciation.*, trophy/trophy00.trp).
- shadPS4 nightly `Pre-release-shadPS4-2026-11-30-8317cf4` installed in the Qt launcher and selected (v0.21.0 kept; backups `versions.json.bak`, `qt_ui.ini.bak`).
- Instrumented build: `build-instrumented/shadps4` (logs guest callers of map calls, BatchMap stack scan, allocator bases). Source/build tree in the session scratchpad `src/shadPS4` (memory.cpp diff only). Run it with `VK_DRIVER_FILES=<dir>/kosmickrisp_mesa_icd.json DYLD_LIBRARY_PATH=<dir>`.
- Firmware modules and system fonts are NOT present; must be dumped from your own PS4.

## Fix 1 — macOS memory (DONE, verified)
- macOS forbids mapping `0x1000000000`–`0x6FFFFFFFFF` in every process (verified, mmap → EPERM).
- RE Engine has two GPU VA allocators: base `0x2000000000` size `0x1C00000000` (set at VA `0x767f8e3`) and base `0x1E00000000` size `0x200000000` (VA `0x76800c7`). First fixed map = `sceKernelBatchMap` from VA `0x768f77d`.
- `RE4_macOS_memory_patch.xml` shifts both by `+0x8000000000` (→ `0xA000000000`, `0x9E00000000`). +0x8000000000 keeps bits 0–38 so engine checks like `(addr & 0x3000000000) == 0x2000000000` still match.
- Patch `Address` = absolute guest address = file VA + `0x400000` (shadPS4 subtracts 0x400000). Earlier attempts used raw VA and patched the wrong bytes.
- Verified: allocator bases read back as patched, game maps at `0xA0xxxxxxxx`, runs into resource loading.

## Status after both fixes (2026-12-02)
- Re-extracted and swapped in clean files (all 62,985 zstd entries valid; eboot unchanged).
- Game boots past both crashes: window "CUSA33388 - Resident Evil 4" opens, AvPlayer plays intro video `demo01_*.mp4`, shaders compile, main loop runs (3+ min, no crash).
- Shader recompiler errors seen (`flatten_extended_userdata_pass.cpp: Failed to compute offset for SRT walker`) — possible graphics glitches later.

## Repos, tags, PRs
- Rollback point: tag `re4-macos-v0.1.0` in https://github.com/zeescriptdev/shadPS4 (branch `re4-macos` = nightly 8317cf4 + `macos-re4/` patch/docs/tools; instrumentation on `re4-macos-debug-instrumentation`) and in https://github.com/zeescriptdev/LibOrbisPkg (branch `re4-macos` = fix + net11 retarget).
- Upstream PRs: https://github.com/shadps4-emu/ps4_cheats/pull/196 (patch), https://github.com/maxton/LibOrbisPkg/pull/94 (PFSC fix, portable loop; verified byte-identical extraction).
- Title screen reached; START GAME → loading screen. That session was killed by my test run's `pkill` before its outcome was known — needs a rerun to see if loading completes.

## Fix 3 — loading screen hang (IN PROGRESS, 2026-12-02)
Root cause (from `sample <pid> 3`, saved in `logs/sample-loading-hang.txt`, plus disassembly):
- `ResourceManager::parallelProc` spins on an engine spinlock (obj+0x1308, taken in eboot VA `0x784af10`) held by `ResourceManager::loadProc`.
- `loadProc` (VA `0x2a2990`) submitted a request to Wwise `AK::BankManager` (service vtable `0xb6250c8`, submit `0x31fb20`, wait `0x31fd50` = `sceKernelWaitEventFlag`) and waits forever.
- `AK::BankManager` (VA `0x2b2977`) and `SimpleWwiseUpdateThread` (VA `0x2a2043`) are both blocked in `pthread_mutex_lock` on Wwise's main lock (global `0xf8abda8`).
- The holder is the Wwise audio thread `AK::EventManager`: it locks at VA `0x2a6bf0`, then in `0x3488c0` calls `sceAudio3dPortAdvance` + `sceAudio3dPortPush(port, ASYNC)` (VA `0x348a17`/`0x348a25`) while still holding the lock.
- shadPS4 bug: `sceAudio3dPortPush` (`src/core/libraries/audio3d/audio3d.cpp`) calls the blocking `AudioOut::sceAudioOutOutput` (and `DrainAssociatedPorts`) on the caller thread even in ASYNC mode. The audio thread therefore holds the lock ~98% of every audio frame and re-takes it immediately; the HLE mutex is unfair, so the other threads starve. Matches the "Audio3d" label on the compatibility entry.
- Not the cause: RAM (82% free), GPU readbacks, the `.pkg` (single base pkg, validated), shader recompiler errors.

Fix being implemented (Sonnet agent, branch `audio3d-async-push` in the shadPS4 checkout, uncommitted): per-port background output thread; ASYNC push only notifies it and returns; SYNC push/Flush wait on it; Close/Terminate join it. Output build: `build-audio3d/` (run with `./run-re4.sh build-audio3d`).

To verify: launch, START GAME, loading must complete. Re-sample if it still hangs (`sample <pid> 3 -file out.txt`; safe, unlike lldb).

## Speed config
`~/Library/Application Support/shadPS4/custom_configs/CUSA33388.json` (backup `.json.bak`): Log `sync:false`, filter `*:warning Lib.SystemGesture:critical Lib.VrServiceDialog:critical Lib.HmdSetupDialog:critical Core.Linker:error` (stub spam was ~1,100 lines/s), Vulkan `pipeline_cache_enabled`, GPU `fsr_enabled`+`rcas_enabled`, 1920x1080 window, `readbacks_mode:1` (try 0 for speed once loading works).
Hard limits: guest code runs through Rosetta 2 (macOS build is x86_64 only). `neo_mode` (PS4 Pro rendering) untried.
Shader recompiler: ~200 `flatten_extended_userdata_pass.cpp` errors (`ReadLane`/`Phi`/`ReadFirstLane` in SRT offset computation) → likely cause of degraded graphics; next after loading works.

## Fix 2 — corrupt extraction (DONE)
- Next crash: `ResourceManager::parallelProc` access violation at guest `0x7c32fcf` reading garbage, identical regardless of GPU base → bad data.
- `re_chunk_000.pak` check: ~1,200 zstd entries between 7.3–7.9 GB start with zeros. `pkg_validate` on the PKG is all OK → extractor bug.
- Cause: LibOrbisPkg `PFSCReader.ReadSector` used one `DeflateStream.Read`; on .NET 6+ it can return short, leaving zeros. Fixed with `ReadAtLeast` (tool rebuilt at `tools/pkgtool`).
- Verify after re-extract: zstd-magic check on all attr==2 entries of both paks should be ~all OK.

## Run
```
"/Users/zee/Library/Application Support/shadPS4QtLauncher/versions/Pre-release-shadPS4-2026-11-30-8317cf4/shadps4" -p /Users/zee/Games/shadps4-re4/RE4_macOS_memory_patch.xml -g /Users/zee/Games/CUSA33388
```
Log: `~/Library/Application Support/shadPS4/log/shad_log.txt`.

## Next
1. Re-extract, swap files, re-run, read the next blocker.
2. Expected later blockers (reported on other OSes): GPU shader asserts (`V_CMP_U64`, partly implemented upstream), Audio3d.
3. If it boots, submit the memory patch to `shadps4-emu/ps4_cheats` (`PATCHES/ResidentEvil4.xml`, isEnabled="false") and the PFSCReader fix to LibOrbisPkg.

## Tools (`tools/`)
- `pkgtool/PkgTool.Core.dll` — LibOrbisPkg for .NET 11 with the PFSC fix. `DOTNET_ROOT=/opt/homebrew/opt/dotnet/libexec dotnet .../PkgTool.Core.dll`. Fake PKGs: `--passcode 00000000000000000000000000000000`. `pkg_extract` writes under `uroot/` and skips sce_sys metadata; pull it with `pkg_extractentry --passcode <zeros> <pkg> <index> <out>` (indices from `pkg_listentries`).
- `self.py`, `scan.py`, `disas.py`, `imports.py`, `calls.py`, `callers.py`, `relocs.py` — SELF parser and capstone helpers (venv with `capstone`), run as `python -I tool.py <tools_dir> ...`.

Troubleshooting moved to `docs/troubleshooting.md`.

## Fix 3 result + Fix 4 — 1–2 frames per minute in-game (IN PROGRESS, 2026-12-02)
- Fix 3 (Audio3d async push, `build-audio3d/`) VERIFIED by user: loading now completes and the first 3D scene renders. Audio thread still paces itself (waits on `sceKernelWaitEventFlag`, polls `sceAudio3dPortGetQueueLevel`).
- New symptom: scene renders wrong (dark blue shapes) and only 1–2 frames per minute, then stuck. CPU ~109%, everything idle.
- Sample `logs/sample-slow-frames.txt` (symbolized with `nm` on our unstripped build; image base 0x700000000000):
  - `GameThread` waits in a frame barrier (eboot VA `0xa26bb90`, `pthread_cond_wait`) for the render thread.
  - `Renderer::DelayEndTask` is stuck in `sceKernelMtypeprotect` → `Core::VmMap::ProtectType` → `Common::SxLock::xlock_hard` → `std::atomic::wait`.
  - No other thread is inside VmMap/MemoryManager/rasterizer code → nobody is running with the VM-map lock; the waiter is sleeping on a lock that is free (missed wakeup) or leaked.
  - `SxLock` (`src/common/sx_lock.cpp`) is new code from "Core: Memory Manager Rewrite (#5781)" (in nightly 8317cf4).
- Test build `build-sxlock/` = audio3d fix + the two `raw_atomic.wait(x)` calls in `sx_lock.cpp` replaced with a 100 µs sleep-and-recheck. If frames flow → missed wakeup confirmed (then find the real race and fix properly); if still stuck → lock is leaked (check `try_upgrade`/`downgrade`/`UpgradeLock` pairing in `vm_map.cpp:528-549` and the `std::shared_lock` users in `kernel.cpp`).
- Both changes are uncommitted on branch `audio3d-async-push` in the scratchpad shadPS4 checkout.
- Graphics errors (blue scene): ~1,000 shader recompiler errors in `flatten_extended_userdata_pass.cpp` (`ReadLane`/`Phi`/`ReadFirstLane`); separate, next.

## 2026-12-02 update: in-game reached, graphics next

- `build-sxlock` (Audio3d fix + SxLock waiters poll every 100 µs instead of `atomic.wait`) was user-tested: intro cutscenes and first gameplay scene ("Walk" prompt) run at a normal rate. So the 1–2 frames/minute stall is a missed wake-up in `Common::SxLock` waits, not a leaked lock. Proper root cause still open (code review of `src/common/sx_lock.cpp` found no logic race; suspect `std::atomic<u64>::wait/notify_all` under Rosetta). Polling build is the working build for now.
- Startup "hang" was `PipelineCache::WarmUp`; `pipeline_cache_enabled` is now `false`.
- Graphics: pre-rendered videos are correct; real-time 3D has flat/blue/black materials. Log: `flatten_extended_userdata_pass.cpp ComputeOffset` fails on `ReadLane` (412), `Phi` (264), `ReadFirstLane` (51) plus 98 `Sharp source was not flatenned`. Upstream has no RE Engine remake in-game on any OS (compat #2596 is `status-nothing`), so this needs our own recompiler fix.
- `dump_shaders: true` set in `custom_configs/CUSA33388.json` for one diagnostic run (dumps under `~/Library/Application Support/shadPS4/shader/dumps`). Turn it off afterwards.
- Uncommitted work still only in the scratchpad checkout (branch `audio3d-async-push`): Audio3d fix + sx_lock polling. Needs user permission to commit/push.

### Performance analysis (2026-12-02, agent report, read-only)

- In-game "hangs" are synchronous pipeline compiles on `shadPS4:GpuCommandProcessor` (78–86% of its samples): ~50% Apple MSL source compile (`newLibraryWithSource`), ~13–15% Metal pipeline-state creation, ~9% KosmicKrisp SPIR-V→MSL. No async/worker path exists in `vk_pipeline_cache.cpp` (`GetGraphicsPipeline` :404, `GetComputePipeline` :434).
- shadPS4's own cache (`~/Library/Application Support/shadPS4/cache/CUSA33388`, SPIR-V + keys) holds no GPU binaries; `WarmUp` (`vk_pipeline_serialization.cpp:304`) is serial on the main thread and re-pays the Metal compile per pipeline. `VkPipelineCache` data is never saved (`getPipelineCacheData` unused); KosmicKrisp would only store MSL text in it anyway.
- Metal's own cache does persist: `$(getconf DARWIN_USER_CACHE_DIR)/com.shadps4-emu.shadps4/com.apple.metal/` (33 MB libraries, 9 MB functions). Open question: why compiles still miss it (new shaders vs. unstable MSL text).
- Options ranked: (C) find why Metal cache misses; (B) background/parallel WarmUp with `pipeline_cache_enabled: true`; (A) async graphics pipeline creation with draw skipping (computes stay sync); (D) persist VkPipelineCache, low value.
- `dump_shaders` is back to `false`. 652 shaders were dumped to `~/Library/Application Support/shadPS4/shader/dumps` for the graphics analysis.

### Graphics analysis (2026-12-02, agent report on 553 dumped shaders)

- Scripts: scratchpad `shader_analysis/` (temp; re-creatable). Right dump stage is `pre-res-patch`.
- P1 (main cause, 410 sites / 69 fs+vs shaders, ~3,700 unflattened items): material shaders pick T# descriptors from a buffer-backed table with a GPU-selected index (waterfall loop: `ReadLane(LoadBufferU32, BallotFindLsb(...))`). Not computable by the CPU SRT walker; images get bound null → flat/black/blue.
- P2 (180 sites / 18 shaders): counted loops `for i<8|3|6` reading constant arrays via Phi offset; with DMA off these silently read `flatbuf[0]`. Candidate fix: `direct_memory_access_enabled: true` (untested) or range-copy in the pass.
- P3 (32 sites): ReadFirstLane, all downstream of P1.
- Upstream open PRs that target this: #5503 (buffer-backed sampled-image descriptor arrays, = P1), #5708 (waterfall loop EXEC scope fix), also #5625/#5624 (runtime-indexed sampled image arrays), #5665 (wave reductions, RE2 hang).
- IN PROGRESS: background Sonnet agent is applying #5503 then #5708 to the working tree (no commits), building `build-gfx/` and `build-gfx2/`, and verifying at the title screen by log error counts (`logs/gfx-*.log`). Combined diff will be saved to `patches/gfx-upstream-prs.patch`.

### Graphics fix attempt 1 and 2 (2026-12-02)

- Attempt 1: PRs #5503 + #5708 ported onto the working tree (uncommitted; staged). Builds `build-gfx/` (#5503) and `build-gfx2/` (+#5708) run stably to the title but change nothing: error counts identical, title still flat-shaded (`logs/gfx-pr5503*-title.png`, `logs/gfx-*.log`). Combined diff: `patches/gfx-upstream-prs.patch`.
- Why (verified by script): all 577 failing image sites (533 fs / 32 vs / 12 cs, `ImageSampleRaw`, 8-dword T#) fail only #5503's `scale == 8 && offset == 0` check. RE4 uses 48-byte records with the T# at +16 bytes (scale 12 dw, offset 4 dw). Samplers and buffers are never table-indexed. Downstream code (count, `RefreshImageDescriptorTable`, `ReadConstArray` offsets) also assumes packed 32-byte records.
- Attempt 2 IN PROGRESS (background Sonnet agent): generalise to per-resource (stride, offset), repack records into the flat buffer, remap `ReadConstArray` offsets to `index*8+k`, clamp `ImageDescriptorHandle`. Output `build-gfx3/`, `logs/gfx3-title.log|png`. Open unknown: whether KosmicKrisp reports `shaderSampledImageArrayNonUniformIndexing` (feature gate) and its sampled-image limits; agent checks first.
- Agents can take window-only screenshots (`screencapture -l <CGWindowID>`), so title-screen visual checks need no user input.

### Graphics attempt 2 result (2026-12-02, `build-gfx3/`)

- Driver gate OK: KosmicKrisp reports `shaderSampledImageArrayNonUniformIndexing` true, sampled-image limit 1,048,576, subgroup size 32.
- Generalised (stride, offset) matcher works: ReadLane/ReadFirstLane/"Sharp source was not flatenned" errors 60/2/12 → 0; 16 tables bound at the title. Only the 32 `Phi` (counted-loop constant) errors remain.
- RE4's table is 32,768 records × 48 bytes (index masked `& 0x7fff`), ~3,800 populated at the title. Flat-buffer u16 offsets cap a table at ~8,191 descriptors, so the agent capped at 6,144 (`MaxTableDescriptors`) — indices above that read the null slot; table may grow in-game. Descriptor pool for sampled images raised 8,192 → 1,048,576 after an `ErrorOutOfPoolMemory` assert.
- Picture NOT visibly improved (`logs/gfx3-title.png`), and the build is much slower (6,145 descriptors bound per table per draw; needs caching).
- Next (IN PROGRESS, same agent): test `direct_memory_access_enabled: true` with build-gfx3 at the title (`logs/gfx3-dma-title*.png|log`) — hypothesis: flat/dark shading is from the unflattened lighting constants (Phi loops), which read `flatbuf[0]` when DMA is off.
- Patches: `patches/gfx-upstream-prs.patch` (everything), `patches/gfx-re4-table-layout.patch` (our generalisation only).

### State at stop (2026-12-02 evening)

- DMA test (`direct_memory_access_enabled: true` on build-gfx3): no change in picture or errors (Phi errors come from the flatten pass, before the backend). Config restored to original (DMA off).
- Perf of build-gfx3: `kk_UpdateDescriptorSets` ~20% and `RefreshImageDescriptorTable` ~7–9% of the GPU thread; table binding needs caching.
- Started: env-gated render-target dump (`SHADPS4_RT_DUMP_DIR` + `trigger` file) to see which stage (albedo / normals / lighting) is first wrong. Agent was STOPPED mid-task at the user's request because its relaunch script (`dbgrun.sh` in the project folder, loop) kept reopening the game window while the user was closing it. Script and emulator killed.
- Left behind, UNVERIFIED: partial instrumentation in the working tree (`src/video_core/texture_cache/texture_cache.cpp|.h`, `vk_rasterizer.cpp`, maybe others), `build-gfx3-dbg/` (state unknown), `tools/rt_dump_to_png.py` (untested), empty `logs/rtdump/`. No `patches/debug-rt-dump.patch` was saved. No dump was ever captured.
- Rule going forward: do not let agents auto-launch the game in a loop; one launch per explicit user go-ahead, and tell the user before each.
- Playable build remains `build-sxlock` (old graphics). `build-gfx3` = tables bound, no visible gain, slower.

### Debug dump build ready, not yet run (2026-12-02)

- `build-gfx3-dbg/` built (never run to completion). Instrumentation patch: `patches/debug-rt-dump.patch` (env-gated by `SHADPS4_RT_DUMP_DIR`; hook `Rasterizer::OnSubmit` → `TextureCache::DebugDumpRenderTargets`; `DBG table bind` / `DBG index buffer` / `DBG table index shape` WARNING lines). Converter `tools/rt_dump_to_png.py` tested on synthetic data only (python with numpy+pillow: scratchpad `venv/bin/python`).
- Single-run procedure (needs user go-ahead; never loop): `mkdir -p logs/rtdump`; `SHADPS4_RT_DUMP_DIR=/Users/zee/Games/shadps4-re4/logs/rtdump ./run-re4.sh build-gfx3-dbg`; wait for title (~5 min) + 60 s; `touch logs/rtdump/trigger`; wait for `dump_0/index.tsv`; copy `shad_log.txt` to `logs/gfx3-dbg-title.log`; close; convert with the script.
- Findings from the partial runs: the table at guest `0xa017400000` (size `0x180000` = 32,768 × 48 B) is a GLOBAL texture table bound by 163 shaders; 29–682 records populated at first binds and they resolve to real material-like textures (BC1/BC4/BC7, 256–512 px). A later run logged ~413k "Incompatible image descriptor array element" warnings: #5503 rejects (binds null) any element whose view type / integer-ness / number conversion differs from element 0 of the table (`vk_rasterizer.cpp` PrepareTextures). In a global heterogeneous table (2D, cube, 3D, arrays) element 0 is the wrong reference; the expected type should come from the sampling site. Suspect for remaining flat shading (cubes/3D/arrays nulled), unverified.
- Waiting for the user's go-ahead to launch the game for the diagnostic run (user asked that nothing auto-starts).

### Render-target dump result (2026-12-02, `logs/rtdump/dump_0|1`, sheets `dump_*/sheet_0.png`)

- User approved agent test launches (one window at a time, no relaunch loops, user leaves the window alone).
- Fault is already in the G-buffer pass, not lighting/fog: idx 8 (1600×900 RGBA8 sRGB) flat, 6 distinct colours, R=G=0 everywhere; idx 12/13 (A2B10G10R10) one channel only; depth (idx 16) and shadow depth (idx 25) correct; HDR/bloom/final just inherit it.
- Table facts this run: one global table `0xa017400000`, stride 12/offset 4; `DBG table bind` shows only 1–37 populated records per bind, all resolved, none incompatible (the 413k "Incompatible" flood did not recur; types never captured). Earlier direct-memory diagnostic had counted ~3,821 populated records → unresolved contradiction (stale/truncated copy vs different game state).
- Index/material buffer mostly `0xa019000000` (32 MB), first dwords are small ints (2, 0xa).
- IN PROGRESS: (1) agent acef: raw dumps of table (guest vs `read_descriptor_memory` vs flat buffer) and index buffer at trigger, then forced-index experiment (`SHADPS4_DBG_TABLE_INDEX`) to see whether a known texture shows up in the G-buffer; (2) agent aa44 (static): expression trees of G-buffer shader outputs to see which input failure yields "two channels zero".
- User decision (2026-12-02): fix graphics first, then the hanging/performance.

### Root-cause candidate for flat shading: no per-vertex/barycentric support (2026-12-02 late)

- Bug found+fixed in our table generalisation: `Info::RefreshImageDescriptorTable` scratch was `vector<u32>` indexed in bytes → flat slot i got guest record 4i+1. Fixed (`vector<u8>`). After fix flat copy == guest table (162 populated, all resolved), title reached in ~1:45 (was ~4:30). All earlier gfx3 results/dumps were from the bugged build; old `build-gfx3` binary is bugged. Picture still flat after the fix (`logs/rtdump_fix/`).
- Table record layout: 12 dwords; dword0 = 0x20 (image, 144 records) or 0x10 (buffer-like, 18 records), dwords 4–11 = T#. Types: 142 Color2D (BC7/BC1/BC4/BC3), 2 Color2DArray; other runs also had Color3D/Cube → those are rejected (bound null) because the SPIR-V image type comes from element 0 (`spirv_emit_context.cpp:968-990`). Open item. Index/material buffer `0xa019000000` is GPU-modified (compute-written); guest copy not ground truth.
- KEY (static analysis, verified in code): 80/86 MRT fragment shaders interpolate attributes manually (`V_INTERP_MOV_F32` with P0/P10/P20 + barycentric I/J). KosmicKrisp has neither `VK_KHR_fragment_shader_barycentric` nor `VK_AMD_shader_explicit_vertex_parameter`, so `translate.cpp` leaves I/J undefined and `vector_interpolation.cpp` returns the flat provoking-vertex value for all three reads → UVs/tangent frames constant per triangle → flat G-buffer. RT1 of the G-buffer shaders is the RGBA8 sRGB target.
- IN PROGRESS: (a) agent acef implementing a fallback (I/J := 0; manual-interp attributes Smooth unless used as packed ints) → `build-gfx4/`, `logs/rtdump_gfx4/`, `patches/gfx-bary-fallback.patch`; (b) research agent: can Metal/MoltenVK/KosmicKrisp provide per-vertex attribute access + barycentrics, upstream status, known emulation techniques.

---
# Snapshot of HANDOFF.md moved here on 2026-12-03 (full investigation log up to build-gfx10)

Last rewritten: 2026-12-02 (late). Older detail and dead ends: `docs/history.md`.

## Where things are

- Project root `/Users/zee/Games/shadps4-re4/`: `docs/`, `logs/`, `tools/`, `patches/`, `build-*/`, launcher `run-re4.sh <build-dir>`.
- Game files `/Users/zee/Games/CUSA33388` (clean re-extraction, verified).
- Per-game config `~/Library/Application Support/shadPS4/custom_configs/CUSA33388.json` (backup `.json.bak`; pipeline cache off, DMA off, dump_shaders off).
- Emulator log `~/Library/Application Support/shadPS4/log/shad_log.txt` (overwritten each launch).
- shadPS4 source checkout (TEMP, a reboot can wipe it): `/private/tmp/claude-501/-Users-zee-Hobby-ideas/6075ff1f-cbb9-49bf-a513-8d9aa040529c/scratchpad/src/shadPS4`, branch `audio3d-async-push` on upstream `8317cf4`, build dir `build/` (Ninja, x86_64, `ENABLE_SYSTEM_VULKAN=ON`). ALL work since the tag is UNCOMMITTED there; durable copies are the files in `patches/`.
- GitHub: forks `zeescriptdev/shadPS4`, `/LibOrbisPkg`, `/ps4_cheats`. Rollback tag `re4-macos-v0.1.0` (boots to title, memory patch only). Upstream PRs open: shadps4-emu/ps4_cheats#196, maxton/LibOrbisPkg#94.

## Status

| Problem | State |
|---|---|
| Boot crash (macOS reserved address range) | Fixed: `RE4_macOS_memory_patch.xml` |
| Corrupt dump (LibOrbisPkg short read) | Fixed: `tools/pkgtool`, PR #94 |
| Loading-screen hang (Audio3d async push blocked audio thread) | Fixed, user-verified: `patches/audio3d-async-push.patch` |
| 1–2 frames/min in-game (missed wake-up in `Common::SxLock`) | Worked around by 100 µs polling: `patches/sxlock-polling-test.patch`. Real race not found |
| Flat / blue / black 3D graphics | IN PROGRESS, see below |
| Pauses while playing (synchronous shader/pipeline compile) | Diagnosed, not started (user: graphics first, then this) |

Builds: `build-sxlock` = playable, old graphics (user's current build). `build-gfx3` = BUGGED, do not use. `build-gfx3-dbg` = table fix + debug dump code. `build-gfx4` = table fix + barycentric fallback (textures sampled, still faceted). `build-gfx5`/`build-gfx6` = intermediate. `build-gfx7` = graphics fix. `build-gfx9` = crash fix. `build-gfx10` = BEST (gfx9 + persistent table set): ~16–19 fps in first gameplay scene. Dev launcher: `./play-re4.sh build-gfx10`.

## Graphics: what is known

1. Texture tables (done). Material shaders pick textures on the GPU from one global table (guest `0xa017400000`, 32,768 × 48-byte records: dword0 0x20 image / 0x10 buffer-like, T# at dwords 4–11, index masked `& 0x7fff`). Upstream PR #5503 handles such tables only for 32-byte records; we ported it (+ #5708) and generalised to (stride, offset). Table copy now matches guest memory and all entries resolve. `patches/gfx-upstream-prs.patch` (everything non-debug), `patches/gfx-re4-table-layout.patch`.
   - Limits: table capped at 6,144 entries (`MaxTableDescriptors`; flat-buffer offsets are u16); sampled-image pool raised to 1,048,576; image type taken from table element 0, so cube / 3D / 2D-array entries are bound null; ~6k descriptors rewritten per draw (needs caching).
2. Render-target dumps (`logs/rtdump*/dump_*/sheet_0.png`) show the G-buffer is already wrong: RGBA8 sRGB target (RT1) flat with two channels zero; depth and shadow maps correct; lighting/fog/bloom just inherit it. Unchanged by the table fix.
3. ROOT-CAUSE CANDIDATE: 80 of 86 MRT fragment shaders interpolate attributes manually (`V_INTERP_MOV_F32` P0/P10/P20 + barycentric I/J). KosmicKrisp exposes neither `VK_KHR_fragment_shader_barycentric` nor `VK_AMD_shader_explicit_vertex_parameter`, so `translate.cpp` (~L170) leaves I/J undefined and `vector_interpolation.cpp` returns the flat provoking-vertex value for every read → UVs and tangent frames constant per triangle.
4. Ruled out: DMA switch (no effect), lighting stage, RAM, game data.
5. Minor, open: 32 `Phi` counted-loop constant reads still unflattened (2 non-G-buffer shaders).

## Latest results (2026-12-02 night)

- `build-gfx4` (table fix + barycentric fallback, `patches/gfx-bary-fallback.patch`): hypothesis CONFIRMED. With I/J defined, the sRGB G-buffer target went from 15 to 23,941 distinct colours and textures are sampled (`logs/rtdump_gfx4c/window_a.png`, `dump_0/png/8.png`), but every triangle is still one flat colour: the manually interpolated attributes are PACKED (bit-field extraction: likely half-float UVs + tangent frames), so hardware Smooth interpolation cannot be used and they stay Flat. Stable, title in ~1:52. Not worth giving to the user as a fix.
- Research result: the real fix is driver-side. Emulator already has the `VK_KHR_fragment_shader_barycentric` path (`vector_interpolation.cpp`, `needs_manual_interpolation` false on KosmicKrisp). Open Mesa MR !45585 "kk: Implement VK_KHR_fragment_shader_barycentric" (Draft, 4 commits, emulates PerVertexKHR by unrolling draws to non-indexed lists, ~1.5x cost on dense meshes, adjacency unsupported) is not in the bundled mesa (pin `1c853169`, wrapper `externals/mesa-kosmickrisp`, x86_64 via `mesa-x86_64.ini`). MoltenVK is not an option (SPIRV-Cross throws on PerVertexKHR; shadPS4 needs Vulkan 1.3 + robustness2). Native Metal `vertex_value<T>` needs MSL 4 / Apple10 (reported M5+), unproven.
- User APPROVED (2026-12-02) building and testing the draft MR driver. Result so far: driver builds (x86_64) and advertises `VK_KHR_fragment_shader_barycentric`; `build-gfx5/` = gfx4 binary + patched driver; `build-gfx5-baseline/` = same binary + our own unpatched driver build (works like before). Work tree: scratchpad `kk-build/` (`wrapper` = pin, `wrapper-mr` = MR head 2cb4da721f5 + hand-port of the fork-only "sparse buffer binding" commit, without which `buffer.cpp:125 Failed to get buffer device address`). Build: `. env.sh; cmake -S . -B build-mr -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64; cmake --build build-mr`. Patches: `patches/kk-fragment-shader-barycentric-mr45585.{patch,mr-only.patch,sparse-port.patch,README.txt}`. Homebrew installed: meson, pkgconf, llvm, spirv-tools, spirv-llvm-translator.
- Pipeline failure FIXED in the driver (`patches/kk-fragment-shader-barycentric-mr45585.fixes.patch`): MR bug, VS per-vertex outputs kept 4 components while the FS inputs were shrunk to 3 by DCE (`kk_nir_lower_per_vertex.c`); now trimmed to what the FS reads. Not yet reported upstream.
- RESULT `build-gfx5` (gfx4 binary + patched driver): boots, no asserts, real texture detail and smooth surfaces in the first gameplay scene (`logs/gfx5-cutscene-a.png`). Still wrong: player body solid black, large ground areas untextured, blocky shadow edges, colour fringes; ~632k "Incompatible image descriptor array element" warnings. First load slow (3–6 min, cold Metal cache, triplicated vertex shaders); steady state GPU thread ~80% in `Rasterizer::BindResources` (6k-entry descriptor arrays per draw).
- `build-gfx6` (per-site image type for table lookups: Cube if fed by `CubeFace*`, 2DArray if `is_array`, else first valid element; `patches/gfx-table-site-type.patch`; "Incompatible" warning now once per resource): works, no regressions, but did NOT fix the flat ground. Title sRGB G-buffer (`logs/rtdump_gfx6b/dump_0/png/12.png`): rocks + canopy textured; trunks a smooth green/cyan gradient, ground a smooth yellow gradient, some regions black → specific material shaders still wrong. Black player body in gameplay untested.
- Shader-ID debug run (`SHADPS4_DBG_SHADER_ID=1`, `build-gfx6-dbg/`, map in `logs/rtdump_id/shader_map.tsv`, id image `logs/rtdump_id/dump_0/png/12.png`): BAD fragment shaders (smooth gradient / black RT1, constant normal target) = `0x97ecbd46` trunks 40%, `0x0dee306a` lit ground 20%, `0x3e0b3e8a` shadowed ground 14%, `0xbacf3692` moss. GOOD = `0x49b5cbf9`, `0x1f744c1d`, `0x7a6d0776` (foliage), `0x441459f5` (rocks). GOOD and BAD share vertex shaders (0x79c48729/0xa8bec80f; 0x3da0c27c) and look identical at the table level (144 resolved) → the fault is inside the BAD fragment shaders.
- Static differential (done): NO opcode/structure is unique to the BAD shaders; same table idiom (index = `RCB[((RL & 0xFFFFFFF1)+K)>>2 + k]` on index/material buffer `0xa019000000`, 32 MB, waterfall `ReadLane`), same barycentric setup. BAD only have more samples / deeper slots; `0x0dee306a`+`0xbacf3692` also have `DiscardCond` (possible black pixels). Note: 3-RT shaders (0x97ecbd46, 0x3e0b3e8a) appear to write an albedo blend to RT0 and an octahedral normal to RT1, unlike the 4-RT layout (RT1 = albedo) — roles per physical target not yet confirmed. Leading hypothesis: for BAD draws the index reads 0 (element 0 = 1×1 texture). The CPU copy of the index buffer is non-zero only in its first ~5.4 KB and the range is GPU-modified, so the real data is in the buffer cache's GPU copy.
- Index diagnostic (`SHADPS4_DBG_INDEX_COLOR=1`, `logs/rtdump_idx*/`): ~68% of table lookups read index 0, none out of range; also true for shaders that look textured (they have several lookups). Index buffer `0xa019000000`: CPU copy has data only in slot 0 (first ~5.3 KB); GPU copy has ~5 KB in each of four 4 MB-spaced slots (0x0, 0x400000, 0x800000, 0xC00000), present before the first table draws. So data is NOT missing on the GPU side; either the record really is 0 or it is read at the wrong place. Only compute `0xf2218e57` binds the range writable (0x90 bytes at slot 2); no DMA/copy into it logged. `BufferCache::ReadMemory` readback rewrites guest memory and clears the GPU-modified flag (take CPU copies first).
- ROOT CAUSE of the remaining flat materials (verified by per-pixel readout, `logs/rtdump_off2/`, `logs/rtdump_val/`): index reads go to the right dword offset, slot 0 (first 4 MB) reads return the right value, but EVERY read at or beyond the 4 MB mark of the 32 MB index buffer returns 0 while the GPU copy holds valid indices there (buffer = 8 slots × 4 MB, ~5 KB used at the start of each; CPU copy is all zero). Even "good" shaders are affected (0x7a6d0776 reads only zeros). Mechanism (code-verified, runtime log pending): `Rasterizer::MappedSize` (`vk_rasterizer.cpp` ~1699) clamps a bound buffer to the end of the single mapped interval containing its base; the game maps only an island at the start of each slot, so `BindBuffers` (~1111) binds just the first island and robust access returns 0 for the rest.
- FIXED in `build-gfx7` (`patches/gfx-sparse-buffer-bind.patch`): `Rasterizer::MappedExtent` (distance to the end of the LAST mapped interval in the V# range) is used for read-only descriptor buffers in `BindBuffers`; written buffers and vertex/index buffers keep the old clamp; `RegisterMemory` now also invalidates the buffer cache for newly mapped blocks. Runtime log confirmed the clamp (bound 0x10000 of 0x2000000; extent 0x1c10000). Index reads are non-zero in all slots; title scene now renders as a detailed textured forest (`logs/rtdump_gfx7/window_a.png`, G-buffer `dump_0/png/12.png`). No asserts; title in ~3:20; GPU-thread profile unchanged (`logs/sample-gfx7.txt`).
- NOT YET CHECKED: gameplay (player body was black in gfx5), cube/3D table sites, written-buffer and vertex/index clamps on sparse ranges, remaining small black blob at far centre, 32 `Phi` constant reads.
- `build-gfx7` = BEST BUILD (emulator: Audio3d fix + SxLock polling + #5503/#5708 + table layout + site type + sparse bind + bary fallback + env-gated debug code; driver: KosmicKrisp MR !45585 + sparse port + fix).
- USER TEST of gfx7 (2026-12-02 21:43): "way much improved": title correct, gameplay character + scenery textured. Still wrong in gameplay: water/ground surface flat grey-blue, bright yellow blobs on some ground objects, smeary motion blur. Very slow: screen recording has 68 distinct frames in 18.9 s (~3.6 fps). Rendering IS on the GPU (Metal via KosmicKrisp); the bottleneck is the single CPU-side GPU command thread (under Rosetta), ~77% of it in our 6,145-entry table handling per draw.
- PERF STEP 1 DONE, `build-gfx8` (`patches/gfx-table-cache.patch`): shared packed table (`PipelineCache::AcquirePackedTable`, refreshed once per submit, generation-tracked) + per-draw writes limited to the populated prefix plus the null slot (`ImageResource::ActiveBindings`; shader checks the T# type nibble and redirects invalid entries to the null slot; layouts/shaders unchanged). Title: 17–19 → 39–47 flips/s, same picture (`logs/rtdump_gfx8/`, `logs/perf8/`). Not done: resolved-image cache (B); partially-bound flag not enabled (unwritten elements never accessed, but invalid under validation). Remaining GPU-thread costs at the title: `BindBuffers` ~26% (32 MB index buffer via `ObtainBuffer`/`SynchronizeMemory` per draw), `PrepareTextures` ~16–18%, `DescriptorHeap::Commit` ~11%, `BindTextures` ~6%. Debug envs: `SHADPS4_DBG_FPS=1` (per-second `DBG fps` log line), `SHADPS4_DBG_NO_TABLE_CACHE=1` (old cost model).
- USER TEST of gfx8 (22:13): title/menu 50–60 flips/s; first gameplay scene 0–3 flips/s (GPU thread ~87% in first-time pipeline compiles, `logs/sample-gfx8-play.txt`), then CRASH after ~88 s inside the driver during `vk_common_CreateGraphicsPipelines` → `kk_lower_nir` (access violation, read 0x71; `~/Library/Logs/DiagnosticReports/shadps4-2026-12-02-221355.ips`, log `logs/gfx8-user-play.log`). Crash is in KosmicKrisp `lookup_ycbcr_conversion` (kk_shader.c:277-301, callback of `nir_vk_lower_ycbcr_tex`, only reached for a constant-index or non-array texture deref): reads `set_layout->binding[binding].immutable_samplers[...]` unchecked and gets a garbage sampler pointer → the shader's (set, binding) is probably outside the pipeline's set layout (emulator layout/SPIR-V mismatch) or a driver bug. `build-gfx7` ALSO crashed there (22:19, session `logs/sessions/20261202-221814-build-gfx7/`), so it is not gfx8-specific and is intermittent. No build is currently crash-free in gameplay. Debug driver (asserts on): `driver-dbg/`; proposed bounds-check: scratchpad `kk-build/lookup-ycbcr-bounds.proposed.patch` (not applied).
- CRASH FIXED in `build-gfx9` (`patches/gfx-permutation-layout-fix.patch`): emulator bug from our site-type change. `PatchImageSharp` reset a table site's expected image type when the table had no element of that type at compile time, so a later permutation (table now containing cube entries) produced a different image-resource list than the program's first compile, whose `Info` is what the pipeline layout is built from → SPIR-V bindings outside the layout → driver read out of range. Verified: debug driver (asserts on) 8 min in gameplay, release driver 8:49, no abort. Debug aids added: `SHADPS4_DBG_AUTOPRESS=cross,cross,triangle:1500` (unattended input; `options` pauses cutscenes), `<dump dir>/last_pipeline/` capture, `DBG permutation resource mismatch` log.
- Open from that work: `spirv-val` reports `conflicting input location assignment at location 0` on fragment modules (probably the PerVertex `fs_in_attr*_p` inputs); not investigated.
- PERF STEP 2 DONE, `build-gfx10` (`patches/gfx-table-persistent-set.patch`): table image arrays live in their own descriptor set (set 1+, binding 0, one per table array), built by `Rasterizer::AcquireTableSet` and re-resolved only when the table generation, frame counter, `TextureCache::Epoch()` or an image's `table_epoch` changes; bound per draw with `bindDescriptorSets`. Gameplay: 1–3 → 16–19 presents/s (~22–25k draws/s), 23–30 on the debug-driver run; rendering correct (`logs/autoplay11/g10_gameplay_end.png`); no asserts with the debug driver. Remaining GPU-thread cost in gameplay: `BindResources` ~57–63% (mostly `BindBuffers`, unprofiled), `PrepareTextures` ~20%. Known gap: table images are not marked in-use per draw (feedback-loop detection skipped for table images that are also render targets). No clean warm-cache title number. Patch files `gfx-upstream-prs.patch` and `debug-rt-dump.patch` now both hold the full tree state (overlapping, debug mixed in) → need re-splitting before any commit/PR.
- NEXT: user test of gfx10 via `./play-re4.sh build-gfx10`; then `BindBuffers` profiling, async pipeline compiles (`docs/perf-plan.md` B), remaining graphics defects. No background agents running.

## Next steps

1. User tests `build-gfx7` in gameplay; fix whatever is still wrong there (RT dump + shader-id + index readout tools exist in the debug patch).
2. Cache descriptor-table writes (BindResources cost); report the MR bug + fix upstream (Mesa !45585) with user permission.
3. Table follow-ups: cache descriptor writes, per-site image type, cap above 6,144.
4. Performance: compile stalls are ~80–90% of the GPU thread (`newLibraryWithSource`). Options: find why Metal's own cache (`$(getconf DARWIN_USER_CACHE_DIR)/com.shadps4-emu.shadps4/com.apple.metal/`) misses; background/parallel `WarmUp`; async graphics pipelines.
5. With user permission per action: commit to `zeescriptdev/shadPS4`, tag a new rollback point, consider upstream PRs (Audio3d fix, table layout, barycentric fallback). Find the real SxLock race.

## How to test (rules agreed with the user)

- User approved agent test launches: ONE window at a time, NO relaunch loops/scripts, check `pgrep -f "shadps4 -p"` first, read log + exit code before any retry, kill only what you launched. Tell the user a window will open.
- Title is reached unattended in ~2 min; gameplay needs the user.
- Never use lldb (wedges Rosetta; needed a reboot). Use `sample <pid> 3 -file out.txt`; symbolize with `nm -n <build>/shadps4 | c++filt` (image base `0x700000000000`; guest frames = eboot VA + `0x400000`).
- Window-only screenshot: `screencapture -x -l <CGWindowID>`.
- RT dump: `SHADPS4_RT_DUMP_DIR=<dir> ./run-re4.sh <debug build>`, then `touch <dir>/trigger`; convert with `<scratchpad>/venv/bin/python -I tools/rt_dump_to_png.py <dir>/dump_0`. Debug code: `patches/debug-rt-dump.patch` (also `SHADPS4_DBG_TABLE_INDEX=<n>` forced-index, never run).
- Custom builds need `VK_DRIVER_FILES`/`DYLD_LIBRARY_PATH` (set by `run-re4.sh`).

## Standing limits

- macOS build is x86_64 under Rosetta 2: caps raw speed.
- Firmware modules and system fonts are not present (must come from the user's own PS4). DLC not set up.
- Upstream has no RE Engine remake in-game on any OS (compat issue #2596 `status-nothing`); this is new emulator work.
- User decision (2026-12-02 22:25): Opus may be used for this project when judged necessary (no per-task approval needed). Policy applied: Sonnet stays the default; escalate to Opus only for root-cause work where Sonnet failed once (candidates: the SxLock missed wake-up race, the driver crash if the current attempt stalls).
- User priorities (2026-12-02 22:35): 1) crash, 2) speed ("super fast"), 3) remaining wrong graphics, 4) higher graphics quality (candidates: `neo_mode` = PS4 Pro rendering, larger output/window size; game renders 1600×900 internally in base mode, FSR+RCAS already on). Performance plan (steady per-draw table cost first, then async pipeline compiles + persistence) is in `docs/perf-plan.md`.

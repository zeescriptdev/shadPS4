# Troubleshooting (symptom → cause → fix)

- "Game ID or file path not found" → folder missing or files nested in `uroot/`.
- Custom shadPS4 builds with `ENABLE_SYSTEM_VULKAN=ON` crash at "Creating vulkan instance" unless `VK_DRIVER_FILES` points at the KosmicKrisp ICD json.
- Don't use lldb on Rosetta processes here: it hangs, and killing its debugserver wedged Rosetta (all x86 apps hang in `UN`) until reboot.
- PkgTool built for .NET 6+ without the PFSC fix silently corrupts extracted files.
- Loading screen never finishes, audio plays, ~240% CPU → shadPS4 `sceAudio3dPortPush` blocks in async mode, starving Wwise's bank loader → use the `build-audio3d` build (see HANDOFF Fix 3).
- Patch "applied" in the log but nothing changes → patch `Address` must be absolute guest address (eboot VA + 0x400000).
- Log file grows by MBs per minute and slows the game → HLE stubs log at Error level every frame → per-class filter in `custom_configs/CUSA33388.json`.
- Need to see what a hung emulator is doing → `sample <pid> 3 -file out.txt` works on Rosetta processes; guest frames show as `_SYSTEM_MANAGED [addr]`, eboot VA = addr − 0x400000.
- Window opens but nothing happens for a minute or more at startup, CPU near 0% → `pipeline_cache_enabled: true` makes `Vulkan::PipelineCache::WarmUp` recompile every cached pipeline on the main thread before the game starts (slow through KosmicKrisp) → set `pipeline_cache_enabled: false` in `custom_configs/CUSA33388.json` (cost: shader stutter in-game).

## Pauses / slow stretches when new scenes or effects appear

- Symptom: game runs, then hitches or crawls for a moment, mostly in new areas, menus or cutscenes.
- Cause (sampled 2026-12-02, `logs/sample-gameplay.txt`): `shadPS4:GpuCommandProcessor` spends ~90% of its time in `PipelineCache::GetGraphicsPipeline/GetComputePipeline → kk_compile_shaders → Metal newLibraryWithSource`, i.e. synchronous shader/pipeline compilation the first time each shader is used.
- Fix: none yet. It eases on repeat visits because Metal caches compiled shaders on disk. `pipeline_cache_enabled` moves the cost to a long start-up warm-up instead. `dump_shaders: true` makes it worse; keep it off outside diagnostic runs.

## A status-check shell command hangs forever

- Symptom: a Bash tool call that lists a directory never returns and shows as "Running · shell" for an hour.
- Cause: `ls` is aliased to `eza --icons …` in the user's zsh profile, and `eza` hung (0% CPU) in a log directory during a heavy dump.
- Fix: use `/bin/ls` in tool commands; kill the stuck `eza` and its parent shell.

## KosmicKrisp build: dylib links `@rpath/libz.1.dylib` and fails to load
- Symptom: `otool -L libvulkan_kosmickrisp.dylib` shows `@rpath/libz.1.dylib`; meson log says `zlib.h could not be found` and builds a zlib subproject.
- Cause: `/opt/homebrew/opt/llvm/bin` was on PATH, so brew clang (no SDK sysroot) was used instead of Apple clang.
- Fix: keep llvm/bin off PATH (the wrapper finds llvm-config itself), delete the build dir and rebuild; expect `/usr/lib/libz.1.dylib`.

## KosmicKrisp build: rebuilt driver but the old dylib is still in `outputs/`
- Symptom: `cmake --build` says up to date after editing mesa sources; `build/outputs/libvulkan_kosmickrisp.dylib` timestamp is old.
- Cause: the wrapper's ExternalProject stamp is already complete, so the copy step never reruns.
- Fix: `meson compile -C build/externals/mesa/build-target vulkan_kosmickrisp kosmickrisp_mesa_icd` (with MACOSX_DEPLOYMENT_TARGET=26.0 and the build-tools clc dirs on PATH), then copy `build/externals/mesa/build-target/src/kosmickrisp/vulkan/libvulkan_kosmickrisp.dylib` over the output and the build dir.

## Pad in "Pro Controller" mode: reconnect storm, crash, no input
- Symptom: crash `ASSERT(g != nullptr)` in `GameControllers::GetGamepadIndexFromJoystickId` (`src/input/controller.cpp:363`), pad on player 2, no input.
- Cause: the pad (0x057e:0x2009, "Pro Controller") re-attaches about twice a second while the emulator runs (54 attaches in 32 s, 458 in about 3 min on 2026-12-03). Why it stays in that mode is not known.
- Fix: `tools/pad-status.sh` (exit 2 = "Pro Controller"); replug or switch the pad until it shows "Cosmic Byte Ares Wired Controller" (Xbox 360, 0x045e:0x028e). `play-re4.sh` and `run-re4.sh` refuse or warn in that mode.

## A build "feels slow" while the pad storm is on
- Cause: the reconnect storm, not the build; the three `build-gfx12` runs of 2026-12-03 overlapped it.
- Fix: re-measure with `tools/measure.py` with 0 pad attaches (`pad_attaches` column).

## tools/measure.py skips a run
- Cause: pad in "Pro Controller" mode (`skipped-pad-in-pro-mode`) or another process above 150% CPU (`skipped-machine-busy`).
- Fix: fix the pad mode or wait for the load to drop (`MEASURE_LOAD_LIMIT`, `MEASURE_LOAD_WAIT`), rerun.

## No test window opens
- Cause: `logs/.game-hold` exists; it is deliberate (the user is on a call). `agent-run.sh` prints "HOLD: ...".
- Fix: ask the user before removing it.

## Source scratchpad gone after a reboot
- Cause: the source lives in `/private/tmp/claude-501/.../scratchpad/`, a temp folder.
- Fix: clone the emulator from `git/shadPS4.git`; take the driver from `git/mesa-kk-re4.bundle` on Mesa MR !45585 head `2cb4da721f5`.

## OmniRoute worker call fails
- Measured 2026-12-03 23:12 with curl to `/v1/responses`: `cinf/*` gave HTTP 402 "Insufficient wallet balance", then 429 `model_cooldown`; `cx/*` and `codex/*` gave 429 `model_cooldown` (reset about 24 min); `cxa/*` gave 503 "Codex app-server transport is not configured"; `gemini/gemini-3.1-pro` gave 400 not in live catalog.
- Cause of the empty wallet and cooldown: unknown.
- Fix: use Claude agents (Haiku mechanical, Sonnet implementation) until a route answers; retest with one "Reply OK" call. Codex CLI overrides that reached OmniRoute: `-m <model> -c model_provider='"omni"' -c model_providers.omni.base_url=... -c model_providers.omni.env_key='"OMNIROUTE_API_KEY"' -c model_providers.omni.wire_api='"responses"' --skip-git-repo-check`.

## Left stick dead, buttons work (pad in "Pro Controller" mode, 2026-12-04)
- Symptom: buttons work, the left stick does nothing; `SHADPS4_DBG_PAD=1` on `build-gfx15` shows `DBG_PAD button` lines and no `DBG_PAD axis-event` line.
- Cause: in "Pro Controller" mode (0x057e:0x2009) SDL gets no stick events for this pad through the macOS controller backend. `SDL_JOYSTICK_MFI=0` gives thousands of phantom button events; SDL's Switch driver (`SDL_JOYSTICK_HIDAPI_SWITCH=1`) never opens the pad and re-registers it in a loop (slow game). Why the pad stays in that mode is not known.
- Fix: get the pad into Xbox 360 mode: unplug, replug without holding a button, wait a minute, `tools/pad-status.sh` must show "Cosmic Byte Ares Wired Controller". No software workaround found.

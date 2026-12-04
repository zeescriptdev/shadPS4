# RE4 Remake (CUSA33388) on shadPS4 / macOS — handoff

Rewritten 2026-12-03 23:12, updated 23:16. Approved plan: `/Users/zee/.claude/plans/rippling-conjuring-nautilus.md`. Investigation log and dead ends: `docs/history.md`. Performance plan: `docs/perf-plan.md`. Commands and debug switches: `docs/README.md`. Recurring problems: `docs/troubleshooting.md`.

## Goal and priorities
Run the game on this Mac (Apple M5 Max, 64 GB) with correct graphics, good speed, no crashes. Order: crash-free → speed → remaining graphics defects → higher quality.

## Where things are
- Project root `/Users/zee/Games/shadps4-re4/`: `docs/`, `logs/`, `tools/`, `patches/`, `config/`, `git/`, `build-*/`, launchers `play-re4.sh [--record|-r] [--force-pad] [build]` (default = `stable` symlink) and `run-re4.sh <build>`.
- Game files `/Users/zee/Games/CUSA33388`. Per-game settings `~/Library/Application Support/shadPS4/custom_configs/CUSA33388.json`, overwritten before each launch by `tools/apply-config.sh <build>` from `config/<build>.json` (else `config/default.json`). `config/build-gfx11.json` has `pipeline_cache_enabled` false; gfx12 snapshots have it true.
- Stable build: `stable` symlink → `build-gfx11`, recorded in `STABLE_BUILD.txt`; change with `tools/set-stable.sh <build>`. Promote only after Step 5 checks AND the user has played the build.
- Source (TEMP folder, a reboot can wipe it): `/private/tmp/claude-501/-Users-zee-Hobby-ideas/6075ff1f-cbb9-49bf-a513-8d9aa040529c/scratchpad/`
  - `src/shadPS4`, branch `re4-macos-work`: `cb35f641` gfx11 state (tags `re4-gfx11`, `stable-20261203-build-gfx11`) → `068be166` frame time → `ba5f6a52` pipelines → `4deec4cd` colour fix (tag `re4-gfx12`) → `c5c8df97` pad fix. Branch `re4-gfx11c` = `re4-gfx11` + `45cf9877`, build dir `build-gfx11c` (configure: `-G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_OSX_ARCHITECTURES=x86_64 -DCMAKE_OSX_DEPLOYMENT_TARGET=26.0 -DENABLE_SYSTEM_VULKAN=ON`). Build dir `build/`.
  - `src/shadPS4-gfx` (clone, build dir `build-gfx`, configure needs `-DENABLE_SYSTEM_VULKAN=ON`).
  - `kk-build/wrapper-mr/externals/mesa`, branch `kk-re4-work`: `bab26a9d5d6` (tags `kk-gfx11`, `stable-20261203-build-gfx11`) → `a8dba7b18e4` (tag `kk-gfx12`). Build: `. env.sh; cmake --build build-mr` in `kk-build/`.
  - `safety/` (copies of all three trees), `snap/*-orig/` (pre-edit originals).
- Durable copies: `git/shadPS4.git` (bare mirror with the branch and tags), `git/mesa-kk-re4.bundle` (driver commits on top of Mesa MR !45585 head `2cb4da721f5`), `patches/*.patch`. If the scratchpad is gone, clone from `git/shadPS4.git`.
- GitHub forks `zeescriptdev/shadPS4`, `/LibOrbisPkg`, `/ps4_cheats`; tag `re4-macos-v0.1.0`. Nothing newer is pushed.

## Builds
- `build-gfx11`: stable, last build the user played without a crash.
- `build-gfx12`: gfx11 + four change sets merged (frame time, driver draw-count fix, colour fix, async pipelines). NOT verified; do not call it ready.
- Single-change builds for bisecting: `build-gfx12-cpu` (frame time), `build-gfx12-drv` (gfx11 binary + new driver), `build-gfx12-gfx2` (colour fix), `build-gfx12-pipe` (async pipelines). `build-gfx12-gfx`, `-stats`, `-drvdbg` are diagnostics.
- What each change set does: see `docs/history.md` and the patch files `gfx12-cpu.patch`, `kk-per-vertex-perf.patch`, `gfx12-gfx.patch`, `gfx12-pipe.patch`.

## Tools
- `tools/agent-run.sh <build> [max_s] [tag]`: the only allowed way for agents to launch the game. One game slot (`logs/.game-lock`), first-come queue, per-build settings, kill at timeout, early stop when `<run-dir>/.stop` exists, output in `logs/agent-runs/<stamp>-<tag>/`.
- HOLD switch: while `logs/.game-hold` exists no test window opens. The user works on this Mac during client calls; ask before removing the hold.
- `tools/measure.py <out-dir> <label> <build> [VAR=VAL…]`: one managed run (30 s title + 60 s gameplay, cap 240 s), two screenshots, one row in `<out-dir>/table.tsv`. Skips if the pad is in "Pro Controller" mode or another process uses more than 150% CPU.
- `tools/pad-status.sh [minutes]`: pad identity and attach events from the system log (exit 2 = "Pro Controller" mode).
- `tools/watch.sh`: one-screen status of game, builds, workers, slot, last run. Machine monitor: `http://127.0.0.1:9199/` (SSE at `/stream`).

## Gamepad: what is proven
- The pad is a "Cosmic Byte Ares Wired Controller". It attaches first as Nintendo "Pro Controller" (0x057e:0x2009) and normally settles as Xbox 360 (0x045e:0x028e). At 21:13 on 2026-12-03 it stayed "Pro Controller". Source: macOS log, `gamecontrollerd` "is a supported game controller".
- In "Pro Controller" mode it re-attached about twice a second while the emulator ran (54 attaches 21:49:26–21:49:58, 458 at 21:57–22:00:50). That produced the crash `ASSERT(g != nullptr)` in `GameControllers::GetGamepadIndexFromJoystickId` (`src/input/controller.cpp:363`) and the pad landing on player 2.
- All three of the user's `build-gfx12` launches overlapped that storm, so their slowness says nothing about gfx12.
- Since 22:00:50 the pad is in Xbox 360 mode with no attach events.
- NOT known: why the pad stayed in "Pro Controller" mode; why it re-attaches in that mode (inference: SDL's Switch driver; not confirmed); why it gave no input in the last `build-gfx11` run (ended 22:12) although it was in Xbox 360 mode on player 1.

## Plan status (2026-12-03 23:12)
- Step 1 (git, settings, stable): done. Project repo initialised 2026-12-03 (branch `main`, identity `zeescriptdev`, first commit tagged `stable-20261203-build-gfx11`); `BUILDS.md` written (checksums measured; commit of each bisect build not checked against its binary).
- Step 2 (gamepad): 2b launch guard done. 2c built, not launched: `build-gfx11c` = `re4-gfx11` + commit `45cf9877` (tag `re4-gfx11c`, patch `patches/gfx11c-pad.patch`). Three files, not one, because the lookup returns `u8` 255 for an unknown pad and callers indexed with it: `src/input/controller.cpp` (ASSERT → warning "unknown gamepad, ignored", `SHADPS4_DBG_PAD=1` device/disconnect log), `src/sdl_window.cpp` (touchpad callers skip when not < 5, button debug log), `src/input/input_handler.cpp` (button/axis events from an unknown pad are dropped). Diff reviewed; runtime not checked. The same commit is cherry-picked onto `re4-macos-work` as `c5c8df97` (`build-gfx13` = gfx12 + pad fix, built 23:35 in `build/`, log `src/build-gfx13.log`, never launched, not measured, no tag yet). Mirror `git/shadPS4.git` NOT updated: `git push local refs/heads/re4-macos-work refs/heads/re4-gfx11c refs/tags/re4-gfx11c` was denied by the permission system at 23:33 (the user must allow it or run it); until then commits `45cf9877` and `c5c8df97` exist only in the temp scratchpad and as `patches/gfx11c-pad.patch`. Possible issue, not measured: one warning line per event from an unknown pad could flood the log during a reconnect storm. NOT done: no-pad launch check, 2a, 2d, 2e.
- Step 3 (is gfx12 slow?): done 23:24. `build-gfx12` is faster, not slower: gameplay median 34.0 and 34.5 fps against 23.0 and 25.0 for `build-gfx11`, 0 s below 5 fps against 2 and 1, title 60 fps for both, 0 pad attaches, 0 crash reports (table in `BUILDS.md`). Limits: the measured "gameplay" scene is the attaché-case screen opened by the autopress, not free movement; `gfx12-run2` ended with status `timeout` (reason not checked); gfx12 screenshot shows a thin dark line across the case that gfx11 does not. `logs/.game-hold` is ON again since 23:24.
- Step 4 (bisect): skipped, gfx12 is not slower. Step 5 (ready checks) not started. Project tag `re4-gfx12` marks the measurement.

- Measurement scene (23:40): `tools/measure.py` changed, syntax-checked only, NOT run (hold on): new default `SHADPS4_DBG_AUTOPRESS=cross,cross,triangle,circle,cross,cross,cross,cross,cross,cross:2000`, new last table column `autopress`, old-header tables get a reduced row plus one warning. The edit went into project commit `9045c29` by `git add -A` before it was verified. Autopress grammar (`src/core/libraries/pad/pad.cpp:372-440`): `name,...[:period_ms]`, buttons only (cross, circle, triangle, square, options, up, down, left, right, l1, r1, l2, r2), starts 20 s after first pad use, one 100 ms press per period, round-robin forever; no sticks, no one-shot. Extended in commit `af4737f0` on `re4-macos-work` (patch `patches/gfx14-autopress.patch`, `build-gfx14` = gfx13 + this, built 23:47, never launched): `intro|loop[:period_ms]`, token `part[&part…][*ms]`, parts = the 13 buttons, `wait`, `lx+ lx- ly+ ly- rx+ rx- ry+ ry-` (+ = 255, - = 0; inference from `input_handler.cpp:880`, not tested in game: `ly-` is forward); default hold 100 ms buttons, 1000 ms sticks/wait; a step's slot is `max(period, hold)`; `SHADPS4_DBG_AUTOPRESS_DELAY_MS` overrides the 20 s start delay. Checked only in a standalone harness (`src/autopress-test/`: old vs new identical on 8 button-only strings, 960000 samples). `tools/measure.py` default is still the buttons-only string; switch it to a walking script once `build-gfx14` has been seen to walk.

## 2026-12-04 findings (hold removed by the user 11:21)
- Pad storm cause found and fixed in the launchers. With the pad in "Pro Controller" mode and SDL's Switch driver on, `build-gfx14` logged 874 pad device lines in 135 s (phantom "Nintendo Switch Pro Controller", zero GUID, slot -1, joystick ids to 303) and ran at 5–18 fps; with `SDL_JOYSTICK_HIDAPI_SWITCH=0` 2 lines, title 60 fps, gameplay 23–37 fps, 20 button events on slot 0 (who pressed: not checked). macOS logged 0 attach events both times: the storm is inside SDL. `play-re4.sh`, `run-re4.sh`, `tools/agent-run.sh` now export `SDL_JOYSTICK_HIDAPI_SWITCH=0` by default; the play guard and the `measure.py` skip only apply when it is set to something else. Table in `BUILDS.md`.
- No crash in any pad-fix build run under the storm (gfx13 115 s, gfx14 135 s). The "unknown gamepad, ignored" line never appeared (0 hits), so the old ASSERT path was not exercised in these runs.
- `SHADPS4_DBG_PAD` lines are `LOG_INFO`; the settings filter was `*:warning`, so `config/build-gfx11c.json`, `build-gfx13.json`, `build-gfx14.json` now add `Input:info` (gfx14 also `Lib.Pad:info`).
- Real-gameplay measurement works: `tools/measure.py` default autopress is now `cross,cross,ly-*3000,rx+*700:1500` (older builds ignore the stick tokens and stand still in the world). `logs/scene-20261204/gfx14-walk1`: first frame 27 s, title 60.0, gameplay median 31.5 fps, min 0, 4 s below 5 fps, longest gap 4 s, GPU 54%/50%; screenshot shows Leon on the forest path, no menu, no obvious defect in that frame.
- A run with Blender active (300% + 179% CPU) gave 5–10 fps: speed numbers only count when the load line is clean.
- Emulator tags `re4-gfx13` (c5c8df97), `re4-gfx14` (af4737f0). Mirror still not updated (push denied).

## Profile of build-gfx14 in real gameplay (2026-12-04 11:33, `logs/scene-20261204/profile14-steady.txt`, `-steady2.txt`; 227 and 67 samples, coarse)
- The GPU command thread is the bottleneck (97% running in steady2); game threads and present thread mostly idle.
- GPU thread shares: `Rasterizer::DrawIndirect` 64–78%; `BindResources` 23–27% (`ObtainBuffer` 14–21%); driver `kk_draw_impl` 19–31%; `HashBackingMemory` (XXH3, via `TextureCache::MarkAsMaybeGpuDirty`, `texture_cache.cpp:38`, `:388-425`) 10–15%; `DispatchDirect` 17–25%; `GetGraphicsPipeline` 4% (no compile stall seen).
- Stall candidate (inference, one sample overlaps one stall): the present thread holds `submit_mutex` (`vk_scheduler.cpp:14`, `:194`) while `vkQueueSubmit` sits in `kk_device_make_resources_resident` → `IOGPUResourceSetPurgeable` (34% of that thread), and the GPU thread waits on the same mutex (33%). The run had 4 stalls of 0–6 s. A stall sample was not caught.
- Ranked candidates (gains are estimates): 1. residency/submit-lock stall; 2. incremental or lazy GPU-dirty hash; 3. per-draw bind and dispatch batching.
- Left stick dead in "Pro Controller" mode (user reports 11:37, 11:43; buttons work): measured with `build-gfx15` and `SHADPS4_DBG_PAD=1`. (1) Default launcher settings (Switch driver off, macOS controller backend): user session `logs/sessions/20261204-114219-build-gfx15` has 10 button events and 0 `axis-event` lines for any axis, although the SDL mapping has `leftx:a0,lefty:a1~,rightx:a2,righty:a3~`: SDL emits no stick events, so the loss is before our code. (2) `SDL_JOYSTICK_MFI=0` (IOKit backend, `logs/agent-runs/*padiokit15`): about 11000 phantom button events in 45 s with nobody pressing: unusable. (3) `SDL_JOYSTICK_HIDAPI_SWITCH=1 SDL_JOYSTICK_MFI=0` (`*padhid15`): 14 device lines with zero GUID and slot -1 in 44 s, pad never usable. Conclusion: no software setting tried makes the sticks work in this mode; the pad has to be in Xbox 360 mode (worked 2026-12-03 afternoon). Why the pad stays in Pro mode: still not known. Not tested: right stick in case (1) (the user may not have moved it).

## Per-frame cost counters, build-gfx15 real gameplay (2026-12-04 11:46, `logs/agent-runs/20261204-114641-hashcount15`, `SHADPS4_DBG_FPS=2` prints "DBG prof" lines; medians over 54 gameplay seconds at 31 flips/s)
- Draw 22.4 ms/frame (1228 draws); inside it BindResources 11.9 ms, BindBuffers 9.25 ms, ObtainBig 5.31 ms for 13295 calls/frame, DrawCall (driver) 8.36 ms, GetPipeline 1.99 ms, PrepareTextures 1.88 ms. Dispatch 6.86 ms (315/frame). MarkGpuDirty 3.44 ms (387 calls), of which HashImg 3.40 ms for 5.9 images/frame.
- Hash skip attempt (11:42): no change made. The hash is already once per image per refresh cycle (`gpu_hash` reset only in `RefreshImage`, `texture_cache.cpp:1062`); skipping when Dirty/GpuModified is not exact because several paths clear `Dirty` without resetting `gpu_hash`. Open question: why about 6 images are refreshed and re-hashed every frame.
- `HashKB` and `DlBytesKB` counters never print (calls not incremented).
- Buffer-binding attempt (11:52): no change made. `ObtainBig` 4.97 ms contains the hash (MarkGpuDirty 3.27 ms); the rest is about 1.7 ms over 13465 calls (about 125 ns per call, SyncMemory 0.67 ms), so at most about 1 ms/frame is memoizable there. BindBuffers 8.34 ms = ObtainBig 4.97 + MappedCalc 0.93 + ObtainOther 0.68 + BufAccessed 0.40 + about 1.2 unattributed. `build-gfx16` does not exist.
- In progress 12:00: Sonnet agent finds which images are refreshed and re-hashed every frame and why (3.3 ms/frame).
- Pad: replug at about 11:55 came back in Pro Controller mode; mode combination for this pad not found (manual link 404). Workaround: W/A/S/D is bound to the left stick in `input_config/default.ini`.

## Next steps
1. Profile `build-gfx14` in real gameplay (`sample`, GPU thread) and pick ONE speed change; measure against `logs/scene-20261204/gfx14-walk1`.
2. Same-scene comparison rows for `build-gfx11` and `build-gfx12` with the new default script.
3. Stalls: 4 s below 5 fps while walking (pipeline compiles? not measured).
4. User: step 2d on `build-gfx14` or `build-gfx11c` (press buttons, confirm input); mirror push; play test.
5. Step 5 checks, then stable promotion; Haiku play session once smooth.

## Who does the work (user's rules)
- Fable plans, writes briefs, reviews diffs and results; no feature code, except something crucial.
- Workers: non-Claude models through OmniRoute (`http://127.0.0.1:20128/v1`, OpenAI-compatible) driven by Codex CLI (`/Users/zee/.local/bin/codex exec`, model and endpoint given on the command line only). If OmniRoute becomes the bottleneck: Claude agents by the usual routing (Haiku mechanical, Sonnet implementation, Opus only for very complex work).
- OmniRoute key: in `.env` in the project root (mode 600, git-ignored), variables `OMNIROUTE_API_KEY`, `OMNIROUTE_BASE_URL`. Load with `. ./.env`; never print it or put it in a log, doc, report or commit. Model list checked 23:00: 992 models; non-Claude candidates include `cinf/gpt-5.5`, `cinf/gpt-5.6-sol`, `cinf/glm-5.2`, `cinf/kimi-k3`, `cinf/deepseek-v4-pro`, `cinf/gemini-3.1-pro`, groups `cx/`, `codex/`. Pilot 2026-12-03 23:12: no non-Claude route answered (`cinf/*` 402 insufficient wallet balance then 429 cooldown; `cx/*`, `codex/*` 429 cooldown about 24 min; `cxa/*` 503 not configured; `gemini/gemini-3.1-pro` 400). Working Codex overrides and details: `docs/troubleshooting.md`. Until a route answers, workers are Claude agents (Sonnet).
- Do not change OmniRoute, Codex or Claude settings. Workers may not commit, push, work outside the project and scratch folders, or launch the game other than through `tools/agent-run.sh`; review each worker's change from `git diff`.
- Every brief says: be quick, and do not hallucinate. Check running work every 5 minutes from real state (`tools/watch.sh`); no log growth for 10 minutes → stop it, then fix or report. Every command has a timeout. Game tests short and scripted; no video; worker reports at most 40 lines in a file.

## Rules agreed with the user
- Nothing is called ready before it is verified by a real run. One change at a time.
- Local commits only as listed in the plan: one-line message, identity `zeescriptdev`, no `Co-Authored-By`, no attribution footer. No push to GitHub and no upstream PR without a separate go-ahead.
- User instructions 2026-12-03 23:17: keep going until the game is smooth with good graphics; every build that measures better than the previous best gets a local commit and tag in the emulator, driver (if changed) and project repos plus a `BUILDS.md` row (tag `re4-<build>`; `stable-<date>-<build>` only after Step 5 and a user play). When a build is smooth with good graphics, a Haiku agent runs a short scripted play session through `tools/agent-run.sh`.
- No comments in code. Never lldb (it wedges Rosetta); use `sample`. Use `/bin/ls` and `/bin/cat` (aliases can hang).
- A test run that ends "exited" early may have been closed by the user: not a crash.

## Open items after this round
- Speed: the emulator ends rendering before every guest dispatch (`vk_rasterizer.cpp:459/505`, about 850 per frame); `HashBackingMemory` about 3.4 ms/frame; compute pipelines still compiled synchronously; `SHADPS4_PIPE_WAIT_US` untuned. The GPU thread is the CPU bottleneck and runs under Rosetta.
- Graphics: yellow-green ground blobs, flat grey water, hair dither, floating stone blocks in `logs/gfxd/after-1.png`, one black screenshot in a pipe run, haze/speckle in the driver agent's screenshot.
- Hardening: `Serialization::Reader` (`src/common/serdes.h`) aborts on a corrupt pipeline-cache blob; periodic cache save runs on the GPU thread.
- Not started: report the Mesa MR bug and fixes upstream, real SxLock race, DLC, firmware modules and fonts.

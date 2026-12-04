# Builds

Checksums are the first 12 hex chars of `shasum -a 256` (measured 2026-12-03). Emulator = `shadps4`, driver = `libvulkan_kosmickrisp.dylib`. Emulator repo: `src/shadPS4` branch `re4-macos-work`; driver repo: `kk-build/wrapper-mr/externals/mesa` branch `kk-re4-work` (see docs/README.md for where they live).

| build | emulator tag/commit | driver tag/commit | settings snapshot | sha256 shadps4 | sha256 driver | status |
|---|---|---|---|---|---|---|
| build-gfx11 | `re4-gfx11` (cb35f641), also `stable-20261203-build-gfx11` | `kk-gfx11` (bab26a9d5d6), also `stable-20261203-build-gfx11` | config/build-gfx11.json | 582e1a117982 | f87410972c5f | stable (user played without a crash) |
| build-gfx11c | `re4-gfx11c` (45cf9877) = `re4-gfx11` + pad fix (patch gfx11c-pad.patch) | `kk-gfx11` (files copied from build-gfx11) | config/build-gfx11c.json | 33b8f6273d01 | f87410972c5f | built 2026-12-03 23:30, never launched; no-pad launch check and user pad test (2d) not done |
| build-gfx12 | `re4-gfx12` (4deec4cd) | `kk-gfx12` (a8dba7b18e4) | config/build-gfx12.json | 02aabb8f65bb | a49ca12a898c | measured faster than build-gfx11 (see Measurements); Step 5 checks and user play not done |
| build-gfx13 | `re4-macos-work` c5c8df97 = `re4-gfx12` + pad fix (tag `re4-gfx13`) | `kk-gfx12` (files copied from build-gfx12) | config/build-gfx13.json | 7d32f6c9db7a | a49ca12a898c | ran 115 s with the pad in Pro Controller mode without a crash (2026-12-04 11:21, Blender was loading the machine, so no speed number) |
| build-gfx14 | `re4-gfx14` (af4737f0) = gfx13 + autopress extension (patch gfx14-autopress.patch; test tooling) | `kk-gfx12` (files copied from build-gfx13) | config/build-gfx14.json | 70ae110f9c7c | a49ca12a898c | best so far: real-gameplay run 2026-12-04 11:29 (walking script): title 60 fps, gameplay median 31.5 fps, min 0, 4 s below 5 fps, 0 crash reports; Step 5 checks and user play not done |
| build-gfx15 | `re4-macos-work` = `re4-gfx14` + pad stick tracing (patch gfx15-pad-trace.patch; diagnostic, no tag) | `kk-gfx12` (files copied from build-gfx14) | config/build-gfx15.json | 093376defaf1 | a49ca12a898c | diagnostic for the dead left stick; ran 50 s without a crash 2026-12-04 11:40 |
| build-gfx16 | `re4-macos-work` fec4969a = gfx15 + `SHADPS4_DBG_HASHLOG` diagnostic (patch gfx16-hashlog.patch; no tag) | `kk-gfx12` (files copied from build-gfx15) | config/build-gfx16.json | not recorded | a49ca12a898c | diagnostic; ran 154 s without a crash 2026-12-04 11:53 |
| build-gfx17 | `re4-gfx17` (dcbfa367) = gfx16 + keep GPU-dirty hash on GPU-only refresh (patch gfx17-keep-gpu-hash.patch) | `kk-gfx12` (files copied from build-gfx16) | config/build-gfx17.json | 68c60f102410 | a49ca12a898c | best so far: gameplay median 36.0 and 43.0 fps against 31.0 and 23.0 for build-gfx16 (walking script, scenes not identical); checker run 222211 checks, 0 mismatches; Step 5 checks and user play not done |
| build-gfx18 | `re4-gfx18` (d167d4e6), also `playable-20261204-build-gfx18` = `re4-gfx17` + raw Switch-mode stick reader (patch gfx18-raw-switch-sticks.patch) | `kk-gfx12` (files copied from build-gfx17) | config/build-gfx18.json | 71ecdecc4520 | a49ca12a898c | CHECKPOINT 2026-12-04: the user played it and calls it really good and playable (left stick works in Pro Controller mode). Known: the user sees some parts of the picture blinking (under investigation); Step 5 checks not done, so not promoted to stable |
| build-gfx12-cpu | no tag (patch gfx12-cpu.patch, frame time; HANDOFF names commit 068be166 for it) | `kk-gfx11` (same dylib hash as build-gfx11) | config/default.json | 66dea31bed90 | f87410972c5f | bisect build, not verified |
| build-gfx12-drv | `re4-gfx11` (same shadps4 hash as build-gfx11) | `kk-gfx12` (same dylib hash as build-gfx12) | config/default.json | 582e1a117982 | a49ca12a898c | bisect build, not verified |
| build-gfx12-gfx2 | no tag (colour fix; HANDOFF names commit 4deec4cd; patch file gfx12-gfx.patch) | `kk-gfx11` (same dylib hash as build-gfx11) | config/default.json | 5a0f19c9b1b6 | f87410972c5f | bisect build, not verified |
| build-gfx12-pipe | no tag (patch gfx12-pipe.patch, async pipelines; HANDOFF names commit ba5f6a52) | `kk-gfx11` (same dylib hash as build-gfx11) | config/build-gfx12-pipe.json | 491cbe7559f5 | f87410972c5f | bisect build, not verified |
| build-gfx12-gfx | no tag (source not documented) | no tag (same dylib hash as build-gfx11) | config/default.json | e439c59167b6 | f87410972c5f | diagnostic |
| build-gfx12-stats | no tag (shadps4 hash equals build-gfx11) | no tag (debug driver variant, own hash) | config/default.json | 582e1a117982 | d7bc07529089 | diagnostic |
| build-gfx12-drvdbg | no tag (shadps4 hash equals build-gfx11) | no tag (debug driver variant, own hash) | config/default.json | 582e1a117982 | e34567871cd1 | diagnostic |

Older builds: folders and patch files only, source not rebuilt as commits (`build-gfx` to `build-gfx10`, `-dbg` variants, `build-audio3d`, `build-sxlock`, `build-instrumented`, `build-gfx11-base`, `build-gfx11-dbg`).

Settings snapshots: only `build-gfx11.json`, `build-gfx12.json` and `build-gfx12-pipe.json` exist; every other build uses `config/default.json`. Which commit each bisect build was compiled from was not checked against the binary; the "(same hash)" notes are measured, the commit names come from docs/HANDOFF.md.

## Measurements
2026-12-03, `tools/measure.py`, table `logs/bisect-20261203/table.tsv`, 0 pad attaches and 0 crash reports in all four runs. The "gameplay" scene is the attaché-case screen that the autopress opens over the first forest area (seen in the `*-game.png` screenshots), not free movement.

| run | build | first frame s | title fps median | gameplay fps median | min | s below 5 fps | longest gap s | GPU % title/game |
|---|---|---|---|---|---|---|---|---|
| gfx11-run1 | build-gfx11 | 29 | 60.0 | 23.0 | 1 | 2 | 4 | 46/47 |
| gfx12-run1 | build-gfx12 (not a true cold run) | 27 | 60.0 | 34.0 | 25 | 0 | 3 | 51/61 |
| gfx11-run2 | build-gfx11 | 27 | 60.0 | 25.0 | 1 | 1 | 4 | 46/47 |
| gfx12-run2 | build-gfx12 (run ended with status `timeout`, reason not checked) | 27 | 60.0 | 34.5 | 33 | 0 | 2 | 49/59 |

Picture: `gfx12-run2-game.png` shows a thin dark horizontal line across the open case that `gfx11-run2-game.png` does not; not investigated.

## Hash fix measurement (2026-12-04, `logs/scene-20261204/table.tsv`, walking script, `SHADPS4_DBG_FPS=2`)
| run | build | gameplay fps median | min | s below 5 | HashImg ms/frame | BindBuffers ms/frame | Draw ms/frame |
|---|---|---|---|---|---|---|---|
| gfx16-h-a | build-gfx16 | 31.0 | 12 | 0 | 2.99 | 8.39 | 22.44 |
| gfx17-h-a | build-gfx17 | 36.0 | 3 | 1 | 0.01 | 5.07 | 20.96 |
| gfx16-h-b | build-gfx16 | 23.0 | 15 | 0 | 7.78 | 12.93 | 23.44 |
| gfx17-h-b | build-gfx17 | 43.0 | 22 | 0 | 0.02 | 4.45 | 17.19 |

Title 60.0 fps in all four. The runs did not land on identical scenes (one gfx17 screenshot is the pause menu), so the fps gain is indicative. Checker run `logs/agent-runs/20261204-115830-hashcheck17` (`SHADPS4_DBG_HASHCHECK=1`, 245 s): 222211 checks, 0 mismatches.

## Pad in "Pro Controller" mode (2026-12-04, build-gfx14, `SHADPS4_DBG_PAD=1`)
| run | `SDL_JOYSTICK_HIDAPI_SWITCH` | pad device log lines | fps |
|---|---|---|---|
| `logs/agent-runs/20261204-112416-walk14` | unset | 874 in 135 s, joystick ids up to 303, phantom "Nintendo Switch Pro Controller" with zero GUID | 5–18 throughout, window capture failed |
| `logs/agent-runs/20261204-112641-walk14-noswitch` | 0 | 2 | title 60, gameplay 23–37 |

The launchers now default `SDL_JOYSTICK_HIDAPI_SWITCH=0`. macOS reported 0 attach events in both runs, so this storm is inside SDL.

## Checkpoints
- 2026-12-04 build-gfx18: tags `playable-20261204-build-gfx18` (project and emulator repos), driver `kk-gfx12`. Run it with `./play-re4.sh build-gfx18`.

## Stable history
- 2026-12-03 build-gfx11 (tags `stable-20261203-build-gfx11`)

## Rollback
- Run an older build folder with `./play-re4.sh <build>`.
- `tools/set-stable.sh <build>` changes the default (the `stable` symlink and `STABLE_BUILD.txt`).
- The build's settings snapshot is applied automatically at launch by `tools/apply-config.sh`.

# Builds

Checksums are the first 12 hex chars of `shasum -a 256` (measured 2026-12-03). Emulator = `shadps4`, driver = `libvulkan_kosmickrisp.dylib`. Emulator repo: `src/shadPS4` branch `re4-macos-work`; driver repo: `kk-build/wrapper-mr/externals/mesa` branch `kk-re4-work` (see docs/README.md for where they live).

| build | emulator tag/commit | driver tag/commit | settings snapshot | sha256 shadps4 | sha256 driver | status |
|---|---|---|---|---|---|---|
| build-gfx11 | `re4-gfx11` (cb35f641), also `stable-20261203-build-gfx11` | `kk-gfx11` (bab26a9d5d6), also `stable-20261203-build-gfx11` | config/build-gfx11.json | 582e1a117982 | f87410972c5f | stable (user played without a crash) |
| build-gfx12 | `re4-gfx12` (4deec4cd) | `kk-gfx12` (a8dba7b18e4) | config/build-gfx12.json | 02aabb8f65bb | a49ca12a898c | not verified |
| build-gfx12-cpu | no tag (patch gfx12-cpu.patch, frame time; HANDOFF names commit 068be166 for it) | `kk-gfx11` (same dylib hash as build-gfx11) | config/default.json | 66dea31bed90 | f87410972c5f | bisect build, not verified |
| build-gfx12-drv | `re4-gfx11` (same shadps4 hash as build-gfx11) | `kk-gfx12` (same dylib hash as build-gfx12) | config/default.json | 582e1a117982 | a49ca12a898c | bisect build, not verified |
| build-gfx12-gfx2 | no tag (colour fix; HANDOFF names commit 4deec4cd; patch file gfx12-gfx.patch) | `kk-gfx11` (same dylib hash as build-gfx11) | config/default.json | 5a0f19c9b1b6 | f87410972c5f | bisect build, not verified |
| build-gfx12-pipe | no tag (patch gfx12-pipe.patch, async pipelines; HANDOFF names commit ba5f6a52) | `kk-gfx11` (same dylib hash as build-gfx11) | config/build-gfx12-pipe.json | 491cbe7559f5 | f87410972c5f | bisect build, not verified |
| build-gfx12-gfx | no tag (source not documented) | no tag (same dylib hash as build-gfx11) | config/default.json | e439c59167b6 | f87410972c5f | diagnostic |
| build-gfx12-stats | no tag (shadps4 hash equals build-gfx11) | no tag (debug driver variant, own hash) | config/default.json | 582e1a117982 | d7bc07529089 | diagnostic |
| build-gfx12-drvdbg | no tag (shadps4 hash equals build-gfx11) | no tag (debug driver variant, own hash) | config/default.json | 582e1a117982 | e34567871cd1 | diagnostic |

Older builds: folders and patch files only, source not rebuilt as commits (`build-gfx` to `build-gfx10`, `-dbg` variants, `build-audio3d`, `build-sxlock`, `build-instrumented`, `build-gfx11-base`, `build-gfx11-dbg`).

Settings snapshots: only `build-gfx11.json`, `build-gfx12.json` and `build-gfx12-pipe.json` exist; every other build uses `config/default.json`. Which commit each bisect build was compiled from was not checked against the binary; the "(same hash)" notes are measured, the commit names come from docs/HANDOFF.md.

## Stable history
- 2026-12-03 build-gfx11 (tags `stable-20261203-build-gfx11`)

## Rollback
- Run an older build folder with `./play-re4.sh <build>`.
- `tools/set-stable.sh <build>` changes the default (the `stable` symlink and `STABLE_BUILD.txt`).
- The build's settings snapshot is applied automatically at launch by `tools/apply-config.sh`.

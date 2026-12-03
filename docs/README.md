# RE4 Remake on shadPS4 (macOS, Apple Silicon)

State and next steps: `docs/HANDOFF.md`. Known issues and fixes: `docs/troubleshooting.md`. Builds and checksums: `BUILDS.md`. Investigation log: `docs/history.md`. Performance plan: `docs/perf-plan.md`.

## Layout of the project folder
- `build-*/` one folder per emulator build (`shadps4`, `libvulkan_kosmickrisp.dylib`, `kosmickrisp_mesa_icd.json`); `stable` symlink points at the default build; `STABLE_BUILD.txt` records its name.
- `play-re4.sh`, `run-re4.sh` launchers; `RE4_macOS_memory_patch.xml` required macOS memory workaround (upstream PR shadps4-emu/ps4_cheats#196).
- `config/` per-build settings snapshots; `tools/` scripts (`tools/pkgtool/` fixed PKG extractor, `DOTNET_ROOT=/opt/homebrew/opt/dotnet/libexec dotnet tools/pkgtool/PkgTool.Core.dll`; `tools/*.py` eboot analysis helpers, `RE4_EBOOT=/Users/zee/Games/CUSA33388/eboot.bin`, need `capstone`).
- `patches/` every source change as a patch file; `logs/` run output (git-ignored); `git/` durable copies of the source; `docs/`.
- Game files: `/Users/zee/Games/CUSA33388`. Emulator log: `~/Library/Application Support/shadPS4/log/shad_log.txt`.

## Git layout
- Project repo (this folder): HANDOFF says `git init` and first commit were not done yet. `.gitignore` excludes `build-*/`, `logs/`, `git/`, `driver-dbg/`, `stable`, `.env`.
- Emulator repo (scratchpad `src/shadPS4`, branch `re4-macos-work`): `cb35f641` (tags `re4-gfx11`, `stable-20261203-build-gfx11`) then `068be166`, `ba5f6a52`, `4deec4cd` (tag `re4-gfx12`).
- Driver repo (scratchpad `kk-build/wrapper-mr/externals/mesa`, branch `kk-re4-work`): `bab26a9d5d6` (tags `kk-gfx11`, `stable-20261203-build-gfx11`) then `a8dba7b18e4` (tag `kk-gfx12`), on Mesa MR !45585 head `2cb4da721f5`.
- Durable copies: `git/shadPS4.git` (bare mirror with branch and tags), `git/mesa-kk-re4.bundle` (driver commits on top of `2cb4da721f5`).
- The scratchpad is `/private/tmp/claude-501/-Users-zee-Hobby-ideas/6075ff1f-cbb9-49bf-a513-8d9aa040529c/scratchpad/`, a temp folder a reboot can wipe. Restore: clone `git/shadPS4.git` for the emulator; for the driver take Mesa at MR !45585 head `2cb4da721f5` and fetch from `git/mesa-kk-re4.bundle` (exact git commands not recorded in the docs).
- GitHub forks: `zeescriptdev/shadPS4` (tag `re4-macos-v0.1.0`), `/LibOrbisPkg`, `/ps4_cheats`. Nothing newer is pushed; no push without a separate go-ahead.

## Launching
- `./play-re4.sh [--record|-r] [--force-pad] [build-dir-name]`: default build is the `stable` symlink target. Refuses to start if shadPS4 is already running, and if the pad is in "Pro Controller" mode (override: `--force-pad`). `-h|--help` prints usage; any other `-x` option is an error. With `--record` it writes `logs/sessions/<time>-<build>/` (`terminal.log`, `stats.tsv`, `sample-*.txt` below 5 frames/s, `shad_log.txt`, crash report, `summary.txt`); `logs/sessions/latest` points at the newest.
- `./run-re4.sh <build-dir-name>`: plain launcher, one argument, default `nightly` (official Pre-release 2026-11-30 8317cf4 from the shadPS4QtLauncher folder). Only warns about "Pro Controller" mode, does not refuse. It has no flags.
- Both apply the build's settings, set `VK_DRIVER_FILES` and `DYLD_LIBRARY_PATH` to the build folder, and pass the memory patch with `-p` and the game with `-g`.

## Per-build settings
- Per-game file: `~/Library/Application Support/shadPS4/custom_configs/CUSA33388.json`.
- `tools/apply-config.sh <build>` copies `config/<build>.json` over it (else `config/default.json`); launchers and `agent-run.sh` run it before each start. Snapshots now: `build-gfx11.json`, `build-gfx12.json`, `build-gfx12-pipe.json`, `default.json`. `build-gfx11.json` has `pipeline_cache_enabled` false, gfx12 snapshots true.

## Stable build and rollback
- `tools/set-stable.sh <build>` points `stable` at the build and writes `STABLE_BUILD.txt`; without an argument it prints the current target. Promote only after the ready checks and after the user has played the build.
- Rollback: `./play-re4.sh <older-build>`, or `tools/set-stable.sh <older-build>` to change the default. Build facts: `BUILDS.md`.

## Test-window rules
- Agents launch the game only with `tools/agent-run.sh <build> [max_run_seconds=300] [tag]`: one game slot (`logs/.game-lock`), first-come queue, per-build settings, kill at timeout, early stop when `<run-dir>/.stop` exists, output in `logs/agent-runs/<stamp>-<tag>/`. Env `AGENT_RUN_MAX_WAIT` (default 1500 s) is the wait for the slot.
- While `logs/.game-hold` exists no test window opens (the user is on a call). Do not remove it without asking.
- Closed windows are not crashes: a run that ends "exited" early may have been closed by the user.

## Measurement tools
- `tools/measure.py <out-dir> <label> <build> [VAR=VAL ...]`: one managed run (30 s title + 60 s gameplay, cap 240 s), two screenshots, one row in `<out-dir>/table.tsv`. Skips if the pad is in "Pro Controller" mode or another process uses more than 150% CPU. Env: `MEASURE_TITLE_S`, `MEASURE_GAME_S`, `MEASURE_MAX_RUN`, `MEASURE_LOAD_LIMIT`, `MEASURE_LOAD_WAIT`.
- `tools/pad-status.sh [minutes=30]`: pad identity and attach events from the system log; exit 2 = "Pro Controller" mode.
- `tools/watch.sh`: one-screen status (game, builds, workers, slot, hold, last run). Monitor: `http://127.0.0.1:9199/` (SSE at `/stream`).

## Environment variables and debug switches
- `SHADPS4_DBG_FPS=1`: per-second frame-rate line (`--record` and measure.py set it).
- `SHADPS4_RT_DUMP_DIR=<dir>` + `touch <dir>/trigger`: render-target dump; convert with `tools/rt_dump_to_png.py`.
- `SHADPS4_DBG_SHADER_ID=1|2`, `SHADPS4_DBG_INDEX_COLOR=1|offset|value`, `SHADPS4_DBG_NO_TABLE_CACHE=1`: debug-build switches, meaning not documented beyond the name.
- `SHADPS4_DBG_TABLE_INDEX`: forced-index experiment on the texture table (docs/history.md); details not documented.
- `SHADPS4_DBG_PIPE=1`: pipeline timing instrumentation (docs/perf-plan.md).
- `SHADPS4_DBG_PAD=1`: planned for `build-gfx11c` (log each pad device and button event); not built yet.
- `SHADPS4_DBG_AUTOPRESS`: measure.py sets `cross,cross,triangle:1500`; meaning not documented.
- `SHADPS4_PIPE_WAIT_US`: untuned; meaning not documented.
- `AGENT_RUN_ICD`, `AGENT_RUN_LIBDIR`: override the driver json and library folder in `agent-run.sh`.
- `OMNIROUTE_API_KEY`, `OMNIROUTE_BASE_URL`: worker setup, below.

## Gamepad modes
- Xbox 360 mode (0x045e:0x028e, shows "Cosmic Byte Ares Wired Controller") works.
- "Pro Controller" mode (0x057e:0x2009) re-attaches about twice a second while the emulator runs: crash, pad on player 2, no input. Launch guard: `play-re4.sh` refuses, `run-re4.sh` warns, `measure.py` skips. Override: `play-re4.sh --force-pad`. Check with `tools/pad-status.sh`.

## Worker setup
- Workers are non-Claude models through OmniRoute (`http://127.0.0.1:20128/v1`, OpenAI-compatible) driven by Codex CLI (`/Users/zee/.local/bin/codex exec`; model and endpoint on the command line only).
- Key in `.env` in the project root (mode 600, git-ignored): `OMNIROUTE_API_KEY`, `OMNIROUTE_BASE_URL`. Load with `. ./.env`; never print it or put it in a log, doc, report or commit.
- Fallback when OmniRoute fails: Claude agents (Haiku mechanical, Sonnet implementation). Workers do not commit, push or launch the game except through `tools/agent-run.sh`. Failures: `docs/troubleshooting.md`.

#!/usr/bin/env python3
import json
import os
import re
import statistics
import subprocess
import sys
import time

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FPS_RE = re.compile(r"DBG fps: flips=([0-9.]+)/s draws=([0-9]+)/s")
COLUMNS = [
    "time", "label", "build", "extra_env", "status", "exit_code", "crash_reports",
    "load_top_at_start", "pad_attaches", "first_frame_s", "title_n", "title_fps_median",
    "game_n", "game_fps_median", "game_fps_min", "game_seconds_below_5", "longest_gap_s",
    "gpu_title_avg", "gpu_game_avg", "run_dir", "autopress",
]
DEFAULT_AUTOPRESS = "cross,cross,ly-*3000,rx+*700:1500"
TITLE_NEED = int(os.environ.get("MEASURE_TITLE_S", "30"))
GAME_NEED = int(os.environ.get("MEASURE_GAME_S", "60"))
MAX_RUN = int(os.environ.get("MEASURE_MAX_RUN", "240"))
LOAD_LIMIT = float(os.environ.get("MEASURE_LOAD_LIMIT", "150"))
LOAD_WAIT = int(os.environ.get("MEASURE_LOAD_WAIT", "600"))
PAD_PRED = 'process == "gamecontrollerd" AND eventMessage CONTAINS "is a supported game controller"'


def run(cmd, timeout=30):
    try:
        return subprocess.run(cmd, capture_output=True, text=True, timeout=timeout).stdout
    except Exception:
        return ""


def top_foreign_load():
    best = (0.0, "none")
    for line in run(["ps", "-Ao", "%cpu=,comm=", "-r"]).splitlines()[:12]:
        parts = line.strip().split(None, 1)
        if len(parts) != 2:
            continue
        try:
            cpu = float(parts[0])
        except ValueError:
            continue
        name = parts[1].rsplit("/", 1)[-1]
        if name in ("shadps4", "ps", "python3", "Python", "log"):
            continue
        if cpu > best[0]:
            best = (cpu, name)
    return best


def pad_mode():
    out = run(["hidutil", "list"])
    if "Pro Controller" in out:
        return "pro"
    if "Cosmic Byte" in out or "Xbox360Gamepad" in out:
        return "xbox"
    return "none"


def gpu_util():
    out = run(["curl", "-s", "-N", "-m", "2", "http://127.0.0.1:9199/stream"], timeout=5)
    for line in out.splitlines():
        if line.startswith("data:"):
            try:
                value = json.loads(line[5:]).get("gpu", {}).get("util")
                if isinstance(value, (int, float)):
                    return float(value)
            except Exception:
                return None
    return None


def screenshot(pid, path):
    wid_bin = os.path.join(ROOT, "tools", ".wid")
    if not os.access(wid_bin, os.X_OK):
        return False
    for line in run([wid_bin, str(pid)], timeout=10).splitlines():
        parts = line.split()
        if len(parts) >= 2:
            try:
                if float(parts[1]) > 400:
                    subprocess.run(["screencapture", "-x", "-o", "-l", parts[0], path], timeout=15)
                    if os.path.exists(path):
                        subprocess.run(["sips", "-Z", "1280", path], capture_output=True, timeout=20)
                        return True
            except Exception:
                return False
    return False


def write_row(out_dir, row):
    table = os.path.join(out_dir, "table.tsv")
    new = not os.path.exists(table)
    cols = COLUMNS
    if not new:
        try:
            with open(table) as handle:
                header = handle.readline().rstrip("\n").split("\t")
        except OSError:
            header = COLUMNS
        if header != COLUMNS:
            cols = [col for col in header if col in COLUMNS] or COLUMNS
            if cols != COLUMNS:
                print("warning: table.tsv has an older header; row written with its columns only (no autopress)")
    with open(table, "a") as handle:
        if new:
            handle.write("\t".join(COLUMNS) + "\n")
        handle.write("\t".join(str(row.get(col, "")) for col in cols) + "\n")
    print(" | ".join(f"{col}={row.get(col, '')}" for col in COLUMNS))


def med(values):
    return f"{statistics.median(values):.1f}" if values else ""


def avg(values):
    return f"{sum(values) / len(values):.0f}" if values else ""


def main():
    if len(sys.argv) < 4:
        print("usage: measure.py <out-dir> <label> <build-dir-name> [VAR=VALUE ...]")
        return 1
    out_dir, label, build = sys.argv[1], sys.argv[2], sys.argv[3]
    extra = [arg for arg in sys.argv[4:] if "=" in arg]
    os.makedirs(out_dir, exist_ok=True)
    row = {"time": time.strftime("%H:%M:%S"), "label": label, "build": build, "extra_env": " ".join(extra)}

    if pad_mode() == "pro" and os.environ.get("SDL_JOYSTICK_HIDAPI_SWITCH", "0") != "0":
        row["status"] = "skipped-pad-in-pro-mode"
        write_row(out_dir, row)
        return 5

    waited = 0
    load = top_foreign_load()
    while load[0] > LOAD_LIMIT and waited < LOAD_WAIT:
        time.sleep(30)
        waited += 30
        load = top_foreign_load()
    row["load_top_at_start"] = f"{load[1]} {load[0]:.0f}%"
    if load[0] > LOAD_LIMIT:
        row["status"] = "skipped-machine-busy"
        write_row(out_dir, row)
        return 4

    env = dict(os.environ)
    env.setdefault("SHADPS4_DBG_FPS", "1")
    env.setdefault("SHADPS4_DBG_AUTOPRESS", DEFAULT_AUTOPRESS)
    row["autopress"] = env["SHADPS4_DBG_AUTOPRESS"]
    env.setdefault("AGENT_RUN_MAX_WAIT", "180")
    for item in extra:
        key, value = item.split("=", 1)
        env[key] = value

    proc = subprocess.Popen(
        [os.path.join(ROOT, "tools", "agent-run.sh"), build, str(MAX_RUN), label],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, env=env,
    )
    run_dir, pid = "", ""
    while True:
        line = proc.stdout.readline()
        if not line:
            break
        line = line.strip()
        if line.startswith("OUT="):
            run_dir = line[4:]
        elif line.startswith("PID="):
            pid = line[4:]
            break
        elif line.startswith("BUSY") or line.startswith("HOLD") or line.startswith("No build"):
            row["status"] = "not-launched: " + line[:80]
    if not pid or not run_dir:
        proc.wait(timeout=30)
        row.setdefault("status", "not-launched")
        write_row(out_dir, row)
        return 3

    launched = time.time()
    start_stamp = time.strftime("%Y-%m-%d %H:%M:%S", time.localtime(launched - 2))
    log_path = os.path.join(run_dir, "terminal.log")
    row["run_dir"] = run_dir
    seen = 0
    title, game = [], []
    below5 = 0
    first_frame = None
    last_line_wall = launched
    longest_gap = 0.0
    gpu_title, gpu_game = [], []
    last_gpu = 0.0
    shot_title = shot_game = False
    stop_sent = False

    while proc.poll() is None:
        time.sleep(1)
        now = time.time()
        lines = []
        try:
            with open(log_path, errors="replace") as handle:
                lines = [m for m in (FPS_RE.search(text) for text in handle) if m]
        except OSError:
            pass
        if len(lines) > seen:
            if first_frame is not None:
                longest_gap = max(longest_gap, now - last_line_wall - 1)
            last_line_wall = now
        for match in lines[seen:]:
            flips, draws = float(match.group(1)), int(match.group(2))
            if flips > 0 and first_frame is None:
                first_frame = now - launched
            in_game = bool(game)
            if flips >= 1 and draws / flips > 1000:
                game.append(flips)
                if flips < 5:
                    below5 += 1
            elif in_game:
                if flips < 5:
                    below5 += 1
                    game.append(flips)
            elif flips >= 1:
                title.append(flips)
        seen = len(lines)
        if first_frame is not None:
            longest_gap = max(longest_gap, now - last_line_wall - 1)
        if first_frame is not None and now - last_gpu >= 5:
            last_gpu = now
            value = gpu_util()
            if value is not None:
                (gpu_game if game else gpu_title).append(value)
        if not shot_title and len(title) >= 15 and not game:
            shot_title = screenshot(pid, os.path.join(out_dir, f"{label}-title.png")) or True
        if not shot_game and len(game) >= 40:
            shot_game = screenshot(pid, os.path.join(out_dir, f"{label}-game.png")) or True
        if not stop_sent and len(title) >= TITLE_NEED and len(game) >= GAME_NEED:
            open(os.path.join(run_dir, ".stop"), "w").close()
            stop_sent = True

    tail = proc.stdout.read() or ""
    end_stamp = time.strftime("%Y-%m-%d %H:%M:%S")
    info = {}
    try:
        with open(os.path.join(run_dir, "run.txt")) as handle:
            for text in handle:
                if "=" in text:
                    key, value = text.strip().split("=", 1)
                    info[key] = value
    except OSError:
        pass
    attaches = run(["log", "show", "--start", start_stamp, "--end", end_stamp, "--style", "compact",
                    "--predicate", PAD_PRED], timeout=120).count("Check <IOHIDDevice")
    row.update({
        "status": info.get("end", "unknown"),
        "exit_code": info.get("exit_code", ""),
        "crash_reports": info.get("crash_reports", ""),
        "pad_attaches": attaches,
        "first_frame_s": f"{first_frame:.0f}" if first_frame is not None else "none",
        "title_n": len(title),
        "title_fps_median": med(title),
        "game_n": len(game),
        "game_fps_median": med(game),
        "game_fps_min": f"{min(game):.0f}" if game else "",
        "game_seconds_below_5": below5,
        "longest_gap_s": f"{longest_gap:.0f}",
        "gpu_title_avg": avg(gpu_title),
        "gpu_game_avg": avg(gpu_game),
    })
    write_row(out_dir, row)
    if "EXIT_CODE" not in tail and not info:
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())

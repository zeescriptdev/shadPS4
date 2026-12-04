import os, sys, re, time, glob, struct, zlib, subprocess, statistics, shutil

P = "/Users/zee/Games/shadps4-re4"
WIDALL = "/private/tmp/claude-501/s/529046026110/scratchpad/widall"
OUTROOT = P + "/logs/flicker-20261204"
NFR = 24
THR = 24
AW = 480
ANSI = re.compile(r"\x1b\[[0-9;]*[A-Za-z]")


def sh(cmd, timeout=30, env=None):
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout, env=env)
        return r.stdout
    except Exception as e:
        return ""


def gate():
    t0 = time.time()
    while time.time() - t0 < 1200:
        hold = os.path.exists(P + "/logs/.game-hold")
        busy = False
        for ln in sh(["ps", "-Ao", "%cpu,comm", "-r"]).splitlines()[1:4]:
            parts = ln.split(None, 1)
            if len(parts) == 2 and float(parts[0]) > 150 and "shadps4" not in parts[1]:
                busy = True
        if not hold and not busy:
            return True
        time.sleep(60)
    return False


def fps_lines(term):
    out = []
    try:
        with open(term, errors="replace") as f:
            for ln in f:
                ln = ANSI.sub("", ln)
                m = re.search(r"DBG fps: flips=([0-9.]+)/s draws=([0-9.]+)/s", ln)
                if m:
                    out.append((float(m.group(1)), float(m.group(2))))
    except Exception:
        pass
    return out


def read_bmp(path):
    d = open(path, "rb").read()
    off = struct.unpack_from("<I", d, 10)[0]
    w, h, _, bpp = struct.unpack_from("<iiHH", d, 18)
    bt = bpp // 8
    flip = h > 0
    h = abs(h)
    stride = (w * bt + 3) & ~3
    rows = []
    for y in range(h):
        r = d[off + y * stride: off + y * stride + w * bt]
        rows.append(bytes((r[i] * 29 + r[i + 1] * 150 + r[i + 2] * 77) >> 8 for i in range(0, w * bt, bt)))
    if flip:
        rows.reverse()
    return w, h, rows


def write_png(path, w, h, rgb_rows):
    raw = b"".join(b"\x00" + r for r in rgb_rows)

    def ch(t, b):
        c = struct.pack(">I", len(b)) + t + b
        return c + struct.pack(">I", zlib.crc32(t + b) & 0xffffffff)

    open(path, "wb").write(b"\x89PNG\r\n\x1a\n" + ch(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + ch(b"IDAT", zlib.compress(raw, 6)) + ch(b"IEND", b""))


def color(c):
    if c == 0:
        return (0, 0, 0)
    v = min(255, c * 255 // 8)
    return (v, v, v) if c < 3 else (255, v // 2, 0) if c < 6 else (255, 255, v)


def analyse(frames_png, outdir, pw):
    top_src = 28
    tmp = outdir + "/_tmp"
    os.makedirs(tmp, exist_ok=True)
    grays = []
    W = H = 0
    for i, p in enumerate(frames_png):
        b = "%s/%02d.bmp" % (tmp, i)
        sh(["sips", "-s", "format", "bmp", "--resampleWidth", str(AW), p, "--out", b], 30)
        w, h, rows = read_bmp(b)
        top = int(top_src * AW / max(pw, 1))
        rows = rows[top:]
        W, H = w, len(rows)
        grays.append(rows)
    shutil.rmtree(tmp, ignore_errors=True)
    counts = [[0] * W for _ in range(H)]
    rng = [[0] * W for _ in range(H)]
    for y in range(H):
        cols = list(zip(*[g[y] for g in grays]))
        for x in range(W):
            s = cols[x]
            rng[y][x] = max(s) - min(s)
            last = 0
            n = 0
            for i in range(1, len(s)):
                d = s[i] - s[i - 1]
                sg = 1 if d > THR else -1 if d < -THR else 0
                if sg:
                    if last and sg != last:
                        n += 1
                    last = sg
            counts[y][x] = n
    tot = W * H
    p3 = sum(1 for r in counts for c in r if c >= 3) * 100.0 / tot
    p6 = sum(1 for r in counts for c in r if c >= 6) * 100.0 / tot
    mr = sum(sum(r) for r in rng) / tot
    rows = []
    for y in range(H):
        line = bytearray()
        for x in range(W):
            line += bytes(color(counts[y][x])) * 2
        rows.append(bytes(line))
        rows.append(bytes(line))
    write_png(outdir + "/heat.png", W * 2, H * 2, rows)
    gx, gy = 16, 9
    cells = {}
    for cy in range(gy):
        for cx in range(gx):
            y0, y1, x0, x1 = cy * H // gy, (cy + 1) * H // gy, cx * W // gx, (cx + 1) * W // gx
            n = sum(1 for y in range(y0, y1) for x in range(x0, x1) if counts[y][x] >= 3)
            area = (y1 - y0) * (x1 - x0)
            if n * 5 > area:
                cells[(cx, cy)] = n * 100.0 / area
    seen = set()
    regs = []
    for c in sorted(cells):
        if c in seen:
            continue
        st = [c]
        seen.add(c)
        comp = []
        while st:
            a = st.pop()
            comp.append(a)
            for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1)):
                nb = (a[0] + dx, a[1] + dy)
                if nb in cells and nb not in seen:
                    seen.add(nb)
                    st.append(nb)
        regs.append(comp)
    regs.sort(key=lambda r: -len(r))
    lines = []
    for r in regs[:5]:
        xs = [a[0] for a in r]
        ys = [a[1] for a in r]
        bx = (min(xs) * 960 // gx, min(ys) * H * 2 // gy, (max(xs) + 1) * 960 // gx, (max(ys) + 1) * H * 2 // gy)
        lines.append("region cells=%d bbox(x0,y0,x1,y1 in %dx%d frame)=%s cells=%s" % (len(r), 960, H * 2, bx, sorted(r)))
    cellstr = ",".join("%d.%d(%.0f%%)" % (a[0], a[1], cells[a]) for a in sorted(cells, key=lambda k: (k[1], k[0])))
    return p3, p6, mr, lines, cellstr, (W * 2, H * 2)


def main():
    tag, build = sys.argv[1], sys.argv[2]
    extra = dict(a.split("=", 1) for a in sys.argv[3:] if "=" in a)
    outdir = "%s/%s" % (OUTROOT, tag)
    os.makedirs(outdir, exist_ok=True)
    if not gate():
        open(outdir + "/summary.txt", "w").write("not measured, hold on\n")
        print("not measured, hold on")
        return
    env = dict(os.environ)
    old = build.endswith("gfx11") or build.endswith("gfx12")
    route = {"SHADPS4_DBG_AUTOPRESS": "cross:1500"} if old else {"SHADPS4_DBG_AUTOPRESS": "cross|wait*600000:1500", "SHADPS4_DBG_AUTOPRESS_DELAY_MS": "25000"}
    env.update({"SHADPS4_DBG_FPS": "1", "AGENT_RUN_MAX_WAIT": "900"})
    env.update(route)
    env.update(extra)
    t_start = time.time()
    proc = subprocess.Popen(["tools/agent-run.sh", build, "230", tag], cwd=P, env=env, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    status = "unknown"
    rundir = None
    frames = []
    stamps = []
    summ = []
    try:
        t_ok = None
        run_t0 = None
        streak = 0
        seen_n = 0
        while True:
            if proc.poll() is not None:
                status = "exited before gameplay detected"
                break
            if rundir is None:
                c = [d for d in glob.glob(P + "/logs/agent-runs/*-" + tag) if os.path.getmtime(d) >= t_start - 5]
                if c:
                    rundir = max(c, key=os.path.getmtime)
            if rundir and os.path.exists(rundir + "/terminal.log"):
                if run_t0 is None:
                    run_t0 = time.time()
                fl = fps_lines(rundir + "/terminal.log")
                streak = 0
                for f, d in reversed(fl):
                    if d > 20000:
                        streak += 1
                    else:
                        break
                if streak >= 15:
                    t_ok = time.time()
                    break
                if time.time() - run_t0 > 200:
                    status = "gave up: no gameplay within 200 s"
                    break
            time.sleep(2)
        if t_ok:
            pid = sh(["pgrep", "-x", "shadps4"]).split()
            wid = None
            if pid:
                best = 0
                for ln in sh([WIDALL, pid[0]]).splitlines():
                    q = ln.split()
                    if len(q) == 3 and int(q[2]) > 400 and int(q[1]) * int(q[2]) > best:
                        best = int(q[1]) * int(q[2])
                        wid, wpt = q[0], int(q[1])
            if wid:
                for i in range(NFR):
                    t0 = time.time()
                    fn = "%s/raw%02d.png" % (outdir, i)
                    sh(["screencapture", "-x", "-o", "-l", wid, fn], 15)
                    stamps.append(time.time() - t_ok)
                    if os.path.exists(fn):
                        frames.append(fn)
                    dt = time.time() - t0
                    if dt < 0.25:
                        time.sleep(0.25 - dt)
                status = "captured"
            else:
                status = "no game window found"
        cap_end = time.time()
        fl = fps_lines(rundir + "/terminal.log") if rundir else []
    finally:
        if rundir:
            open(rundir + "/.stop", "w").close()
        try:
            out, _ = proc.communicate(timeout=90)
            tail = [ANSI.sub("", l) for l in (out or "").splitlines()[-3:]]
        except Exception:
            proc.kill()
            tail = ["agent-run did not stop in 90 s, killed"]
        sh(["pkill", "-x", "shadps4"], 10)
    summ.append("tag=%s build=%s extra_env=%s" % (tag, build, extra))
    summ.append("run_folder=%s" % rundir)
    summ.append("route env=%s" % {k: env[k] for k in env if k.startswith("SHADPS4_DBG_AUTO")})
    summ.append("end_status=%s | agent-run tail: %s" % (status, " / ".join(tail)))
    if len(frames) == NFR:
        try:
            pw = int(re.search(r"pixelWidth: (\d+)", sh(["sips", "-g", "pixelWidth", frames[0]])).group(1))
            p3, p6, mr, regs, cells, shape = analyse(frames, outdir, wpt)
            sc = pw / float(wpt)
            for i, f in enumerate(frames):
                o = "%s/frame%02d.png" % (outdir, i)
                sh(["sips", "--resampleWidth", "960", f, "--out", o], 30)
                top = int(28 * sc * 960 / pw)
                h2 = int(re.search(r"pixelHeight: (\d+)", sh(["sips", "-g", "pixelHeight", o])).group(1))
                sh(["sips", "-c", str(h2 - top), "960", "--cropOffset", str(top), "0", o], 30)
                os.remove(f)
            n = max(1, int(round(stamps[-1] - stamps[0])) + 2)
            sel = [f for f, d in fl[-n:]]
            med = statistics.median(sel) if sel else float("nan")
            summ.append("pixels with >=3 alternations: %.2f%%" % p3)
            summ.append("pixels with >=6 alternations: %.2f%%" % p6)
            summ.append("mean max-min (grey levels, 480 px analysis): %.2f" % mr)
            summ.append("fps median during capture (last %d fps lines at stop; inference for window): %.1f" % (n, med))
            summ.append("capture timestamps (s since gameplay detected): " + " ".join("%.2f" % s for s in stamps))
            summ.append("blinking cells (cx.cy, >20%% pixels, 16x9 grid): %s" % (cells or "none"))
            summ.extend(regs or ["no blinking regions"])
            summ.append("heat.png scale: 0 black, 1-2 grey, 3-5 orange, >=6 yellow-white; frames cropped of title bar")
        except Exception as e:
            summ.append("analysis failed: %r" % e)
    else:
        summ.append("not measured: %d of %d frames captured" % (len(frames), NFR))
    open(outdir + "/summary.txt", "w").write("\n".join(summ) + "\n")
    print("\n".join(summ))


main()

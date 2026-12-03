import csv
import os
import sys

import numpy as np
from PIL import Image, ImageDraw

THUMB = 224
PER_SHEET = 40
COLS = 8

SIMPLE = {
    "R8G8B8A8Unorm": ("u1", 4, "unorm"),
    "R8G8B8A8Srgb": ("u1", 4, "unorm"),
    "B8G8R8A8Unorm": ("u1", 4, "unorm_bgra"),
    "B8G8R8A8Srgb": ("u1", 4, "unorm_bgra"),
    "R8G8B8A8Snorm": ("i1", 4, "snorm"),
    "R8G8Unorm": ("u1", 2, "unorm"),
    "R8G8Snorm": ("i1", 2, "snorm"),
    "R8Unorm": ("u1", 1, "unorm"),
    "R8Snorm": ("i1", 1, "snorm"),
    "R8Uint": ("u1", 1, "uint"),
    "R8Sint": ("i1", 1, "uint"),
    "R8G8Uint": ("u1", 2, "uint"),
    "R8G8B8A8Uint": ("u1", 4, "uint"),
    "R16Unorm": ("u2", 1, "unorm16"),
    "R16G16Unorm": ("u2", 2, "unorm16"),
    "R16G16B16A16Unorm": ("u2", 4, "unorm16"),
    "R16Snorm": ("i2", 1, "snorm16"),
    "R16G16Snorm": ("i2", 2, "snorm16"),
    "R16G16B16A16Snorm": ("i2", 4, "snorm16"),
    "R16Uint": ("u2", 1, "uint"),
    "R16G16Uint": ("u2", 2, "uint"),
    "R16G16B16A16Uint": ("u2", 4, "uint"),
    "R16Sint": ("i2", 1, "uint"),
    "R16Sfloat": ("f2", 1, "float"),
    "R16G16Sfloat": ("f2", 2, "float"),
    "R16G16B16A16Sfloat": ("f2", 4, "float"),
    "R32Uint": ("u4", 1, "uint"),
    "R32Sint": ("i4", 1, "uint"),
    "R32G32Uint": ("u4", 2, "uint"),
    "R32G32B32A32Uint": ("u4", 4, "uint"),
    "R32Sfloat": ("f4", 1, "float"),
    "R32G32Sfloat": ("f4", 2, "float"),
    "R32G32B32A32Sfloat": ("f4", 4, "float"),
    "D32Sfloat": ("f4", 1, "depth"),
    "D32SfloatS8Uint": ("f4", 1, "depth"),
    "D16Unorm": ("u2", 1, "depth"),
    "D16UnormS8Uint": ("u2", 1, "depth"),
}

PACKED = {
    "A2B10G10R10UnormPack32",
    "A2R10G10B10UnormPack32",
    "B10G11R11UfloatPack32",
    "D24UnormS8Uint",
    "X8D24UnormPack32",
    "R5G6B5UnormPack16",
}


def decode(name, raw, w, h, d):
    """Returns (array float32 [h,w,c], kind) or (None, reason)."""
    n = w * h * d
    if name in SIMPLE:
        dt, ch, kind = SIMPLE[name]
        a = np.frombuffer(raw, dtype="<" + dt if dt[0] != "u" and dt[0] != "i" else "<" + dt)
        if a.size < n * ch:
            return None, "short_data"
        a = a[: n * ch].reshape(h * d, w, ch).astype(np.float32)
        if kind == "unorm_bgra":
            a = a[..., [2, 1, 0, 3]]
            kind = "unorm"
        if kind == "unorm":
            a = a / 255.0
        elif kind == "snorm":
            a = np.clip(a / 127.0, -1, 1)
        elif kind == "unorm16":
            a = a / 65535.0
        elif kind == "snorm16":
            a = np.clip(a / 32767.0, -1, 1)
        elif kind == "depth" and dt == "u2":
            a = a / 65535.0
        return a, kind
    if name in PACKED:
        a = np.frombuffer(raw, dtype="<u4" if "16" not in name else "<u2")
        if a.size < n:
            return None, "short_data"
        a = a[:n].reshape(h * d, w)
        if name == "A2B10G10R10UnormPack32":
            r = (a & 1023) / 1023.0
            g = ((a >> 10) & 1023) / 1023.0
            b = ((a >> 20) & 1023) / 1023.0
            al = ((a >> 30) & 3) / 3.0
            return np.stack([r, g, b, al], -1).astype(np.float32), "unorm"
        if name == "A2R10G10B10UnormPack32":
            b = (a & 1023) / 1023.0
            g = ((a >> 10) & 1023) / 1023.0
            r = ((a >> 20) & 1023) / 1023.0
            al = ((a >> 30) & 3) / 3.0
            return np.stack([r, g, b, al], -1).astype(np.float32), "unorm"
        if name == "B10G11R11UfloatPack32":
            def f(bits, mant, exp):
                e = (bits >> mant) & ((1 << exp) - 1)
                m = bits & ((1 << mant) - 1)
                val = np.where(
                    e == 0,
                    m / float(1 << mant) * 2.0 ** -14,
                    (1 + m / float(1 << mant)) * 2.0 ** (e.astype(np.float32) - 15),
                )
                return np.where(e == (1 << exp) - 1, 65504.0, val)
            r = f(a & 2047, 6, 5)
            g = f((a >> 11) & 2047, 6, 5)
            b = f((a >> 22) & 1023, 5, 5)
            return np.stack([r, g, b], -1).astype(np.float32), "float"
        if name in ("D24UnormS8Uint", "X8D24UnormPack32"):
            return ((a & 0xFFFFFF) / 16777215.0).astype(np.float32)[..., None], "depth"
        if name == "R5G6B5UnormPack16":
            r = ((a >> 11) & 31) / 31.0
            g = ((a >> 5) & 63) / 63.0
            b = (a & 31) / 31.0
            return np.stack([r, g, b], -1).astype(np.float32), "unorm"
    return None, "unsupported_format_" + name


def normalise(a):
    lo = float(a.min())
    hi = float(a.max())
    if hi - lo < 1e-30:
        return np.zeros_like(a), lo, hi
    return (a - lo) / (hi - lo), lo, hi


def to_rgb(a):
    c = a.shape[-1]
    if c == 1:
        return np.repeat(a, 3, -1)
    if c == 2:
        return np.concatenate([a, np.zeros_like(a[..., :1])], -1)
    return a[..., :3]


def save(arr01, path):
    img = (np.clip(arr01, 0, 1) * 255.0 + 0.5).astype(np.uint8)
    Image.fromarray(img).save(path)
    return img


def main():
    if len(sys.argv) < 2:
        print("usage: rt_dump_to_png.py <dump_dir>")
        return 1
    dump = sys.argv[1].rstrip("/")
    png_dir = os.path.join(dump, "png")
    os.makedirs(png_dir, exist_ok=True)
    rows = list(csv.DictReader(open(os.path.join(dump, "index.tsv")), delimiter="\t"))
    stats = open(os.path.join(dump, "stats.tsv"), "w")
    stats.write("idx\tformat\twidth\theight\tkind\tmin\tmax\tmean\tzero_pixel_frac\tconst\tper_channel_min\tper_channel_max\tper_channel_mean\tnote\n")
    unsupported = []
    thumbs = []
    for r in rows:
        idx = int(r["idx"])
        name = r["vk_format"]
        w, h, d = int(r["width"]), int(r["height"]), int(r["depth"])
        nbytes = int(r["bytes"])
        label = "%d %dx%d %s" % (idx, w, h, name)
        if nbytes == 0:
            stats.write("%d\t%s\t%d\t%d\t-\t-\t-\t-\t-\t-\t-\t-\t-\t%s\n" % (idx, name, w, h, r["reason"]))
            unsupported.append((idx, name, r["reason"]))
            thumbs.append((label + " [" + r["reason"] + "]", None))
            continue
        raw = open(os.path.join(dump, "%d.raw" % idx), "rb").read()
        a, kind = decode(name, raw, w, h, d)
        if a is None:
            stats.write("%d\t%s\t%d\t%d\t-\t-\t-\t-\t-\t-\t-\t-\t-\t%s\n" % (idx, name, w, h, kind))
            unsupported.append((idx, name, kind))
            thumbs.append((label + " [unsupported]", None))
            continue
        a = a[:h]
        flat = a.reshape(-1, a.shape[-1])
        zero_frac = float((flat == 0).all(axis=1).mean())
        mn, mx, me = a.min(), a.max(), a.mean()
        pc_min = ",".join("%.4g" % v for v in flat.min(0))
        pc_max = ",".join("%.4g" % v for v in flat.max(0))
        pc_mean = ",".join("%.4g" % v for v in flat.mean(0))
        const = int(mn == mx)
        stats.write("%d\t%s\t%d\t%d\t%s\t%.6g\t%.6g\t%.6g\t%.6f\t%d\t%s\t%s\t%s\t\n" % (
            idx, name, w, h, kind, mn, mx, me, zero_frac, const, pc_min, pc_max, pc_mean))
        rgb = to_rgb(a)
        if kind in ("uint", "depth"):
            vis, lo, hi = normalise(rgb)
            base = os.path.join(png_dir, "%d.png" % idx)
            img = save(vis, base)
            label2 = label + " [%.4g..%.4g]" % (lo, hi)
        elif kind == "float":
            clamped = np.clip(rgb, 0, 1)
            img = save(clamped, os.path.join(png_dir, "%d.png" % idx))
            tm = rgb / (1.0 + rgb)
            save(tm, os.path.join(png_dir, "%d_tonemapped.png" % idx))
            label2 = label + " [%.3g..%.3g]" % (mn, mx)
        else:
            img = save(rgb, os.path.join(png_dir, "%d.png" % idx))
            label2 = label + (" ZERO" if zero_frac == 1.0 else "") + (" CONST" if const else "")
        thumbs.append((label2, img))
    stats.close()
    sheet_no = 0
    for start in range(0, len(thumbs), PER_SHEET):
        chunk = thumbs[start:start + PER_SHEET]
        rows_n = (len(chunk) + COLS - 1) // COLS
        cell_h = THUMB + 28
        sheet = Image.new("RGB", (COLS * THUMB, rows_n * cell_h), (24, 24, 24))
        draw = ImageDraw.Draw(sheet)
        for i, (label, img) in enumerate(chunk):
            x = (i % COLS) * THUMB
            y = (i // COLS) * cell_h
            if img is not None:
                t = Image.fromarray(img)
                scale = min((THUMB - 4) / t.width, (THUMB - 4) / t.height)
                t = t.resize((max(1, int(t.width * scale)), max(1, int(t.height * scale))), Image.BILINEAR)
                sheet.paste(t, (x + 2, y + 2))
            draw.text((x + 2, y + THUMB), label[:36], fill=(255, 255, 0))
            draw.text((x + 2, y + THUMB + 12), label[36:72], fill=(255, 255, 0))
        sheet.save(os.path.join(dump, "sheet_%d.png" % sheet_no))
        sheet_no += 1
    print("images: %d, sheets: %d" % (len(rows), sheet_no))
    if unsupported:
        print("unsupported / unreadable:")
        for u in unsupported:
            print("  idx %d %s: %s" % u)
    return 0


sys.exit(main())

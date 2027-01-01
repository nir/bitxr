"""Which frames did the headset show? Reads the numbers that counter=1 (latency.ini) draws into the
frames from a recording made in the headset, and compares them with logs\\latency-*.csv.

  python read_counter.py recording.mp4 logs\\latency-....csv [--ffmpeg path] [--out numbers.csv]

Each image of the recording should show the frame whose turn it was. Where it shows an older one,
the frame didn't get there in time. The tables tell how often, by when the GPU finished the frame.
Needs Python with numpy, and ffmpeg (Virtual Desktop's Streamer has one)."""
import argparse, re, subprocess, sys, tempfile
import numpy as np

FFMPEG = r"C:\Program Files\Virtual Desktop Streamer\ffmpeg.exe"
ACROSS, DOWN = 10, 7  # cells; the layout is in counter.h


def sums(img):
    s = np.zeros((img.shape[0] + 1, img.shape[1] + 1))
    s[1:, 1:] = img.astype(float).cumsum(0).cumsum(1)
    return s


def mean(s, ys, xs, y0, x0, y1, x1):
    """Mean of the rectangle from (y0, x0) to (y1, x1), measured from each corner (ys, xs)."""
    a, b, c, d = (np.rint(v).astype(int) for v in (ys + y0, xs + x0, ys + y1, xs + x1))
    return (s[c, d] - s[a, d] - s[c, b] + s[a, b]) / np.maximum((c - a) * (d - b), 1)


def fit(s, ys, xs, cell):
    """How much a box with that cell size looks like the counter's outline: white margin less black frame."""
    w, h, c = ACROSS * cell, DOWN * cell, cell
    white = np.minimum(np.minimum(mean(s, ys, xs, .6 * c, .6 * c, .95 * c, w - .6 * c), mean(s, ys, xs, h - .95 * c, .6 * c, h - .6 * c, w - .6 * c)),
                       np.minimum(mean(s, ys, xs, .6 * c, .6 * c, h - .6 * c, .95 * c), mean(s, ys, xs, .6 * c, w - .95 * c, h - .6 * c, w - .6 * c)))
    black = np.maximum(np.maximum(mean(s, ys, xs, .05 * c, 0, .4 * c, w), mean(s, ys, xs, h - .4 * c, 0, h - .05 * c, w)),
                       np.maximum(mean(s, ys, xs, 0, .05 * c, h, .4 * c), mean(s, ys, xs, 0, w - .4 * c, h, w - .05 * c)))
    return white - black, white, black


def read(s, y, x, cell, white, black):
    """The number in the box at (y, x), or None."""
    rows, cols = np.mgrid[0:3, 0:8]
    v = mean(s, np.full(rows.shape, float(y)), np.full(rows.shape, float(x)), (3.25 + rows) * cell, (1.25 + cols) * cell,
             (3.75 + rows) * cell, (1.75 + cols) * cell)
    d = (v - black) / max(white - black, 1)
    if white - black < 40 or ((d > .4) & (d < .6)).any():
        return None
    word = int("".join("1" if b else "0" for b in (d < .5).ravel()), 2)
    n = word >> 4
    return n if word & 15 == (sum(n >> k for k in (0, 4, 8, 12, 16)) & 15) ^ 10 else None


def search(img, cells, y0=0, x0=0, y1=None, x1=None, step=1):
    """The best place for the box: (number or None, y, x, cell)."""
    s, best = sums(img), (-1e9,)
    for cell in cells:
        h, w = int(np.ceil(DOWN * cell)) + 1, int(np.ceil(ACROSS * cell)) + 1
        ya, xa = np.arange(y0, min(y1 if y1 is not None else 1 << 30, img.shape[0] - h), step), np.arange(x0, min(x1 if x1 is not None else 1 << 30, img.shape[1] - w), step)
        if not len(ya) or not len(xa):
            continue
        ys, xs = np.meshgrid(ya, xa, indexing="ij")
        f, wh, bl = fit(s, ys, xs, cell)
        for k in np.argsort(f, axis=None)[::-1][:5]:
            i = np.unravel_index(k, f.shape)
            n = read(s, ys[i], xs[i], cell, wh[i], bl[i])
            score = f[i] + (60 if n is not None else 0)
            if score > best[0]:
                best = (score, n, int(ys[i]), int(xs[i]), cell)
    return best[1:] if len(best) > 1 else (None, 0, 0, 0)


def images(ffmpeg, video, crop=None, every=None, limit=None):
    """(seconds, grey picture) for each image of the video."""
    vf = ([f"select=not(mod(n\\,{every}))"] if every else []) + ([f"crop={crop[2]}:{crop[3]}:{crop[0]}:{crop[1]}:exact=1"] if crop else []) + ["showinfo"]
    with tempfile.TemporaryFile() as err:
        p = subprocess.Popen([ffmpeg, "-hide_banner", "-i", video, "-an", "-vf", ",".join(vf), "-fps_mode", "passthrough"] +
                             (["-frames:v", str(limit)] if limit else []) + ["-f", "rawvideo", "-pix_fmt", "gray", "-"],
                             stdout=subprocess.PIPE, stderr=err, stdin=subprocess.DEVNULL)
        size, out = None, []
        if crop:
            size = (crop[3], crop[2])
        data = p.stdout.read() if not size else None
        if size:
            while len(b := p.stdout.read(size[0] * size[1])) == size[0] * size[1]:
                out.append(np.frombuffer(b, np.uint8).reshape(size))
        p.wait()
        err.seek(0)
        text = err.read().decode("utf-8", "replace")
    at = [float(m) for m in re.findall(r"pts_time:\s*(-?[\d.]+)", text)]
    if not at:
        sys.exit("ffmpeg could not read the video:\n" + text[-1500:])
    if data is not None:
        w, h = map(int, re.search(r"showinfo.*? s:(\d+)x(\d+)", text).groups())
        out = list(np.frombuffer(data, np.uint8).reshape(-1, h, w))
    return list(zip(at, out))


def numbers(ffmpeg, video):
    """[(seconds, number or None)]"""
    found = []
    for every in (37, 11):
        for t, img in images(ffmpeg, video, every=every, limit=12):
            # Coarsely at half the size, then closely.
            half = img[:img.shape[0] // 2 * 2, :img.shape[1] // 2 * 2].reshape(img.shape[0] // 2, 2, -1, 2).mean((1, 3))
            s, best = sums(half), []
            for cell in np.geomspace(2, 12, 40):
                ya, xa = np.arange(half.shape[0] - int(DOWN * cell) - 2), np.arange(half.shape[1] - int(ACROSS * cell) - 2)
                if len(ya) < 1 or len(xa) < 1:
                    continue
                ys, xs = np.meshgrid(ya, xa, indexing="ij")
                f = fit(s, ys, xs, cell)[0]
                i = np.unravel_index(f.argmax(), f.shape)
                best.append((f[i], int(ys[i]), int(xs[i]), cell))
            for _, y, x, cell in sorted(best, reverse=True)[:12]:  # other things on the screen may look more like it
                n, y, x, cell = search(img, 2 * cell * np.linspace(.9, 1.1, 21), max(0, 2 * y - 6), max(0, 2 * x - 6), 2 * y + 7, 2 * x + 7)
                if n is not None:
                    found.append((y, x, cell))
                    break
        if len(found) >= 4:
            break
    if not found:
        sys.exit("No counter found in the video.")
    y, x, cell = np.median(found, 0)
    print(f"counter found at x {x:.0f}, y {y:.0f}, {cell * ACROSS:.0f} x {cell * DOWN:.0f} pixels")
    pad = int(2 * cell)
    x0, y0 = max(0, int(x) - pad), max(0, int(y) - pad)
    out, yy, xx = [], int(y) - y0, int(x) - x0
    for t, img in images(ffmpeg, video, crop=(x0, y0, int(ACROSS * cell) + 2 * pad, int(DOWN * cell) + 2 * pad)):
        n, a, b, _ = search(img, [cell], max(0, yy - 2), max(0, xx - 2), yy + 3, xx + 3)  # near the last place first
        if n is None:
            n, a, b, _ = search(img, cell * np.array([.97, 1, 1.03]))
        if n is not None:
            yy, xx = a, b
        out.append((t, n))
    return out


def main():
    a = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    a.add_argument("video")
    a.add_argument("csv")
    a.add_argument("--ffmpeg", default=FFMPEG)
    a.add_argument("--out", help="also writes what each image showed to this file")
    a = a.parse_args()

    with open(a.csv) as f:
        col = {n: i for i, n in enumerate(f.readline().strip().split(","))}
    if "counter" not in col:
        sys.exit("That csv has no counter column: made before the counter was added.")
    log = np.genfromtxt(a.csv, delimiter=",", skip_header=1, invalid_raise=False)
    log = log[np.isfinite(log[:, col["counter"]]) & (log[:, col["counter"]] > 0)]
    number = log[:, col["counter"]].astype(int)
    row = {n: i for i, n in enumerate(number)}
    answer = log[:, col["seconds"]] * 1000 - log[:, col["reached_runtime_after_answer_ms"]]  # ms, the PC's clock
    gpu = log[:, col["gpu_done_after_answer_ms"]]
    before_display = log[:, col["runtime_ms"]] - gpu  # the GPU's end until the predicted display time
    period = float(np.median(np.diff(answer)))

    seen = numbers(a.ffmpeg, a.video)
    good = [(t * 1000, row[n]) for t, n in seen if n is not None and n in row]
    gaps = np.diff([t for t, _ in seen]) * 1000
    print(f"{len(seen)} images, one every {np.median(gaps):.1f} ms; number read in {sum(n is not None for _, n in seen)}, {len(good)} of them in the log")
    if len(good) < 50:
        sys.exit("Too few to go on.")
    t, k = np.array([g[0] for g in good]), np.array([g[1] for g in good])
    # When a frame shows up that the GPU finished early, after its answer, on the PC's clock: followed over 2 s,
    # because Virtual Desktop moves its answers against the headset's refresh. Not where nearly all frames are late.
    offset = t - answer[k]
    offset -= np.median(offset)
    base = np.full(len(t), np.nan)
    for i, (lo, hi) in enumerate(zip(np.searchsorted(t, t - 1000), np.searchsorted(t, t + 1000))):
        early = offset[lo:hi][gpu[k[lo:hi]] < 9]
        if len(early) >= max(8, .15 * (hi - lo)):
            m = np.median(early)
            if np.mean(abs(early - m) < .55 * period) > .85:
                base[i] = m
    due = answer[k] + offset - base  # the answer of the frame whose turn it was
    at = np.clip(np.searchsorted(answer, due), 1, len(answer) - 1)
    at -= (due - answer[at - 1]) < (answer[at] - due)
    ok = np.isfinite(base) & (abs(answer[at] - due) < .55 * period)
    behind = number[at] - number[k]
    if ok.sum() < 50:
        sys.exit("Too few images with early frames around them to compare with.")
    print(f"{ok.sum()} images compared with the frame whose turn it was: {100 * np.mean(behind[ok] == 0):.1f}% showed it, "
          f"{100 * np.mean(behind[ok] == 1):.1f}% the one before, {100 * np.mean(behind[ok] > 1):.1f}% an older one, {100 * np.mean(behind[ok] < 0):.1f}% a newer one")
    last = gpu[at] - base  # against the headset's refresh instead of the answer
    steps = np.arange(-5, 40, .5)
    half = [c for c in steps if (i := ok & (last >= c - 1) & (last < c + 1)).sum() >= 5 and np.mean(behind[i] > 0) > .5]
    if half:
        print(f"half of the frames are too late from {half[0]:.1f} ms after the answer; that moved with the answers, by "
              f"{np.percentile(base[ok], 2):+.1f} to {np.percentile(base[ok], 98):+.1f} ms")
    shifted = np.full(len(log), np.nan)
    shifted[at[ok]] = last[ok]
    for name, v in (("the GPU finished, ms after xrWaitFrame's answer", gpu), ("the same, with the answers' movement taken out", shifted), ("the GPU finished, ms before the predicted display time", before_display)):
        print(f"\n{name}\n{'from':>6} {'to':>5} {'images':>7} {'shown in time':>14} {'older shown':>12}")
        x = v[at]
        lo, hi = np.nanpercentile(x[ok], [.1, 99.9])
        for b in np.arange(np.floor(lo / 2) * 2, hi, 2):
            i = ok & (x >= b) & (x < b + 2)
            if i.sum() >= 5:
                print(f"{b:6.0f} {b + 2:5.0f} {i.sum():7d} {100 * np.mean(behind[i] <= 0):13.0f}% {100 * np.mean(behind[i] > 0):11.0f}%")
    if a.out:
        with open(a.out, "w") as f:
            f.write("video_ms,shown,due,gpu_done_after_answer_ms_of_due\n")
            for i in range(len(t)):
                f.write(f"{t[i]:.2f},{number[k[i]]},{number[at[i]] if ok[i] else ''},{gpu[at[i]]:.2f}\n")


if __name__ == "__main__":
    main()

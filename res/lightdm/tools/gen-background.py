#!/usr/bin/env python3
# Generate the LikeOS login-screen background ("LikeOS Satin").
#
# A calm night-blue field with layered sheets of satin rising across its
# lower half from the left: each sheet catches the light along its upper
# edge -- a fine bright rim, then a sheen falling off into the body -- and
# casts a soft contact shadow on the one behind, so the stack has depth.
# Everything is computed analytically in linear light (no source images,
# no photographs, no third-party artwork), tone mapped, then finished with
# a fine film grain that also dithers the gradients so they do not band on
# 8-bit panels.
#
# Outputs (in --out, default ../theme/likeos/img next to this script):
#   background-3840.jpg       3840x2160, the lock view on large screens
#   background-1920.jpg       1920x1080, the lock view up to 2560 px wide
#   background-blur.jpg       1920x1080, blurred and dimmed, the sign-in view
#
# Requirements: Python 3, numpy, Pillow (tested with numpy 2.x, Pillow 10).
# The output is fully reproducible: the same --seed gives the same files.
#
#   python3 gen-background.py [--out DIR] [--seed N] [--preview]
#
# --preview renders preview.jpg at 1920x1080 only (fast, for design
# iterations) into --out, or the current directory.
#
# Copyright (C) 2026 The LikeOS Project

import argparse
import math
import os

import numpy as np
from PIL import Image

# --- palette (sRGB hex; the LikeOS shell and accent blues) --------------------

PAL = {
    "night_top": "#02040b",
    "night_bottom": "#070f2b",
    "deep_glow": "#12348c",
    "violet_glow": "#2e2378",
    "blue": "#2f66ff",       # near the LikeOS accent highlight #3b74f0
    "cyan": "#43c8ff",
    "ice": "#bfeaff",
    "indigo": "#5b4cf0",
    "violet": "#8a5cff",
    "accent": "#2a5bd7",     # the LikeOS accent fill
}


def hex_lin(h):
    """sRGB hex -> linear-light float triple."""
    h = h.lstrip("#")
    c = np.array([int(h[i:i + 2], 16) / 255.0 for i in (0, 2, 4)],
                 dtype=np.float32)
    return np.where(c <= 0.04045, c / 12.92,
                    ((c + 0.055) / 1.055) ** 2.4).astype(np.float32)


def lin_srgb(x):
    x = np.clip(x, 0.0, 1.0)
    return np.where(x <= 0.0031308, x * 12.92,
                    1.055 * np.power(x, 1 / 2.4) - 0.055)


def smoothstep(e0, e1, x):
    t = np.clip((x - e0) / (e1 - e0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


# --- blur helpers (separable Gaussian on a small image) -----------------------

def gauss_kernel(sigma):
    r = max(1, int(math.ceil(sigma * 3)))
    k = np.exp(-0.5 * (np.arange(-r, r + 1) / sigma) ** 2)
    return (k / k.sum()).astype(np.float32), r


def blur2d(img, sigma):
    """Gaussian blur of an (h, w) or (h, w, c) float array, edge-clamped."""
    k, r = gauss_kernel(sigma)
    out = img
    for axis in (0, 1):
        pad = [(0, 0)] * out.ndim
        pad[axis] = (r, r)
        p = np.pad(out, pad, mode="edge")
        acc = np.zeros_like(out)
        n = out.shape[axis]
        for i, kv in enumerate(k):
            sl = [slice(None)] * out.ndim
            sl[axis] = slice(i, i + n)
            acc += kv * p[tuple(sl)]
        out = acc
    return out


def resize_f(arr, w, h):
    """Resize a float (h, w, 3) array with Pillow's bicubic filter."""
    chans = [np.asarray(Image.fromarray(arr[..., c], mode="F")
                        .resize((w, h), Image.BICUBIC)) for c in range(3)]
    return np.stack(chans, axis=-1)


def box_down(arr, f):
    h, w = arr.shape[0] // f, arr.shape[1] // f
    a = arr[:h * f, :w * f]
    return a.reshape(h, f, w, f, -1).mean(axis=(1, 3))


# --- the scene ------------------------------------------------------------------

class Sheet:
    """A wide band of smooth satin crossing the screen, seen from the front.

    Lengths are in screen heights (y in 0..1 downwards, x in 0..aspect).  The
    band's upper edge is top(x) and its thickness thick(x); across it,
    t = 0 at the upper edge to 1 at the lower one.  Light grazes the upper
    edge, so the sheet is brightest just below it -- a fine bright rim, then
    the sheen falling off into the body -- and the lower edge dissolves.
    Along its length the light runs in a broad pool around `light'.
    """

    def __init__(self, top, thick, col_hi, col_lo, opacity, rim, sheen,
                 light, aa=0.0012, occlusion=0.30):
        self.top, self.thick = top, thick
        self.col_hi, self.col_lo = col_hi, col_lo
        self.opacity, self.rim, self.sheen = opacity, rim, sheen
        self.light = light          # (x, width) of the pool of light
        self.aa = aa
        self.occlusion = occlusion  # darkening of what lies just above it


def render_sheet(sh, X, Y, img, glow):
    """Composite sheet `sh' over `img' (linear light); add its rim to `glow'."""
    top = sh.top(X)
    th = np.maximum(sh.thick(X), 1e-3)
    d = Y - top                                   # below the upper edge
    t = d / th

    # Contact shadow on what is behind, in a narrow strip above the edge:
    # this is what separates the layers and gives the stack its depth.
    above = np.clip(-d, 0.0, None)
    occl = sh.occlusion * np.exp(-above / 0.020) * (d < 0)
    img *= (1.0 - occl)[..., None]

    inside = smoothstep(-sh.aa, sh.aa, d) * \
        (1.0 - smoothstep(0.55, 1.0, t))          # soft lower edge
    lx, lw = sh.light
    pool = 0.35 + 0.65 * np.exp(-0.5 * ((X - lx) / lw) ** 2)

    tt = np.clip(t, 0.0, 1.0)[..., None]
    body = sh.col_hi * (1 - tt) + sh.col_lo * tt
    shade = (0.10 + 0.90 * np.exp(-np.clip(t, 0, None) * 4.0)) * pool
    rim = sh.rim * np.exp(-0.5 * (np.clip(d, 0, None) / 0.0016) ** 2) \
        * pool * (d >= -sh.aa)
    sheen = sh.sheen * np.exp(-0.5 * ((t - 0.10) / 0.07) ** 2) * pool

    colour = body * (shade + sheen)[..., None]
    a = (sh.opacity * inside)[..., None]
    img *= (1.0 - a)
    img += a * colour
    hi = (rim * inside)[..., None] * sh.col_hi
    img += hi
    glow += hi


def scene(W, H, seed):
    aspect = W / H
    A = aspect
    ys = (np.arange(H, dtype=np.float32) + 0.5) / H
    xs = (np.arange(W, dtype=np.float32) + 0.5) / H
    X, Y = np.meshgrid(xs, ys)

    # Base: a calm night-blue field, lighter towards the lower right where
    # the sheets catch the light, and a broad cool glow behind them.
    top, bot = hex_lin(PAL["night_top"]), hex_lin(PAL["night_bottom"])
    v = smoothstep(0.0, 1.0, Y)[..., None]
    img = top * (1 - v) + bot * v

    def glow(cx, cy, rx, ry, colour, k):
        d2 = ((X - cx) / rx) ** 2 + ((Y - cy) / ry) ** 2
        return np.exp(-d2)[..., None] * hex_lin(colour) * k

    img += glow(A * 0.78, 0.95, 1.10, 0.55, PAL["deep_glow"], 0.55)
    img += glow(A * 0.10, 1.05, 0.85, 0.45, PAL["violet_glow"], 0.45)
    img += glow(A * 0.55, 0.62, 0.70, 0.22, PAL["accent"], 0.05)

    light = np.zeros_like(img)
    X = X.astype(np.float64)
    Y = Y.astype(np.float64)

    def wave(x, base, slope, parts):
        y = base + slope * (x / A)
        for amp, k, ph in parts:
            y = y + amp * np.sin(k * x + ph)
        return y

    # Back to front.  Every edge rises gently from the lower left towards
    # the right, so the upper half -- the clock -- stays quiet.
    sheets = [
        Sheet(top=lambda x: wave(x, 0.62, -0.10, [(0.090, 0.80, 0.2),
                                                  (0.018, 2.6, 1.9)]),
              thick=lambda x: 0.36 + 0.06 * np.sin(0.8 * x + 1.0),
              col_hi=hex_lin(PAL["indigo"]) * 0.7 + hex_lin(PAL["blue"]) * 0.3,
              col_lo=hex_lin(PAL["night_bottom"]),
              opacity=0.50, rim=0.10, sheen=0.22,
              light=(A * 0.34, 0.50), aa=0.003, occlusion=0.22),
        Sheet(top=lambda x: wave(x, 0.74, -0.12, [(0.100, 0.85, 1.2),
                                                  (0.015, 2.4, 0.3)]),
              thick=lambda x: 0.32 + 0.06 * np.sin(1.0 * x + 2.2),
              col_hi=hex_lin(PAL["blue"]), col_lo=hex_lin(PAL["night_bottom"]),
              opacity=0.80, rim=0.30, sheen=0.32,
              light=(A * 0.56, 0.48), aa=0.002, occlusion=0.32),
        Sheet(top=lambda x: wave(x, 0.92, -0.34, [(0.130, 0.70, 3.2),
                                                  (0.016, 2.1, 1.2)]),
              thick=lambda x: 0.30 + 0.05 * np.sin(1.2 * x + 0.4),
              col_hi=hex_lin(PAL["cyan"]), col_lo=hex_lin(PAL["accent"]),
              opacity=0.88, rim=0.60, sheen=0.38,
              light=(A * 0.74, 0.40), aa=0.0012, occlusion=0.38),
        Sheet(top=lambda x: wave(x, 1.06, -0.30, [(0.090, 0.90, 4.6),
                                                  (0.012, 3.0, 2.6)]),
              thick=lambda x: 0.24 + 0.04 * np.sin(1.6 * x + 3.0),
              col_hi=hex_lin(PAL["blue"]), col_lo=hex_lin(PAL["night_bottom"]),
              opacity=0.92, rim=0.45, sheen=0.30,
              light=(A * 0.90, 0.34), aa=0.0012, occlusion=0.36),
    ]
    for sh in sheets:
        render_sheet(sh, X, Y, img, light)

    # Bloom: the rims' light, widely blurred.
    f = 8
    small = box_down(light, f)
    bloom = blur2d(small, sigma=H / f * 0.012)
    bloom2 = blur2d(small, sigma=H / f * 0.060)
    img += resize_f(bloom, W, H) * 1.4 + resize_f(bloom2, W, H) * 1.6

    # Vignette.
    vx = (X / aspect - 0.5) * 2
    vy = (Y - 0.5) * 2
    vig = 1.0 - 0.40 * smoothstep(0.35, 1.45, np.sqrt(vx * vx * 0.8 + vy * vy))
    img *= vig[..., None].astype(np.float32)
    return img.astype(np.float32)


def tonemap(img):
    # A soft shoulder so the folds never clip to flat white.
    return 1.0 - np.exp(-img * 1.0)


def finish(lin, seed, grain=1.0):
    """Linear -> 8-bit sRGB with film grain used as the dither."""
    rng = np.random.default_rng(seed)
    s = lin_srgb(tonemap(lin)) * 255.0
    h, w = s.shape[:2]
    mono = rng.normal(0.0, 1.1 * grain, (h, w, 1)).astype(np.float32)
    chroma = rng.normal(0.0, 0.30 * grain, (h, w, 3)).astype(np.float32)
    # Grain is strongest in the mid-darks, where film shows it most and
    # where 8-bit gradients band.
    s = s + mono + chroma
    return np.clip(np.rint(s), 0, 255).astype(np.uint8)


def save(arr, path, q):
    Image.fromarray(arr, "RGB").save(path, "JPEG", quality=q, subsampling=0,
                                     optimize=True, progressive=True)
    print(f"{path}: {os.path.getsize(path) // 1024} KiB")


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    ap = argparse.ArgumentParser()
    ap.add_argument("--out", default=None)
    ap.add_argument("--seed", type=int, default=2026)
    ap.add_argument("--preview", action="store_true")
    a = ap.parse_args()
    if a.out is None:
        a.out = os.getcwd() if a.preview else \
            os.path.join(here, "..", "theme", "likeos", "img")
    os.makedirs(a.out, exist_ok=True)

    if a.preview:
        lin = scene(1920, 1080, a.seed)
        save(finish(lin, a.seed), os.path.join(a.out, "preview.jpg"), 92)
        return

    lin = scene(3840, 2160, a.seed)
    save(finish(lin, a.seed), os.path.join(a.out, "background-3840.jpg"), 92)

    # 1920 derivative: downsample in linear light (no moire), regrain.
    small = box_down(lin, 2)
    save(finish(small, a.seed + 1),
         os.path.join(a.out, "background-1920.jpg"), 93)

    # Sign-in backdrop: heavily blurred and dimmed, so the card and its
    # text sit on a calm field.  Pre-blurred because the greeter also runs
    # on software rendering, where a live CSS blur is expensive.
    del lin
    quarter = box_down(small, 4)                  # 480x270
    soft = blur2d(quarter, sigma=270 * 0.024)
    soft = resize_f(soft, 1920, 1080)
    lum = soft.mean(axis=-1, keepdims=True)
    soft = np.maximum(lum + (soft - lum) * 1.12, 0) * 0.74   # richer, dimmer
    save(finish(soft, a.seed + 2, grain=0.9),
         os.path.join(a.out, "background-blur.jpg"), 93)


if __name__ == "__main__":
    main()

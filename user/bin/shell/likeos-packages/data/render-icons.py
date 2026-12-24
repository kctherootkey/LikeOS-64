#!/usr/bin/env python3
# LikeOS -- package programs: rasterize the application icons.
#
# LikeOS has no SVG loader at run time, so the icons are installed as PNG
# files, written by this script on the build host from the drawings next to
# it (draw-svg.py makes those) and committed: the ones named -16 for 16 to
# 24 pixels, the others for 32 and up.  Needs Python 3 with PyGObject
# (GdkPixbuf 2.0 with its SVG loader); nothing here runs on LikeOS.
#
# Usage: render-icons.py   (writes data/icons/<size>/<name>.png)
#
# Copyright (C) 2026 The LikeOS Project

import os

import gi
gi.require_version('GdkPixbuf', '2.0')
from gi.repository import GdkPixbuf  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
SIZES = [16, 22, 24, 32, 48, 64, 96, 128, 256]
NAMES = ['likeos-package-installer', 'likeos-application-manager',
         'likeos-package']

for size in SIZES:
    out = os.path.join(HERE, 'icons', '%dx%d' % (size, size))
    os.makedirs(out, exist_ok=True)
    for name in NAMES:
        src = os.path.join(HERE, name + ('-16' if size <= 24 else '') + '.svg')
        pb = GdkPixbuf.Pixbuf.new_from_file_at_scale(src, size, size, True)
        pb.savev(os.path.join(out, name + '.png'), 'png', [], [])

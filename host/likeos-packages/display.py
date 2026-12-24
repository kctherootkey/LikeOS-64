#!/usr/bin/env python3
"""
display.py COMMAND [ARGUMENT...] - run a GTK program that nobody sees

GTK's own display server for browsers, broadwayd (it comes with GTK 3's
tools), is the display; no browser is connected to it.  Its sockets are named
in a directory of their own, and it ends with the command, whose exit status
is passed on.

Copyright (C) 2026 The LikeOS Project
"""

import os
import subprocess
import sys
import tempfile

with tempfile.TemporaryDirectory(prefix="pk-") as d:
    env = dict(os.environ, XDG_RUNTIME_DIR=d, GDK_BACKEND="broadway",
               BROADWAY_DISPLAY=":5", NO_AT_BRIDGE="1",
               GSETTINGS_BACKEND="memory")
    for name in ("DISPLAY", "WAYLAND_DISPLAY", "DBUS_SESSION_BUS_ADDRESS"):
        env.pop(name, None)
    server = subprocess.Popen(["broadwayd", "-u", d + "/http", ":5"], env=env,
                              stdout=subprocess.PIPE)
    try:
        # "Listening on ...", or the end.
        if not server.stdout.readline():
            sys.exit("broadwayd does not start")
        status = subprocess.run(sys.argv[1:], env=env).returncode
    finally:
        server.terminate()
        server.wait()
sys.exit(status if status >= 0 else 128 - status)

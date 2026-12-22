#!/bin/sh
# chromium - start the Chromium web browser.
#
# Installed as /usr/bin/chromium; the browser itself is /usr/lib/chromium/
# chrome, with its resources beside it.  The desktop entry, the menus and a
# shell all start it through this script, in a LightDM session and in a
# startx session alike: both run /etc/X11/xinit/xinitrc, which decides GPU or
# software rendering for every client (LIBGL_ALWAYS_SOFTWARE), so nothing
# here depends on how the session was started.
#
# The profile is the user's own, Chromium's default: ~/.config/chromium, and
# the cache in ~/.cache/chromium (or under $XDG_CONFIG_HOME and
# $XDG_CACHE_HOME when they are set).
#
# The options, and why:
#
#   --no-sandbox
#       Chromium's sandbox needs kernel features LikeOS does not offer yet
#       (user namespaces, seccomp-bpf); without this option the browser
#       refuses to start.  The pages still run in their own processes.
#
#   --use-gl=angle --use-angle=gl-egl
#       The GPU process draws through ANGLE on top of the system's OpenGL,
#       reached through EGL rather than GLX (Mesa: iris on Intel, svga in
#       VMware and VirtualBox with 3D).  Through EGL a decoded VA-API frame is
#       imported as a dma-buf and drawn without a copy (zero-copy video).  No
#       Vulkan driver exists on LikeOS, so ANGLE's Vulkan back end is never
#       asked for.  Where the session has no 3D (LIBGL_ALWAYS_SOFTWARE, Mesa
#       renders with llvmpipe) Chromium's own GPU list turns the GPU features
#       off and it draws on the CPU: WebGL and WebGPU are then unavailable.
#       That is deliberate; --enable-unsafe-swiftshader is not passed.
#
#   --enable-features=AcceleratedVideoDecoder,AcceleratedVideoDecodeLinuxGL,
#                     AcceleratedVideoEncoder
#       Video through VA-API (the iHD and i965 drivers on Intel): decoding,
#       and encoding for video calls, which is off by default.
#
#   --no-first-run
#       A new user's first start opens the browser window right away, not
#       the welcome window before it.  Chromium's own prompts on later starts
#       (default browser, "What's new", tips) stay away as well.
#
# More options: put them in CHROMIUM_FLAGS, or add them to the command line.
#
# Copyright (C) 2026 The LikeOS Project

CHROME=/usr/lib/chromium/chrome

if [ ! -x "$CHROME" ]; then
	echo "chromium: $CHROME is not installed" >&2
	exit 127
fi

# The desktop entry Chromium names when it asks xdg-settings whether it is
# the default browser, or makes itself the default; also the name of its
# windows' class (WM_CLASS "chromium"), which the taskbar matches to the
# entry.
CHROME_DESKTOP=chromium.desktop
# What Chromium runs to start itself again (Relaunch after a change in
# chrome://flags, chrome://restart): this script, so the options above are
# kept.
CHROME_WRAPPER=/usr/bin/chromium
export CHROME_DESKTOP CHROME_WRAPPER

# CHROMIUM_FLAGS is split into options at blanks, but a pattern in it (an
# option value with "*" or "?") is passed on as written, not matched
# against the file names of the current directory.
set -f
# shellcheck disable=SC2086 # CHROMIUM_FLAGS is a list of options.
exec "$CHROME" \
	--no-sandbox \
	--use-gl=angle --use-angle=gl-egl \
	--enable-features=AcceleratedVideoDecoder,AcceleratedVideoDecodeLinuxGL,AcceleratedVideoEncoder \
	--no-first-run \
	${CHROMIUM_FLAGS:-} "$@"

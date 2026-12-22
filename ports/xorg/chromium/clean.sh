#!/bin/sh
# Remove the Chromium tree's build state.
#
# The X.Org port's clean.sh does the work; this only says which manifest to
# read.  See ../build.sh for why the ports share one set of scripts.
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
exec env LIKEOS_PORT_DIR="$here" "$here/../clean.sh" "$@"

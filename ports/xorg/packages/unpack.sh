#!/bin/sh
# Unpack those tarballs into predictable directory names, and patch them.
#
# The X.Org port's unpack.sh does the work; this only says which manifest to read.
#
# Usage:  ./unpack.sh [package ...]      (no arguments = everything)
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
exec env LIKEOS_PORT_DIR="$here" "$here/../unpack.sh" "$@"

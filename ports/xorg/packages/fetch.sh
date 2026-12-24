#!/bin/sh
# Fetch the source tarballs of the package-only ports.
#
# The X.Org port's fetch.sh does the work; this only says which manifest to read.
#
# Usage:  ./fetch.sh [package ...]      (no arguments = everything)
#
# Copyright (C) 2026 The LikeOS Project

here=$(cd "$(dirname "$0")" && pwd)
exec env LIKEOS_PORT_DIR="$here" "$here/../fetch.sh" "$@"

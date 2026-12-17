#!/bin/sh
# Host check of the luakit theme (res/xorg/gtk3/luakit-theme.lua): every
# text colour on what luakit draws it on reaches 4.5:1 under every CDE
# palette (host/test-luakit-theme.lua, run in Lua 5.1), and Classic gives
# the same table as the theme file of the last commit.  Run from the
# repository root.
#
# Copyright (C) 2026 The LikeOS Project

set -e

LUA=$(command -v lua5.1 || command -v lua) || { echo "SKIP: no lua"; exit 0; }
THEME=res/xorg/gtk3/luakit-theme.lua
OUT=${TMPDIR:-/tmp}/likeos-luakit-theme-test.$$
mkdir -p "$OUT"
trap 'rm -rf "$OUT"' EXIT

fail=0
"$LUA" host/test-luakit-theme.lua "$THEME" res/xorg/themes/cde || fail=1

# Classic, value for value, as committed (the CDE part read no theme.conf).
dump='
io.open = (function (o) return function (p, m)
    if p:match("^/etc/") or p:match("^/usr/share/") then return nil end
    return o(p, m) end end)(io.open)
local function walk(t, pre)
    local keys = {}
    for k in pairs(t) do keys[#keys + 1] = k end
    table.sort(keys)
    for _, k in ipairs(keys) do
        local v = t[k]
        if type(v) == "table" then walk(v, pre .. k .. ".")
        else print(pre .. k .. "=" .. tostring(v)) end
    end
end
walk(dofile(arg[1]), "")'
if git show HEAD:"$THEME" > "$OUT/head.lua" 2>/dev/null; then
	"$LUA" -e "arg = { [[$THEME]] }; $dump" > "$OUT/now.txt" 2>&1
	"$LUA" -e "arg = { [[$OUT/head.lua]] }; $dump" > "$OUT/head.txt" 2>&1
	if cmp -s "$OUT/head.txt" "$OUT/now.txt" && [ -s "$OUT/now.txt" ]; then
		echo "PASS Classic table identical to the committed theme"
	else
		echo "FAIL Classic table differs from the committed theme"
		diff "$OUT/head.txt" "$OUT/now.txt" || true
		fail=1
	fi
else
	echo "SKIP Classic comparison: no committed theme file"
fi

[ $fail = 0 ] && echo "all passed" || echo "FAILURES"
exit $fail

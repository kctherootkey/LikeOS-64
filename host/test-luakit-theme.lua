-------------------------------------------------------------------------------
-- Host check of the luakit theme (res/xorg/gtk3/luakit-theme.lua): the file
-- is run in plain Lua 5.1, with its paths (/etc/likeos/theme.conf and
-- /usr/share/likeos/themes/cde/) sent to a test directory, once for Classic
-- and once for every CDE palette.  The theme table it returns is looked up
-- the way luakit looks it up (a missing "a_b_c" falls back to "b_c", then
-- "c"), and every pair of a text colour and the background luakit draws it
-- on is measured: under CDE each must reach a contrast of 4.5:1.  Classic is
-- printed for information.
--
--   lua5.1 host/test-luakit-theme.lua THEME.LUA CDE_DIR
--
-- Prints PASS/FAIL lines; exits 1 on any failure.
--
-- Copyright (C) 2026 The LikeOS Project
-------------------------------------------------------------------------------

local theme_path, cde_dir = arg[1], arg[2]
local conf_text -- what /etc/likeos/theme.conf holds now; nil: no file

local real_open = io.open
io.open = function (path, mode)
    if path == "/etc/likeos/theme.conf" then
        if not conf_text then return nil end
        local t = conf_text
        return {
            read = function () return t end,
            close = function () end,
        }
    end
    local rest = path:match("^/usr/share/likeos/themes/cde/(.*)$")
    if rest then return real_open(cde_dir .. "/" .. rest, mode) end
    if path:match("^/usr/share/") then return nil end
    return real_open(path, mode)
end

-- luakit's lookup of theme keys (lousy/theme.lua).
local function index(t, k)
    local v = rawget(t, k)
    if v then return v end
    if string.find(k, "_") then
        return index(t, string.sub(k, string.find(k, "_") + 1, -1))
    end
end

local function load_theme()
    local th = dofile(theme_path)
    local merged = { fg = "#fff", bg = "#000", font = "9px monospace" }
    for k, v in pairs(th) do merged[k] = v end
    return setmetatable(merged, { __index = index })
end

local function rgb(hex)
    return tonumber(hex:sub(2, 3), 16), tonumber(hex:sub(4, 5), 16),
           tonumber(hex:sub(6, 7), 16)
end

local function luminance(c)
    local function lin(x)
        x = x / 255
        return x <= 0.03928 and x / 12.92 or ((x + 0.055) / 1.055) ^ 2.4
    end
    local r, g, b = rgb(c)
    return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b)
end

local function contrast(a, b)
    local la, lb = luminance(a), luminance(b)
    if la < lb then la, lb = lb, la end
    return (la + 0.05) / (lb + 0.05)
end

local function opaque(c)
    return type(c) == "string" and c:match("^#%x%x%x%x%x%x$") ~= nil
end

-- Every text colour and what it is drawn on, as luakit's own code pairs
-- them (window.lua, lousy/widget/*.lua, menu.lua, follow, proxy, styles,
-- userscripts, downloads, gopher).
local function pairs_of(t)
    local p = {}
    local function add(what, fg, bg) p[#p + 1] = { what, fg, bg } end
    -- The input entry is see-through when ibar_bg is: then it shows the
    -- background its row was given (ok, or error while following).
    local function input_on(row_bg)
        return opaque(t.ibar_bg) and t.ibar_bg or row_bg
    end
    local function input_bg_on(row_bg)
        return opaque(t.input_ibar_bg) and t.input_ibar_bg or row_bg
    end

    add("command line: prompt", t.ok.fg, t.ok.bg)
    add("command line: input (set_input)", t.ibar_fg, input_on(t.ok.bg))
    add("command line: input (window theme)", t.input_ibar_fg, input_bg_on(t.ok.bg))
    add("command line: prompt (window theme)", t.prompt_ibar_fg, t.ok.bg)
    add("follow/search: ok", t.ok.fg, input_on(t.ok.bg))
    add("follow/search: error", t.error.fg, input_on(t.error.bg))
    add("follow/search: error prompt", t.error.fg, t.error.bg)
    add("warn pairing", t.warn.fg, t.warn.bg)
    add("notification", t.notif_fg, t.notif_bg)
    add("warning", t.warning_fg, t.warning_bg)
    add("error", t.error_fg, t.error_bg)

    for _, k in ipairs({ "sbar_fg", "uri_sbar_fg", "sbar_loaded_fg",
                         "buf_sbar_fg", "ssl_sbar_fg", "tabi_sbar_fg",
                         "hist_sbar_fg", "scroll_sbar_fg", "downloads_sbar_fg",
                         "proxyi_sbar_fg", "sbar_notif_fg", "sbar_zoom_fg",
                         "trust_fg", "notrust_fg" }) do
        add("status bar: " .. k, t[k], t.sbar_bg)
    end
    add("download bar", t.dbar_fg, t.dbar_bg)
    add("download bar: error", t.dbar_error_fg, t.dbar_bg)

    for _, bg in ipairs({ "tab_bg", "tab_hover_bg", "private_tab_bg" }) do
        add("tab: tab_fg on " .. bg, t.tab_fg, t[bg])
        add("tab: tab_ntheme on " .. bg, t.tab_ntheme, t[bg])
        add("tab: tab_loading_fg on " .. bg, t.tab_loading_fg, t[bg])
    end
    for _, bg in ipairs({ "tab_selected_bg", "selected_private_tab_bg" }) do
        add("tab: tab_selected_fg on " .. bg, t.tab_selected_fg, t[bg])
        add("tab: selected_ntheme on " .. bg, t.selected_ntheme, t[bg])
        add("tab: tab_loading_fg on " .. bg, t.tab_loading_fg, t[bg])
        add("tab: tab_trust_fg on " .. bg, t.tab_trust_fg, t[bg])
        add("tab: tab_notrust_fg on " .. bg, t.tab_notrust_fg, t[bg])
    end

    add("menu", t.menu_fg, t.menu_bg)
    add("menu: selected row", t.menu_selected_fg, t.menu_selected_bg)
    add("menu: title, first column", t.menu_primary_title_fg, t.menu_title_bg)
    add("menu: title, other columns", t.menu_secondary_title_fg, t.menu_title_bg)
    add("menu: disabled", t.menu_disabled_fg, t.menu_disabled_bg)
    add("menu: enabled", t.menu_enabled_fg, t.menu_enabled_bg)
    add("menu: active", t.menu_active_fg, t.menu_active_bg)
    add("menu: active proxy", t.proxy_active_menu_fg, t.proxy_active_menu_bg)
    add("menu: inactive proxy", t.proxy_inactive_menu_fg, t.proxy_inactive_menu_bg)

    add("follow hint label", t.hint_fg, t.hint_bg)
    add("gopher page", t.gopher_light.fg, t.gopher_light.bg)
    add("gopher page: link", t.gopher_light.link, t.gopher_light.bg)
    add("gopher dark page", t.gopher_dark.fg, t.gopher_dark.bg)
    add("gopher dark page: link", t.gopher_dark.link, t.gopher_dark.bg)
    return p
end

local failed = 0

local function measure(label, t, enforce)
    local worst, worst_what = 99, nil
    for _, e in ipairs(pairs_of(t)) do
        local what, fg, bg = e[1], e[2], e[3]
        if not (opaque(fg) and opaque(bg)) then
            print(string.format("FAIL %s: %s: not a colour pair (%s on %s)",
                                label, what, tostring(fg), tostring(bg)))
            failed = failed + 1
        else
            local k = contrast(fg, bg)
            if k < worst then worst, worst_what = k, what end
            if enforce and k < 4.5 then
                print(string.format("FAIL %s: %s: %s on %s = %.2f:1",
                                    label, what, fg, bg, k))
                failed = failed + 1
            elseif not enforce and k < 4.5 then
                print(string.format("INFO %s: %s: %s on %s = %.2f:1",
                                    label, what, fg, bg, k))
            end
        end
    end
    print(string.format("%s %s: lowest %.2f:1 (%s)",
                        enforce and (worst >= 4.5 and "PASS" or "FAIL") or "INFO",
                        label, worst, worst_what or "-"))
end

conf_text = nil
local classic = load_theme()
measure("classic", classic, false)
local ids = {}
for line in real_open(cde_dir .. "/palettes.list"):lines() do
    local id = line:match("^%s*([%w_-]+)")
    if id then ids[#ids + 1] = id end
end
for _, id in ipairs(ids) do
    conf_text = "theme=cde\npalette=" .. id .. "\n"
    local t = load_theme()
    if t.font == classic.font then
        print("FAIL cde " .. id .. ": the palette was not taken")
        failed = failed + 1
    end
    measure("cde " .. id, t, true)
end
conf_text = "theme=classic\n"
local back = load_theme()
local same = true
for k, v in pairs(classic) do
    if type(v) ~= "table" and back[k] ~= v then same = false end
end
print((same and "PASS" or "FAIL") .. " theme=classic gives the Classic table")
if not same then failed = failed + 1 end

print(failed == 0 and "all passed" or "FAILURES: " .. failed)
os.exit(failed == 0 and 0 or 1)

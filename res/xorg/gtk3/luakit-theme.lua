-------------------------------------------------------------------------------
-- LikeOS luakit theme: the LikeOS light palette, to match the rest of the
-- desktop (the GTK theme and the window titles).
--
-- Installed as /etc/xdg/luakit/theme.lua, over the upstream default (white on
-- black).  A user's own ~/.config/luakit/theme.lua still wins.
--
-- The tab strip is the title-row colour #eef2f9, the status bar the window
-- colour #f5f7fb, and the selected tab white, joined to the page; text is
-- #141a24 with #586174 for secondary text, completion lists use the list
-- selection blue #dce7fd, and the LikeOS blue marks progress, links and
-- follow-mode hints.  The interface font is Selawik at 12 px (9 points).
--
-- With the LikeOS CDE desktop (theme=cde in /etc/likeos/theme.conf) the
-- chrome takes its colours from the chosen CDE palette instead
-- (/usr/share/likeos/themes/cde/palettes/<id>.conf): the bars in the window
-- colour, tabs a shade darker with the selected one in the window colour,
-- the command line, messages and completion lists in the text colour (a
-- Motif text field) with the select colour marking the chosen row,
-- follow-mode hints in the active colour, and DejaVu Serif for the
-- interface font.  Every text keeps a contrast of 4.5:1 or more: where a
-- palette's own text colour is too faint on a face, black or white is
-- taken instead (host/test-luakit-theme.sh measures every pair).  A change of theme.conf is followed while luakit
-- runs: it is read every two seconds, and on a change the theme is rebuilt
-- in place, the bars and tabs of the open windows are repainted, and the
-- follow-mode hints take the new colours.
--
-- Under CDE the scroll bars of web pages are the desktop's Motif ones (a
-- user style sheet from the palette's GTK theme, see "The scroll bars of
-- web pages" below); they follow a change of theme the same way.
--
-- Copyright (C) 2026 The LikeOS Project
-------------------------------------------------------------------------------

local theme = {}

-- Default settings
theme.font = "12px Selawik"
theme.fg   = "#141a24"
theme.bg   = "#f5f7fb"

-- General colours
theme.success_fg = "#17783f"
theme.loaded_fg  = "#2a5bd7"
theme.error_fg = "#ffffff"
theme.error_bg = "#d63a3a"

-- Warning colours
theme.warning_fg = "#9a5f00"
theme.warning_bg = "#fcf3e5"

-- Notification colours
theme.notif_fg = "#141a24"
theme.notif_bg = "#ffffff"

-- Menu colours (completion lists, bookmarks, history, ...)
theme.menu_fg                   = "#141a24"
theme.menu_bg                   = "#ffffff"
theme.menu_selected_fg          = "#141a24"
theme.menu_selected_bg          = "#dce7fd"
theme.menu_title_bg             = "#f5f7fb"
theme.menu_primary_title_fg     = "#2a5bd7"
theme.menu_secondary_title_fg   = "#586174"

theme.menu_disabled_fg = "#a3abb9"
theme.menu_disabled_bg = theme.menu_bg
theme.menu_enabled_fg = theme.menu_fg
theme.menu_enabled_bg = theme.menu_bg
theme.menu_active_fg = "#17783f"
theme.menu_active_bg = theme.menu_bg

-- Proxy manager
theme.proxy_active_menu_fg      = "#141a24"
theme.proxy_active_menu_bg      = "#ffffff"
theme.proxy_inactive_menu_fg    = "#8b94a5"
theme.proxy_inactive_menu_bg    = "#ffffff"

-- Statusbar specific
theme.sbar_fg         = "#141a24"
theme.sbar_bg         = "#f5f7fb"

-- Downloadbar specific
theme.dbar_fg         = "#141a24"
theme.dbar_bg         = "#f5f7fb"
theme.dbar_error_fg   = "#b8292a"

-- Input bar specific
theme.ibar_fg           = "#141a24"
theme.ibar_bg           = "rgba(0,0,0,0)"

-- Tab label: unselected tabs are secondary text on the strip, washed a shade
-- deeper under the pointer; the selected one is white with dark text.
theme.tab_fg            = "#586174"
theme.tab_bg            = "#eef2f9"
theme.tab_hover_bg      = "#e1e7f1"
theme.tab_ntheme        = "#8b94a5"
theme.selected_fg       = "#141a24"
theme.selected_bg       = "#ffffff"
theme.selected_ntheme   = "#586174"
theme.loading_fg        = "#3b74f0"
theme.loading_bg        = "#ffffff"

theme.selected_private_tab_bg = "#efeafb"
theme.private_tab_bg    = "#e6e0f6"

-- Trusted/untrusted ssl colours
theme.trust_fg          = "#17783f"
theme.notrust_fg        = "#b8292a"

-- Follow mode hints
theme.hint_font = "11px monospace, courier, sans-serif"
theme.hint_fg = "#ffffff"
theme.hint_bg = "#2a5bd7"
theme.hint_border = "1px solid #1d47b0"
theme.hint_opacity = "0.3"
theme.hint_overlay_bg = "rgba(220,231,253,0.45)"
theme.hint_overlay_border = "1px dotted #2a5bd7"
theme.hint_overlay_selected_bg = "rgba(31,157,85,0.3)"
theme.hint_overlay_selected_border = theme.hint_overlay_border

-- General colour pairings
theme.ok = { fg = "#141a24", bg = "#ffffff" }
theme.warn = { fg = "#9a5f00", bg = "#fcf3e5" }
theme.error = { fg = "#ffffff", bg = "#d63a3a" }

-- Gopher page style (override defaults)
theme.gopher_light = { bg = "#ffffff", fg = "#141a24", link = "#2251c4" }
theme.gopher_dark  = { bg = "#161c2a", fg = "#eef2fa", link = "#5b8ff9" }

-------------------------------------------------------------------------------
-- LikeOS CDE
-------------------------------------------------------------------------------

local conf_path = "/etc/likeos/theme.conf"
local cde_dir = "/usr/share/likeos/themes/cde/"

local function copy(t)
    local c = {}
    for k, v in pairs(t) do
        c[k] = type(v) == "table" and copy(v) or v
    end
    return c
end

-- The values above, kept to go back to when the desktop returns to Classic.
local classic = copy(theme)

local function read_file(path)
    local f = io.open(path, "r")
    if not f then return nil end
    local text = f:read("*a")
    f:close()
    return text
end

-- key=value lines; '#' starts a comment at the start of a line or after
-- blanks (a colour value's own '#' follows the '=' directly).
local function parse_conf(text)
    local t = {}
    for line in (text or ""):gmatch("[^\n]+") do
        line = line:gsub("^%s*#.*", ""):gsub("%s+#.*", "")
        local k, v = line:match("^%s*([%w_]+)%s*=%s*(.-)%s*$")
        if k then t[k] = v end
    end
    return t
end

local function load_palette(id)
    if not id or not id:match("^[%w_-]+$") then return nil end
    local p = parse_conf(read_file(cde_dir .. "palettes/" .. id .. ".conf"))
    for _, slot in ipairs({ "active", "window", "text", "select", "ws4" }) do
        for _, part in ipairs({ "bg", "fg", "ts", "bs" }) do
            if not (p[slot .. "_" .. part] or ""):match("^#%x%x%x%x%x%x$") then
                return nil
            end
        end
    end
    return p
end

local function rgb(hex)
    return tonumber(hex:sub(2, 3), 16), tonumber(hex:sub(4, 5), 16),
           tonumber(hex:sub(6, 7), 16)
end

-- a mixed with b, t of the way to b.
local function mix(a, b, t)
    local ar, ag, ab = rgb(a)
    local br, bg, bb = rgb(b)
    local function m(x, y) return math.floor(x + (y - x) * t + 0.5) end
    return string.format("#%02x%02x%02x", m(ar, br), m(ag, bg), m(ab, bb))
end

-- The pressed (armed) shade of a face.
local function arm(c) return mix(c, "#000000", 0.15) end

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

-- Text is readable at a contrast of 4.5:1 or more.
local READABLE = 4.5

-- The lowest contrast of c on any of the backgrounds bgs.
local function worst(c, bgs)
    local k = math.huge
    for _, bg in ipairs(bgs) do k = math.min(k, contrast(c, bg)) end
    return k
end

-- The palette's text colour fg where it is readable on all of bgs, else
-- black or white, whichever reads better (a palette may pair white with a
-- mid-tone face that white text is too faint on).
local function ink(bgs, fg)
    if worst(fg, bgs) >= READABLE then return fg end
    if worst("#000000", bgs) >= worst("#ffffff", bgs) then return "#000000" end
    return "#ffffff"
end

-- The first of the candidate colours readable on all of bgs; else the most
-- readable one taken step by step towards black or white (the one that
-- reads better) until it is: the hue kept, only lighter or darker.
local function tint(bgs, candidates)
    local c, best = candidates[1], 0
    for _, x in ipairs(candidates) do
        local k = worst(x, bgs)
        if k >= READABLE then return x end
        if k > best then c, best = x, k end
    end
    local to = worst("#000000", bgs) >= worst("#ffffff", bgs)
               and "#000000" or "#ffffff"
    for i = 1, 20 do
        local m = mix(c, to, i / 20)
        if worst(m, bgs) >= READABLE then return m end
    end
    return to
end

-- fg faded towards bg as far as it stays readable, at most half way (the
-- grey of disabled entries).
local function faded(fg, bg)
    for i = 10, 1, -1 do
        local m = mix(fg, bg, i / 20)
        if contrast(m, bg) >= READABLE then return m end
    end
    return fg
end

-- The face bg, moved away from the text colour fg (lighter under dark
-- text, darker under light text) as far as fg needs to stay readable on it.
local function face(bg, fg)
    local to = contrast(fg, "#000000") > contrast(fg, "#ffffff")
               and "#000000" or "#ffffff"
    for i = 0, 20 do
        local m = mix(bg, to, i / 20)
        if contrast(fg, m) >= READABLE then return m end
    end
    return to
end

local function cde_theme(p)
    local t = copy(classic)
    local wbg = p.window_bg
    local tbg = p.text_bg
    local tfg = ink({ tbg }, p.text_fg)
    local wfg = ink({ wbg }, p.window_fg)

    t.font = "13px DejaVu Serif"
    t.fg, t.bg = wfg, wbg

    t.success_fg = wfg
    t.loaded_fg = wfg

    t.notif_fg, t.notif_bg = tfg, tbg

    t.menu_fg, t.menu_bg = tfg, tbg
    t.menu_selected_bg = p.select_bg
    t.menu_selected_fg = ink({ p.select_bg }, p.select_fg)
    t.menu_title_bg = wbg
    t.menu_primary_title_fg = wfg
    t.menu_secondary_title_fg = wfg
    t.menu_disabled_fg = faded(tfg, tbg)
    t.menu_disabled_bg = tbg
    t.menu_enabled_fg, t.menu_enabled_bg = tfg, tbg
    t.menu_active_fg = tint({ tbg }, { p.select_bs, p.active_bs, tfg })
    t.menu_active_bg = tbg

    t.proxy_active_menu_fg, t.proxy_active_menu_bg = tfg, tbg
    t.proxy_inactive_menu_fg = faded(tfg, tbg)
    t.proxy_inactive_menu_bg = tbg

    t.sbar_fg, t.sbar_bg = wfg, wbg
    t.dbar_fg, t.dbar_bg = wfg, wbg

    -- The command line is a Motif text field: the text colours, like the
    -- prompt beside it (theme.ok).  The entry itself stays see-through, so
    -- the row's colour shows through it (ok, or error while following).
    t.ibar_fg = tfg

    -- Tabs as notebook tabs: the selected one in the window colour, the
    -- others a shade darker (less where the text would grow faint on it);
    -- no change under the pointer.  Private tabs lean towards the
    -- workspace colour.  All carry the bars' text colour.
    t.selected_bg = wbg
    t.loading_bg = wbg
    t.tab_bg = face(arm(wbg), wfg)
    t.tab_hover_bg = t.tab_bg
    t.selected_private_tab_bg = face(mix(wbg, p.ws4_bg, 0.4), wfg)
    t.private_tab_bg = face(arm(t.selected_private_tab_bg), wfg)
    t.tab_fg, t.tab_ntheme = wfg, wfg
    t.selected_fg, t.selected_ntheme = wfg, wfg
    t.loading_fg = tint({ wbg, t.tab_bg, t.selected_private_tab_bg,
                          t.private_tab_bg },
                        { p.active_bg, p.select_bg, wfg })

    -- An untrusted page's marks in red: on the bars, and on the number of
    -- the selected tab.
    local reds = { "#8b1a1a", "#ffb4a8" }
    t.notrust_fg = tint({ wbg }, reds)
    t.dbar_error_fg = t.notrust_fg
    t.tab_notrust_fg = tint({ wbg, t.selected_private_tab_bg }, reds)
    t.trust_fg = wfg

    local sr, sg, sb = rgb(p.select_bg)
    t.hint_fg = ink({ p.active_bg }, p.active_fg)
    t.hint_bg = p.active_bg
    t.hint_border = "1px solid " .. p.active_bs
    t.hint_overlay_bg = string.format("rgba(%d,%d,%d,0.45)", sr, sg, sb)
    t.hint_overlay_border = "1px dotted " .. p.active_bs
    t.hint_overlay_selected_border = t.hint_overlay_border

    t.ok = { fg = tfg, bg = tbg }
    t.gopher_light = { bg = tbg, fg = tfg,
                       link = tint({ tbg }, { p.select_bs, p.active_bs, tfg }) }
    return t
end

-- The CDE palette theme.conf asks for, and its id: nil for Classic; an
-- unknown palette falls back to the first of palettes.list.
local function cde_palette()
    local conf = parse_conf(read_file(conf_path))
    if conf.theme ~= "cde" then return nil end
    local id = conf.palette
    local p = load_palette(id)
    if not p then
        local list = read_file(cde_dir .. "palettes.list") or ""
        id = list:match("[%w_-]+")
        p = load_palette(id)
    end
    if p then return p, id end
    return nil
end

-- The theme theme.conf asks for: Classic unless it says cde.
local function current()
    local p = cde_palette()
    if p then return cde_theme(p) end
    return copy(classic)
end

-------------------------------------------------------------------------------
-- The scroll bars of web pages
-------------------------------------------------------------------------------

-- Under CDE the pages' scroll bars are the Motif ones of the desktop's GTK
-- theme: its ::-webkit-scrollbar style sheet (LikeOS-CDE-<palette>/webkit/
-- scrollbars.css, the one Claws Mail's HTML view uses too) is a user style
-- sheet of every web view, in all frames.  A page that styles its own scroll
-- bars keeps them.  Under Classic there is none: WebKit's own scroll bars.
local function scrollbar_css(id)
    if not id then return nil end
    return read_file("/usr/share/themes/LikeOS-CDE-" .. id ..
                     "/webkit/scrollbars.css")
end

-- A page shown before the sheet came keeps the scroll bars of its document
-- and frames until they are made anew (its scrolled elements follow at
-- once): the documents' overflow is turned off and on again, which makes
-- them -- in each frame the page may reach; another site's frames follow
-- at their next load.
local remake_scrollbars = [=[
(function () {
    function remake(d) {
        var r = d && d.documentElement;
        if (!r) return;
        var had = r.hasAttribute("style"), s = r.style;
        var v = s.getPropertyValue("overflow"), p = s.getPropertyPriority("overflow");
        s.setProperty("overflow", "hidden", "important");
        void r.offsetWidth;
        if (v) s.setProperty("overflow", v, p); else s.removeProperty("overflow");
        if (!had) r.removeAttribute("style");
    }
    (function walk(w) {
        try { remake(w.document); } catch (e) { return; }
        for (var i = 0; i < w.frames.length; i++) walk(w.frames[i]);
    })(window);
})();
]=]

-- The web views, and the sheet they carry (kept across a second load of
-- this file).
local sb = rawget(_G, "likeos_theme_scrollbars")
if not sb then
    sb = { views = setmetatable({}, { __mode = "k" }) }
    rawset(_G, "likeos_theme_scrollbars", sb)
end

-- The pages' scroll bars made anew, once the web processes have the sheet
-- (it reaches them on a way of its own): half a second after the change,
-- and once more a little later for a process that was busy.
local function remake_all()
    for view in pairs(sb.views) do
        pcall(function ()
            if view.uri then
                view:eval_js(remake_scrollbars,
                             { no_return = true, source = "likeos-theme" })
            end
        end)
    end
end

local function scrollbars_apply(css)
    if css == sb.css then return end
    local old = sb.sheet
    sb.css = css
    sb.sheet = css and stylesheet and stylesheet{ source = css } or nil
    for view in pairs(sb.views) do
        pcall(function ()
            if old then view.stylesheets[old] = false end
            if sb.sheet then view.stylesheets[sb.sheet] = true end
        end)
    end
    if sb.sheet and next(sb.views) and timer then
        local n = 0
        local t = timer{ interval = 500 }
        t:add_signal("timeout", function ()
            n = n + 1
            remake_all()
            if n == 1 then
                t:stop()
                t.interval = 2000
                t:start()
            else
                t:stop()
            end
        end)
        t:start()
        sb.remake_timer = t -- kept until it has run
    end
end

if widget and not sb.hooked then
    sb.hooked = true
    widget.add_signal("create", function (w)
        if w.type ~= "webview" then return end
        sb.views[w] = true
        if sb.sheet then pcall(function () w.stylesheets[sb.sheet] = true end) end
    end)
end
scrollbars_apply(scrollbar_css(select(2, cde_palette())))

-- Repaint the chrome of an open window with the theme table th; old maps
-- the colours the status bar labels had to the keys they came from.
local function restyle(w, th, old)
    local s, m, i = w.sbar, w.mbar, w.ibar
    for _, wi in ipairs({ s.l.ebox, s.r.ebox, s.sep, s.ebox }) do
        wi.bg = th.sbar_bg
    end
    i.ebox.bg = th.ibar_bg
    i.input.bg = th.input_ibar_bg
    i.prompt.fg = th.prompt_ibar_fg
    i.input.fg = th.input_ibar_fg
    m.label.font = th.prompt_ibar_font
    i.prompt.font = th.prompt_ibar_font
    i.input.font = th.input_ibar_font

    local function labels(box)
        for _, c in ipairs(box.children or {}) do
            if c.type == "label" then
                c.fg = th[old[c.fg or ""] or "sbar_fg"]
                c.font = th.sbar_font
            elseif c.type == "hbox" or c.type == "vbox" or c.type == "eventbox" then
                labels(c)
            end
        end
    end
    labels(s.l.layout)
    labels(s.r.layout)

    local box = w.tablist.widget.child
    if box then
        box.bg = th.tab_list_bg
        local cur = w.tabs:current()
        for n, eb in ipairs(box.children) do
            local view = w.tabs[n]
            local sel = n == cur
            if view and view.private then
                eb.bg = sel and th.selected_private_tab_bg or th.private_tab_bg
            else
                eb.bg = sel and th.tab_selected_bg or th.tab_bg
            end
            local label = eb.child
            if label then
                label.fg = sel and th.tab_selected_fg or th.tab_fg
                label.font = th.tab_font
            end
        end
    end
end

-- Follow mode builds the style sheet of its hints once, from the theme of
-- the moment (follow.stylesheet): its hint properties with the values of
-- the theme table th, the rest of the sheet as it is.
local function hint_stylesheet(sheet, th)
    local props = {
        hint_overlay = {
            ["background-color"] = th.hint_overlay_bg,
            border = th.hint_overlay_border, opacity = th.hint_opacity,
        },
        hint_label = {
            ["background-color"] = th.hint_bg, border = th.hint_border,
            color = th.hint_fg, font = th.hint_font,
        },
        hint_selected = {
            ["background-color"] = th.hint_overlay_selected_bg
                and th.hint_overlay_selected_bg .. " !important",
            border = th.hint_overlay_selected_border,
        },
    }
    return (sheet:gsub("(%.([%w_]+)%s*{)([^}]*)}", function (head, class, body)
        local p = props[class]
        if not p then return nil end
        body = body:gsub("([%w-]+):(%s*)([^;]*);", function (k, sp, v)
            if not p[k] then return nil end
            return k .. ":" .. sp .. p[k] .. ";"
        end)
        return head .. body .. "}"
    end))
end

-- The next hints in the new colours, and the hints a window shows now
-- drawn again in them (follow mode entered anew, as a persistent follow
-- mode does after each hint followed).
local function restyle_hints(th, windows)
    local follow = package.loaded.follow
    if type(follow) ~= "table" or type(follow.stylesheet) ~= "string" then
        return
    end
    local before = follow.stylesheet
    follow.stylesheet = hint_stylesheet(before, th)
    for _, w in pairs(windows) do
        local state = w.follow_state
        if state and state.mode and state.mode.stylesheet == before and
                w:is_mode("follow") then
            state.mode.stylesheet = follow.stylesheet
            pcall(w.set_mode, w, "follow", state.mode)
        end
    end
end

-- Put the values of new into the live theme table, which every luakit
-- module holds, and repaint the open windows.
local function apply(new)
    local lousy = package.loaded.lousy
    local th = lousy and lousy.theme and lousy.theme.get()
    if not th then return end
    local old = {}
    for _, k in ipairs({ "sbar_loaded_fg", "trust_fg", "notrust_fg", "sbar_fg" }) do
        old[th[k]] = k
    end
    for k in pairs(copy(th)) do rawset(th, k, nil) end
    for k, v in pairs(new) do rawset(th, k, v) end
    local window = package.loaded.window
    for _, w in pairs(window and window.bywidget or {}) do
        pcall(restyle, w, th, old)
    end
    pcall(restyle_hints, th, window and window.bywidget or {})
end

if timer and not rawget(_G, "likeos_theme_watch") then
    local last = read_file(conf_path) or ""
    local watch = timer{ interval = 2000 }
    watch:add_signal("timeout", function ()
        local text = read_file(conf_path) or ""
        if text == last then return end
        last = text
        apply(current())
        scrollbars_apply(scrollbar_css(select(2, cde_palette())))
    end)
    watch:start()
    rawset(_G, "likeos_theme_watch", watch)
end

return current()

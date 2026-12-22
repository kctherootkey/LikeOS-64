// Host check of the colours Chromium takes from the LikeOS desktop themes
// (ui/color/likeos/likeos_palette.h in the Chromium tree), compiled natively.
//
// For LikeOS Classic and for every CDE palette in palettes.list it computes
// the browser's colours the way the browser does and measures every pair of
// a text or a mark and what it is drawn on: text must reach 4.5:1, marks and
// outlines (focus ring, progress, the scroll bar thumb against its trough)
// 3:1.  It also checks that Classic matches luakit's Classic theme and that
// the CDE scroll bars use the colours of the desktop's Motif scroll bars
// (LikeOS-CDE-<palette>/webkit/scrollbars.css), and it prints the table.
//
//   test_chromium_theme CDE_DIR LUAKIT_THEME GTK_CDE_DIR [-v]
//
// Copyright (C) 2026 The LikeOS Project

#include <cstdio>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "ui/color/likeos/likeos_palette.h"

using ui::likeos::Rgb;

namespace {

int g_failed = 0;
bool g_verbose = false;

std::string Hex(Rgb c) {
  char buf[8];
  std::snprintf(buf, sizeof buf, "#%06x", c);
  return buf;
}

std::string ReadFile(const std::string& path) {
  std::ifstream f(path);
  std::stringstream s;
  s << f.rdbuf();
  return s.str();
}

struct Pair {
  std::string what;
  Rgb fg;
  Rgb bg;
  double need;  // 4.5 text, 3.0 mark, 0 information only
};

// Every pair the colour mixer produces (chrome/browser/ui/color/linux/
// likeos_color_mixer.cc), as the browser draws them.
std::vector<Pair> PairsOf(const ui::likeos::ChromeColors& c) {
  const double T = ui::likeos::kReadable;
  const double M = ui::likeos::kVisible;
  return {
      {"tab title on the tab strip", c.frame_text, c.frame, T},
      {"tab title on a tab under the pointer", c.frame_text, c.tab_hover, T},
      {"selected tab title / toolbar text", c.toolbar_text, c.toolbar, T},
      {"disabled toolbar text", c.toolbar_text_disabled, c.toolbar, T},
      {"address field text", c.field_text, c.field, T},
      {"address field text under the pointer", c.field_text, c.field_hover,
       T},
      {"address field dimmed text", c.field_text_dim, c.field, T},
      {"address field dimmed text under the pointer", c.field_text_dim,
       c.field_hover, T},
      {"address field text while focused", c.field_text, c.popup, T},
      {"suggestion text", c.popup_text, c.popup, T},
      {"suggestion dimmed text", c.popup_text_dim, c.popup, T},
      {"suggestion URL", c.popup_url, c.popup, T},
      {"suggestion text under the pointer", c.popup_text, c.popup_hover, T},
      {"suggestion URL under the pointer", c.popup_url, c.popup_hover, T},
      {"selected suggestion text", c.row_selected_text, c.row_selected, T},
      {"selected suggestion dimmed text", c.row_selected_text_dim,
       c.row_selected, T},
      {"selected suggestion URL", c.row_selected_url, c.row_selected, T},
      {"selected text", c.text_selection_text, c.text_selection, T},
      {"dialog text", c.surface_text, c.surface, T},
      {"dialog secondary text", c.surface_text_secondary, c.surface, T},
      {"dialog disabled text", c.surface_text_disabled, c.surface, T},
      {"link", c.link, c.surface, T},
      {"info bar text", c.toolbar_text, c.toolbar, T},
      {"menu text", c.menu_text, c.menu, T},
      {"menu secondary text", c.menu_text_secondary, c.menu, T},
      {"menu disabled text", c.menu_text_disabled, c.menu, T},
      {"highlighted menu item", c.menu_selected_text, c.menu_selected, T},
      {"focus ring on the toolbar", c.focus_ring, c.toolbar, M},
      {"focus ring on the tab strip", c.focus_ring, c.frame, M},
      {"focus ring on the address field", c.focus_ring, c.field, M},
      {"focus ring on the suggestions", c.focus_ring, c.popup, M},
      {"focus ring on a dialog", c.focus_ring, c.surface, M},
      {"throbber on the tab strip", c.accent, c.frame, M},
      {"throbber on the selected tab", c.accent, c.toolbar, M},
      {"selected tab against the tab strip", c.toolbar, c.frame, 0},
      {"address field against the toolbar", c.field, c.toolbar, 0},
  };
}

void Check(const std::string& label, const std::vector<Pair>& pairs) {
  double worst_text = 99;
  double worst_mark = 99;
  int checked = 0;
  for (const Pair& p : pairs) {
    const double k = ui::likeos::Contrast(p.fg, p.bg);
    const bool bad = p.need > 0 && k < p.need;
    if (p.need == ui::likeos::kReadable && k < worst_text) {
      worst_text = k;
    }
    if (p.need == ui::likeos::kVisible && k < worst_mark) {
      worst_mark = k;
    }
    if (p.need > 0) {
      ++checked;
    }
    if (bad) {
      std::printf("FAIL %s: %s: %s on %s = %.2f:1 (needs %.1f)\n",
                  label.c_str(), p.what.c_str(), Hex(p.fg).c_str(),
                  Hex(p.bg).c_str(), k, p.need);
      ++g_failed;
    } else if (g_verbose || p.need == 0) {
      std::printf("  %-5s %s: %s: %s on %s = %.2f:1\n",
                  p.need == 0 ? "INFO" : "ok", label.c_str(), p.what.c_str(),
                  Hex(p.fg).c_str(), Hex(p.bg).c_str(), k);
    }
  }
  std::printf("TABLE %-10s %2d pairs  lowest text %.2f:1  lowest mark %.2f:1\n",
              label.c_str(), checked, worst_text, worst_mark);
}

// theme.<key> = "#rrggbb" lines of luakit's theme file, before its CDE part.
std::map<std::string, Rgb> LuakitClassic(const std::string& path) {
  std::map<std::string, Rgb> out;
  std::istringstream in(ReadFile(path));
  std::string line;
  while (std::getline(in, line)) {
    if (line == "-- LikeOS CDE") {
      break;
    }
    const size_t k = line.find("theme.");
    const size_t q = line.find("\"#");
    if (k != 0 || q == std::string::npos) {
      continue;
    }
    std::string key = line.substr(6, line.find_first_of(" =") - 6);
    const auto v = ui::likeos::ParseHex(line.substr(q + 1, 7));
    if (v) {
      out[key] = *v;
    }
  }
  return out;
}

void Expect(const std::string& what, Rgb got, Rgb want) {
  if (got != want) {
    std::printf("FAIL %s: %s, expected %s\n", what.c_str(), Hex(got).c_str(),
                Hex(want).c_str());
    ++g_failed;
  } else if (g_verbose) {
    std::printf("  ok    %s: %s\n", what.c_str(), Hex(got).c_str());
  }
}

// The colours of the desktop's Motif scroll bars for web pages:
// ::-webkit-scrollbar's background (the trough) and border colours (dark,
// light), the thumb's background (the face).
bool MotifCss(const std::string& css,
              Rgb* trough,
              Rgb* face,
              Rgb* light,
              Rgb* dark) {
  auto after = [&css](const std::string& rule, const std::string& prop,
                      size_t nth) -> std::optional<Rgb> {
    size_t at = css.find(rule + " {");
    if (at == std::string::npos) {
      return std::nullopt;
    }
    at = css.find(prop, at);
    if (at == std::string::npos) {
      return std::nullopt;
    }
    for (size_t i = 0; i <= nth; ++i) {
      at = css.find('#', at + (i ? 1 : 0));
      if (at == std::string::npos) {
        return std::nullopt;
      }
    }
    return ui::likeos::ParseHex(css.substr(at, 7));
  };
  const auto t = after("::-webkit-scrollbar", "background-color", 0);
  const auto d = after("::-webkit-scrollbar", "border-color", 0);
  const auto l = after("::-webkit-scrollbar", "border-color", 1);
  const auto f = after("::-webkit-scrollbar-thumb", "background-color", 0);
  if (!t || !d || !l || !f) {
    return false;
  }
  *trough = *t;
  *dark = *d;
  *light = *l;
  *face = *f;
  return true;
}

}  // namespace

int main(int argc, char** argv) {
  if (argc < 4) {
    std::fprintf(stderr,
                 "usage: %s CDE_DIR LUAKIT_THEME GTK_CDE_DIR [-v]\n", argv[0]);
    return 2;
  }
  const std::string cde_dir = argv[1];
  const std::string luakit = argv[2];
  const std::string gtk_dir = argv[3];
  g_verbose = argc > 4 && std::string(argv[4]) == "-v";

  // The conf parser: comments, blanks, a colour's own '#'.
  {
    const auto conf = ui::likeos::ParseConf(
        "# a comment\n  key_a=#112233   # trailing\nkey_b =#445566\n"
        "bad key=1\n=x\nkey_c=  v w  \n");
    const bool ok = conf.size() == 3 && conf.at("key_a") == "#112233" &&
                    conf.at("key_b") == "#445566" && conf.at("key_c") == "v w";
    std::printf("%s conf parser\n", ok ? "PASS" : "FAIL");
    g_failed += ok ? 0 : 1;
    const bool ids = ui::likeos::IsPaletteId("harbor") &&
                     ui::likeos::IsPaletteId("deep-water_2") &&
                     !ui::likeos::IsPaletteId("") &&
                     !ui::likeos::IsPaletteId("../x") &&
                     !ui::likeos::IsPaletteId("a/b");
    std::printf("%s palette ids\n", ids ? "PASS" : "FAIL");
    g_failed += ids ? 0 : 1;
    const bool incomplete =
        !ui::likeos::ParsePalette("window_bg=#ffffff\n").has_value();
    std::printf("%s incomplete palette refused\n",
                incomplete ? "PASS" : "FAIL");
    g_failed += incomplete ? 0 : 1;
  }

  // Classic, and the luakit Classic values it takes.
  const ui::likeos::ChromeColors classic = ui::likeos::ClassicColors();
  {
    const std::map<std::string, Rgb> lk = LuakitClassic(luakit);
    const int before = g_failed;
    auto lv = [&lk](const char* key) -> Rgb {
      const auto it = lk.find(key);
      if (it == lk.end()) {
        std::printf("FAIL luakit theme has no %s\n", key);
        ++g_failed;
        return 0;
      }
      return it->second;
    };
    Expect("Classic tab strip = luakit tab_bg", classic.frame, lv("tab_bg"));
    Expect("Classic tab hover = luakit tab_hover_bg", classic.tab_hover,
           lv("tab_hover_bg"));
    Expect("Classic tab text = luakit tab_fg", classic.frame_text,
           lv("tab_fg"));
    Expect("Classic selected tab = luakit selected_bg", classic.toolbar,
           lv("selected_bg"));
    Expect("Classic window = luakit bg", classic.surface, lv("bg"));
    Expect("Classic text = luakit fg", classic.surface_text, lv("fg"));
    Expect("Classic secondary = luakit menu_secondary_title_fg",
           classic.surface_text_secondary, lv("menu_secondary_title_fg"));
    Expect("Classic selection = luakit menu_selected_bg",
           classic.row_selected, lv("menu_selected_bg"));
    Expect("Classic LikeOS blue = luakit loaded_fg", classic.accent,
           lv("loaded_fg"));
    Expect("Classic menus = luakit menu_bg", classic.menu, lv("menu_bg"));
    std::printf("%s Classic matches luakit's Classic theme\n",
                g_failed == before ? "PASS" : "FAIL");
  }
  Check("classic", PairsOf(classic));
  if (classic.dark) {
    std::printf("FAIL classic: prefers a dark colour scheme\n");
    ++g_failed;
  }

  // Every CDE palette.
  std::istringstream list(ReadFile(cde_dir + "/palettes.list"));
  std::string id;
  int palettes = 0;
  while (std::getline(list, id)) {
    while (!id.empty() && (id.back() == ' ' || id.back() == '\r')) {
      id.pop_back();
    }
    if (id.empty() || id[0] == '#') {
      continue;
    }
    ++palettes;
    const std::string text = ReadFile(cde_dir + "/palettes/" + id + ".conf");
    const auto palette = ui::likeos::ParsePalette(text);
    if (!palette) {
      std::printf("FAIL cde %s: palette not readable\n", id.c_str());
      ++g_failed;
      continue;
    }
    const ui::likeos::ChromeColors c = ui::likeos::CdeColors(*palette);
    Check("cde " + id, PairsOf(c));

    // The window luminance decides the pages' colour scheme.
    const bool dark = ui::likeos::IsDark(palette->window.bg);
    if (c.dark != dark) {
      std::printf("FAIL cde %s: colour scheme\n", id.c_str());
      ++g_failed;
    }
    std::printf("  SCHEME cde %s: window %s, pages prefer %s\n", id.c_str(),
                Hex(palette->window.bg).c_str(), dark ? "dark" : "light");

    // Motif scroll bars.
    const ui::likeos::ScrollbarColors s =
        ui::likeos::CdeScrollbarColors(*palette);
    const double lt = ui::likeos::Contrast(s.light, s.trough);
    const double dt = ui::likeos::Contrast(s.dark, s.trough);
    const double outline = lt > dt ? lt : dt;
    const bool vis = outline >= ui::likeos::kVisible;
    std::printf("%s cde %s: scroll bar thumb/arrows against the trough: "
                "light %s %.2f:1, dark %s %.2f:1 (face %s %.2f:1)\n",
                vis ? "PASS" : "FAIL", id.c_str(), Hex(s.light).c_str(), lt,
                Hex(s.dark).c_str(), dt, Hex(s.face).c_str(),
                ui::likeos::Contrast(s.face, s.trough));
    g_failed += vis ? 0 : 1;
    Rgb t = 0, f = 0, l = 0, d = 0;
    const std::string css =
        ReadFile(gtk_dir + "/LikeOS-CDE-" + id + "/webkit/scrollbars.css");
    if (!MotifCss(css, &t, &f, &l, &d)) {
      std::printf("FAIL cde %s: scrollbars.css not readable\n", id.c_str());
      ++g_failed;
    } else {
      Expect("cde " + id + " trough = scrollbars.css", s.trough, t);
      Expect("cde " + id + " thumb face = scrollbars.css", s.face, f);
      // A shadow may have been strengthened for the 3:1 outline; the other
      // stays the desktop's.
      if (s.light != l && s.dark != d) {
        std::printf("FAIL cde %s: both shadows differ from scrollbars.css\n",
                    id.c_str());
        ++g_failed;
      }
      if (s.light != l) {
        std::printf("  NOTE cde %s: light shadow %s -> %s for 3:1\n",
                    id.c_str(), Hex(l).c_str(), Hex(s.light).c_str());
      }
      if (s.dark != d) {
        std::printf("  NOTE cde %s: dark shadow %s -> %s for 3:1\n",
                    id.c_str(), Hex(d).c_str(), Hex(s.dark).c_str());
      }
    }
  }
  if (palettes < 8) {
    std::printf("FAIL only %d palettes in palettes.list\n", palettes);
    ++g_failed;
  }

  if (g_failed == 0) {
    std::printf("all passed\n");
    return 0;
  }
  std::printf("FAILURES: %d\n", g_failed);
  return 1;
}

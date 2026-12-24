// Vita3K emulator project
// Copyright (C) 2026 Vita3K team
//
// This program is free software; you can redistribute it and/or modify
// it under the terms of the GNU General Public License as published by
// the Free Software Foundation; either version 2 of the License, or
// (at your option) any later version.
//
// This program is distributed in the hope that it will be useful,
// but WITHOUT ANY WARRANTY; without even the implied warranty of
// MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
// GNU General Public License for more details.
//
// You should have received a copy of the GNU General Public License along
// with this program; if not, write to the Free Software Foundation, Inc.,
// 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301 USA.

#pragma once

// How the home screen looks: a wallpaper (one of its own, the focused game's
// picture or the user's), glass that shows the wallpaper blurred through it,
// glossy bubbles, and the bars, buttons and dock everything shares.

#include "fe_assets.h"
#include "fe_font.h"
#include "fe_gfx.h"
#include "frontend.h"

#include <string>
#include <utility>
#include <vector>

namespace vfe {

bool is_builtin_wallpaper(const std::string &name);
// The home screen's own wallpapers, by name.
std::vector<std::string> builtin_wallpapers();
// One of the home screen's own wallpapers, made at this size.
Image make_wallpaper(const std::string &name, int width, int height);
// What the theme's wallpaper is (made or read from its file); empty for "game".
Image theme_wallpaper(const Theme &theme);
// The wallpaper and its blurred copy, made once and kept in `cache_dir` (empty:
// not kept), so the screen comes up with it. False when there is none yet.
bool cached_wallpaper(const Theme &theme, const std::string &cache_dir, Image &full, Image &blur);
// Makes the theme's wallpaper (or reads it from the cache) and keeps it there.
void make_theme_wallpaper(const Theme &theme, const std::string &cache_dir, Image &full, Image &blur);
// Whether the theme's wallpaper is in the cache already (made once).
bool wallpaper_cached(const Theme &theme, const std::string &cache_dir);

struct Accent {
    Color color, light, deep;
};
Accent accent_of(const std::string &name);
// The accent nearest a Vita theme's own colours (0xRRGGBB, -1 for none, the
// one that shows most first): the first colourful one decides, by its hue.
// None colourful (black, white, greys): empty.
std::string nearest_accent(const std::vector<int> &colors);

class Look {
public:
    void init(Gfx &gfx, Fonts &fonts);
    void shutdown();

    void set_theme(const Theme &theme);
    const Theme &theme() const { return m_theme; }
    const Accent &accent() const { return m_accent; }

    // The wallpaper and its blurred copy for the glass (made on a worker).
    void set_wallpaper(const Image &full, const Image &blur);
    // The focused game's blurred picture, when the theme says "game".
    void set_game_picture(const Texture *picture, const Texture *old_picture, float mix);
    bool wallpaper_ready() const { return m_wall || m_theme.wallpaper == "game"; }

    void update(float dt);

    // Drawing.
    void wallpaper(float alpha = 1.f);
    // Frosted glass: the wallpaper blurred through it, a tint, light along its
    // top edge and a rim. `dark` deepens the tint for text on top.
    void glass(const Rect &rect, float radius, float alpha = 1.f, float dark = 0.38f, Color tint = { 0, 0, 0, 0 });
    // Just glass's inside (no shadow, no rim): what an icon's clear parts show.
    void frost(const Rect &rect, float radius, float alpha = 1.f, float dark = 0.16f);
    // A glossy bubble around an icon (none: a plain glass bubble).
    void bubble(const Texture &icon, float cx, float cy, float d, float focus, float alpha);
    // Its two halves: the body (shadow, glow, the icon or plain glass), then
    // the glass over it (shade, gloss, rim), for a symbol drawn between.
    void bubble_base(const Texture &icon, float cx, float cy, float d, float focus, float alpha);
    void bubble_glass(float cx, float cy, float d, float focus, float alpha);
    // The breathing ring and glow around something focused.
    void focus_ring(const Rect &rect, float radius, float alpha);
    // Its two halves, for a picture: the glow goes behind it, the ring over it.
    void focus_glow(const Rect &rect, float radius, float alpha);
    void focus_outline(const Rect &rect, float radius, float alpha);
    // A Switch button: a light disc with its letter.
    void button(char letter, float cx, float cy, float size, float alpha);
    // How wide button() draws a letter (L and R are keycaps, the rest discs).
    static float button_width(char letter, float size) { return letter == 'L' || letter == 'R' ? size * 1.38f : size; }
    // Button hints in a glass dock at the bottom right.
    void hints(const std::vector<std::pair<char, std::string>> &hints, float alpha);
    // Time and battery in a glass capsule at the top right.
    void status(const Status &status, float alpha);
    // A Vita theme's information bar: its colour through the glass (none: clear),
    // and the colour of what is on it (white when the theme gives none, or one too
    // close to the bar's to read).
    Color bar_tint() const;
    Color bar_ink() const;
    // Tabs in a glass capsule at the top left; `at` is the selected one,
    // fractional while it moves.
    // `badges`: a count on a tab (0: none), such as the Store's updates.
    // `center_x`: centred there (the Store's own tabs) rather than at the left.
    // Kept clear of the clock (its left edge as last drawn) and, to the left, of min_x
    // (the screen's title): a language with long names slides them left, then sets
    // them smaller (to 70% at most).
    // `info_bar`: on the information bar (the home screen's tabs), in a Vita theme's
    // bar colour as the clock is.
    void tabs(const std::vector<std::string> &names, float at, float alpha, const std::vector<int> &badges = {}, float center_x = -1.f,
        float min_x = 40.f, bool info_bar = false);
    // Where the last tabs() drew each tab (for taps).
    const std::vector<Rect> &tab_rects() const { return m_tab_rects; }
    // The buttons this frame named (hints, and L and R beside the tabs), for a tap on
    // them: the one at a point, 0 for none.
    char button_at(float x, float y) const;
    void clear_buttons() { m_button_rects.clear(); }
    // A pill-shaped button: lit (the default answer) or glass; `danger` is red.
    void pill(const Rect &rect, const std::string &label, char letter, bool lit, bool danger, float alpha);
    // The background of a chosen chip (the accent, lit, with a shadow).
    void lit(const Rect &rect, float radius, float alpha);
    void text_shadowed(const std::string &text, float x, float y, float size, Color color, Align align = Align::left,
        bool bold = false, float max_width = 0.f);

private:
    Gfx *m_gfx = nullptr;
    Fonts *m_fonts = nullptr;
    Theme m_theme;
    Accent m_accent;
    Texture m_wall, m_wall_old, m_blur;
    float m_wall_mix = 1.f;
    const Texture *m_game = nullptr, *m_game_old = nullptr;
    float m_game_mix = 1.f;
    float m_time = 0.f;
    std::vector<Rect> m_tab_rects;
    std::vector<std::pair<char, Rect>> m_button_rects;
    float m_status_left = 960.f; // the clock's left edge, as last drawn
};

} // namespace vfe

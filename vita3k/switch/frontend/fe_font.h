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

// Text for the home screen: TrueType fonts through stb_truetype, glyphs
// rasterised at their on-screen pixel size into one alpha atlas as they are
// first drawn. A glyph missing from the first font comes from the next.

#pragma once

#include "fe_gfx.h"

#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace vfe {

struct FontSource {
    std::string path; // a file, or
    const uint8_t *data = nullptr; // memory that outlives the frontend
    size_t size = 0;
    int index = 0; // the face in a collection
};

class Language;

enum class Align { left, center, right };

class Fonts {
public:
    struct Face;
    Fonts();
    ~Fonts();
    Fonts(const Fonts &) = delete;
    Fonts &operator=(const Fonts &) = delete;

    // Regular faces first, then the bold ones (either list may be empty:
    // bold falls back to regular).
    bool init(Gfx &gfx, const std::vector<FontSource> &regular, const std::vector<FontSource> &bold);
    void shutdown();
    // Text drawn and measured is shown in this language (fe_lang.h).
    void set_language(const Language *language) { m_language = language; }
    // That language's words for a part of a text made in parts (a weekday in a date).
    std::string_view words(std::string_view english) const;
    // How often the glyph atlas filled and started over since the last call (the log).
    int take_restarts() {
        const int n = m_restarts;
        m_restarts = 0;
        return n;
    }

    // Draws UTF-8 text with its baseline at y. A max_width above zero ends
    // longer text with an ellipsis. Returns the drawn width.
    float draw(std::string_view text, float x, float y, float size, Color color, Align align = Align::left,
        bool bold = false, float max_width = 0.f);
    float measure(std::string_view text, float size, bool bold = false);
    // Same as draw()/measure(), without looking up text in the translation
    // table (for real file/folder names, paths, and user-provided labels).
    float draw_raw(std::string_view text, float x, float y, float size, Color color, Align align = Align::left,
        bool bold = false, float max_width = 0.f);
    float measure_raw(std::string_view text, float size, bool bold = false);
    // Text already in the screen's language in lines no wider than width: broken
    // between words, and between Chinese or Japanese characters (those languages
    // have no spaces; one that closes, such as 、 or 。, stays with the one before).
    std::vector<std::string> wrap(std::string_view text, float size, float width, bool bold = false);
    // The distance from the baseline to the top of capital letters.
    float cap_height(float size, bool bold = false);
    // One character with its drawn shape (not its advance) centred on (cx, cy):
    // letters on buttons.
    void draw_centered(char32_t codepoint, float cx, float cy, float size, Color color, bool bold = false);

private:
    // measure() of text as it is, not looked up in the language.
    float measure_as_is(std::string_view text, float size, bool bold);
    struct Glyph {
        float advance = 0; // logical pixels
        float x0 = 0, y0 = 0, x1 = 0, y1 = 0; // logical box from the pen
        Rect source; // atlas texels
        bool empty = true;
    };
    const Glyph &glyph(char32_t codepoint, float size, bool bold);
    bool place(int width, int height, int &x, int &y);
    std::vector<char32_t> decode(std::string_view text) const;
    float kerning(char32_t a, char32_t b, float size, bool bold);

    Gfx *m_gfx = nullptr;
    std::vector<std::unique_ptr<Face>> m_regular, m_bold;
    Texture m_atlas;
    int m_shelf_x = 0, m_shelf_y = 0, m_shelf_h = 0;
    int m_restarts = 0;
    const Language *m_language = nullptr;
    std::unordered_map<uint64_t, Glyph> m_glyphs;
};

} // namespace vfe

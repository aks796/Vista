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

#include "fe_font.h"
#include "fe_lang.h"

// Static, so this copy does not clash with the overlay's.
#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include <stb_truetype.h>

#include <cmath>
#include <cstdio>

namespace vfe {

namespace {
// Glyphs at their size on the screen, every size and both weights: 1024 square
// filled up docked (1.5x) and started over, re-rasterising what was on screen.
constexpr int ATLAS_SIZE = 2048;
constexpr char32_t ELLIPSIS = U'…';
} // namespace

struct Fonts::Face {
    std::vector<uint8_t> owned;
    const uint8_t *data = nullptr;
    stbtt_fontinfo info{};
    float ascent = 0; // per em
};

Fonts::Fonts() = default;
Fonts::~Fonts() = default;

static std::unique_ptr<Fonts::Face> load_face(const FontSource &source) {
    auto face = std::make_unique<Fonts::Face>();
    if (source.data) {
        face->data = source.data;
    } else {
        FILE *f = std::fopen(source.path.c_str(), "rb");
        if (!f)
            return nullptr;
        std::fseek(f, 0, SEEK_END);
        const long size = std::ftell(f);
        std::fseek(f, 0, SEEK_SET);
        if (size <= 0) {
            std::fclose(f);
            return nullptr;
        }
        face->owned.resize(static_cast<size_t>(size));
        const bool read = std::fread(face->owned.data(), 1, face->owned.size(), f) == face->owned.size();
        std::fclose(f);
        if (!read)
            return nullptr;
        face->data = face->owned.data();
    }
    const int offset = stbtt_GetFontOffsetForIndex(face->data, source.index);
    if (offset < 0 || !stbtt_InitFont(&face->info, face->data, offset))
        return nullptr;
    int ascent = 0, descent = 0, gap = 0;
    stbtt_GetFontVMetrics(&face->info, &ascent, &descent, &gap);
    face->ascent = ascent * stbtt_ScaleForMappingEmToPixels(&face->info, 1.f);
    return face;
}

bool Fonts::init(Gfx &gfx, const std::vector<FontSource> &regular, const std::vector<FontSource> &bold) {
    m_gfx = &gfx;
    for (const FontSource &source : regular)
        if (auto face = load_face(source))
            m_regular.push_back(std::move(face));
    for (const FontSource &source : bold)
        if (auto face = load_face(source))
            m_bold.push_back(std::move(face));
    if (m_regular.empty() && m_bold.empty())
        return false;
    m_atlas = gfx.create_alpha_texture(ATLAS_SIZE, ATLAS_SIZE);
    return true;
}

void Fonts::shutdown() {
    if (m_gfx)
        m_gfx->destroy_texture(m_atlas);
    m_glyphs.clear();
    m_regular.clear();
    m_bold.clear();
}

std::vector<char32_t> Fonts::decode(std::string_view text) const {
    std::vector<char32_t> out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const uint8_t c = static_cast<uint8_t>(text[i]);
        char32_t cp = 0;
        int extra = 0;
        if (c < 0x80) {
            cp = c;
        } else if ((c & 0xE0) == 0xC0) {
            cp = c & 0x1F;
            extra = 1;
        } else if ((c & 0xF0) == 0xE0) {
            cp = c & 0x0F;
            extra = 2;
        } else if ((c & 0xF8) == 0xF0) {
            cp = c & 0x07;
            extra = 3;
        } else {
            i++;
            continue;
        }
        i++;
        for (int k = 0; k < extra && i < text.size(); k++, i++)
            cp = (cp << 6) | (static_cast<uint8_t>(text[i]) & 0x3F);
        out.push_back(cp);
    }
    return out;
}

bool Fonts::place(int width, int height, int &x, int &y) {
    if (width > ATLAS_SIZE || height > ATLAS_SIZE)
        return false;
    if (m_shelf_x + width > ATLAS_SIZE) {
        m_shelf_x = 0;
        m_shelf_y += m_shelf_h + 1;
        m_shelf_h = 0;
    }
    if (m_shelf_y + height > ATLAS_SIZE)
        return false;
    x = m_shelf_x;
    y = m_shelf_y;
    m_shelf_x += width + 1;
    m_shelf_h = std::max(m_shelf_h, height);
    return true;
}

const Fonts::Glyph &Fonts::glyph(char32_t codepoint, float size, bool bold) {
    const float scale = m_gfx->scale();
    const int pixels = std::max(1, static_cast<int>(std::lround(size * scale)));
    const uint64_t key = (static_cast<uint64_t>(bold) << 63) | (static_cast<uint64_t>(pixels) << 32) | codepoint;
    if (const auto it = m_glyphs.find(key); it != m_glyphs.end())
        return it->second;

    Glyph &out = m_glyphs[key];
    // The first face with the glyph: bold ones first when asked for, then regular.
    Face *face = nullptr;
    int index = 0;
    const auto search = [&](std::vector<std::unique_ptr<Face>> &faces) {
        for (auto &candidate : faces) {
            if (const int found = stbtt_FindGlyphIndex(&candidate->info, static_cast<int>(codepoint))) {
                face = candidate.get();
                index = found;
                return true;
            }
        }
        return false;
    };
    if (!(bold && search(m_bold)) && !search(m_regular) && !search(m_bold))
        return out;

    const float font_scale = stbtt_ScaleForMappingEmToPixels(&face->info, static_cast<float>(pixels));
    int advance = 0, bearing = 0;
    stbtt_GetGlyphHMetrics(&face->info, index, &advance, &bearing);
    out.advance = advance * font_scale / scale;
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    stbtt_GetGlyphBitmapBox(&face->info, index, font_scale, font_scale, &x0, &y0, &x1, &y1);
    const int w = x1 - x0, h = y1 - y0;
    if (w <= 0 || h <= 0)
        return out;

    int ax = 0, ay = 0;
    if (!place(w, h, ax, ay)) {
        // Full: start over (what is on screen is rasterised again as it is drawn).
        m_restarts++;
        m_glyphs.clear();
        m_shelf_x = m_shelf_y = m_shelf_h = 0;
        std::vector<uint8_t> zero(static_cast<size_t>(ATLAS_SIZE) * ATLAS_SIZE, 0);
        m_gfx->update_alpha_texture(m_atlas, 0, 0, ATLAS_SIZE, ATLAS_SIZE, zero.data());
        if (w > ATLAS_SIZE || h > ATLAS_SIZE)
            return m_glyphs[key];
        return glyph(codepoint, size, bold);
    }
    std::vector<uint8_t> bitmap(static_cast<size_t>(w) * h);
    stbtt_MakeGlyphBitmap(&face->info, bitmap.data(), w, h, w, font_scale, font_scale, index);
    m_gfx->update_alpha_texture(m_atlas, ax, ay, w, h, bitmap.data());
    out.x0 = x0 / scale;
    out.y0 = y0 / scale;
    out.x1 = x1 / scale;
    out.y1 = y1 / scale;
    out.source = { static_cast<float>(ax), static_cast<float>(ay), static_cast<float>(w), static_cast<float>(h) };
    out.empty = false;
    return out;
}

float Fonts::kerning(char32_t a, char32_t b, float size, bool bold) {
    // Kerning from the first face, which carries Latin text.
    auto &faces = bold && !m_bold.empty() ? m_bold : m_regular;
    if (faces.empty())
        return 0.f;
    const stbtt_fontinfo &info = faces.front()->info;
    const int kern = stbtt_GetCodepointKernAdvance(&info, static_cast<int>(a), static_cast<int>(b));
    return kern ? kern * stbtt_ScaleForMappingEmToPixels(&info, size) : 0.f;
}

std::string_view Fonts::words(std::string_view english) const {
    return m_language ? (*m_language)(english) : english;
}

float Fonts::measure(std::string_view text, float size, bool bold) {
    if (m_language)
        text = (*m_language)(text); // the language's words (fe_lang.h)
    return measure_as_is(text, size, bold);
}

float Fonts::measure_raw(std::string_view text, float size, bool bold) {
    return measure_as_is(text, size, bold);
}

float Fonts::measure_as_is(std::string_view text, float size, bool bold) {
    float width = 0;
    char32_t previous = 0;
    for (const char32_t cp : decode(text)) {
        if (previous)
            width += kerning(previous, cp, size, bold);
        width += glyph(cp, size, bold).advance;
        previous = cp;
    }
    return width;
}

std::vector<std::string> Fonts::wrap(std::string_view text, float size, float width, bool bold) {
    // Units of the text: words between spaces, and within them each Chinese or Japanese
    // character (those languages break between characters; one that closes, such as
    // 、 or 。, stays with the one before it).
    const auto cjk = [](uint32_t cp) {
        return (cp >= 0x3000 && cp <= 0x30FF) || (cp >= 0x3400 && cp <= 0x4DBF) || (cp >= 0x4E00 && cp <= 0x9FFF)
            || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF);
    };
    const auto closing = [](uint32_t cp) {
        switch (cp) {
        case 0x3001: case 0x3002: case 0xFF0C: case 0xFF0E: case 0xFF01: case 0xFF1F: case 0xFF1A: case 0xFF1B: case 0x300D:
        case 0x300F: case 0xFF09: case 0x3011: case 0x3015: case 0x3009: case 0x300B: case 0x30FC: case 0x30FB: case 0xFF5E:
            return true;
        default:
            return false;
        }
    };
    struct Unit {
        std::string text;
        bool space_before = false;
    };
    std::vector<Unit> units;
    bool pending_space = false;
    for (size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        const size_t n = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        uint32_t cp = n == 1 ? c : n == 2 ? (c & 0x1F) : n == 3 ? (c & 0x0F) : (c & 0x07);
        for (size_t k = 1; k < n && i + k < text.size(); k++)
            cp = (cp << 6) | (static_cast<unsigned char>(text[i + k]) & 0x3F);
        const std::string ch(text.substr(i, n));
        i += n;
        if (cp == ' ') {
            pending_space = !units.empty();
            continue;
        }
        const bool breaks = cjk(cp) && !closing(cp);
        const bool after_cjk = !units.empty() && !units.back().text.empty() && [&] {
            // whether the unit so far ends in a CJK character (its last code point)
            const std::string &t = units.back().text;
            size_t j = t.size() - 1;
            while (j > 0 && (static_cast<unsigned char>(t[j]) & 0xC0) == 0x80)
                j--;
            const unsigned char b = static_cast<unsigned char>(t[j]);
            const size_t m = b < 0x80 ? 1 : (b >> 5) == 6 ? 2 : (b >> 4) == 14 ? 3 : 4;
            uint32_t last = m == 1 ? b : m == 2 ? (b & 0x1F) : m == 3 ? (b & 0x0F) : (b & 0x07);
            for (size_t k = 1; k < m && j + k < t.size(); k++)
                last = (last << 6) | (static_cast<unsigned char>(t[j + k]) & 0x3F);
            return cjk(last);
        }();
        if (units.empty() || pending_space || breaks || (after_cjk && !closing(cp))) {
            units.push_back({ ch, pending_space });
        } else {
            units.back().text += ch;
        }
        pending_space = false;
    }

    std::vector<std::string> lines;
    std::string line;
    float line_w = 0.f;
    const float space_w = measure_as_is(" ", size, bold);
    for (const Unit &unit : units) {
        const float unit_w = measure_as_is(unit.text, size, bold);
        const float join_w = unit.space_before ? space_w : 0.f;
        if (!line.empty() && line_w + join_w + unit_w > width) {
            lines.push_back(line);
            line = unit.text;
            line_w = unit_w;
        } else {
            if (!line.empty() && unit.space_before)
                line += ' ';
            line += unit.text;
            line_w += (line.size() == unit.text.size() ? 0.f : join_w) + unit_w;
        }
    }
    if (!line.empty())
        lines.push_back(line);
    return lines;
}

float Fonts::cap_height(float size, bool bold) {
    const Glyph &h = glyph(U'H', size, bold);
    return h.empty ? size * 0.7f : -h.y0;
}

void Fonts::draw_centered(char32_t codepoint, float cx, float cy, float size, Color color, bool bold) {
    const Glyph &g = glyph(codepoint, size, bold);
    if (g.empty)
        return;
    const float scale = m_gfx->scale();
    const bool fake_bold = bold && m_bold.empty();
    const float spread = fake_bold ? std::max(1.f / scale, size * 0.03f) : 0.f;
    const float w = g.x1 - g.x0 + spread, h = g.y1 - g.y0;
    const float x = std::round((cx - w * 0.5f) * scale) / scale;
    const float y = std::round((cy - h * 0.5f) * scale) / scale;
    for (int pass = 0; pass < (fake_bold ? 2 : 1); pass++)
        m_gfx->glyph(m_atlas, { x + pass * spread, y, g.x1 - g.x0, h }, g.source, color);
}

float Fonts::draw(std::string_view text, float x, float y, float size, Color color, Align align, bool bold, float max_width) {
    if (m_language)
        text = (*m_language)(text); // the language's words (fe_lang.h)
    return draw_raw(text, x, y, size, color, align, bold, max_width);
}

float Fonts::draw_raw(std::string_view text, float x, float y, float size, Color color, Align align, bool bold, float max_width) {
    std::vector<char32_t> codepoints = decode(text);
    const auto width_of = [&](const std::vector<char32_t> &cps) {
        float w = 0;
        for (size_t i = 0; i < cps.size(); i++) {
            if (i)
                w += kerning(cps[i - 1], cps[i], size, bold);
            w += glyph(cps[i], size, bold).advance;
        }
        return w;
    };
    float width = width_of(codepoints);
    if (max_width > 0.f && width > max_width) {
        const char32_t ellipsis = glyph(ELLIPSIS, size, bold).empty ? U'.' : ELLIPSIS;
        const float ellipsis_w = glyph(ellipsis, size, bold).advance * (ellipsis == U'.' ? 3 : 1);
        while (!codepoints.empty() && width + ellipsis_w > max_width) {
            codepoints.pop_back();
            width = width_of(codepoints);
        }
        while (!codepoints.empty() && codepoints.back() == U' ')
            codepoints.pop_back();
        for (int i = 0; i < (ellipsis == U'.' ? 3 : 1); i++)
            codepoints.push_back(ellipsis);
        width = width_of(codepoints);
    }
    if (align == Align::center)
        x -= width * 0.5f;
    else if (align == Align::right)
        x -= width;
    // Pen positions on whole physical pixels keep small text crisp. Bold
    // without a bold face is the regular one drawn twice, a little apart.
    const float scale = m_gfx->scale();
    const float baseline = std::round(y * scale) / scale;
    const bool fake_bold = bold && m_bold.empty();
    const float spread = std::max(1.f / scale, size * 0.03f);
    for (int pass = 0; pass < (fake_bold ? 2 : 1); pass++) {
        float pen = x + pass * spread;
        for (size_t i = 0; i < codepoints.size(); i++) {
            if (i)
                pen += kerning(codepoints[i - 1], codepoints[i], size, bold);
            const Glyph &g = glyph(codepoints[i], size, bold);
            if (!g.empty) {
                const float gx = std::round((pen + g.x0) * scale) / scale;
                m_gfx->glyph(m_atlas, { gx, baseline + g.y0, g.x1 - g.x0, g.y1 - g.y0 }, g.source, color);
            }
            pen += g.advance;
        }
    }
    return width;
}

} // namespace vfe

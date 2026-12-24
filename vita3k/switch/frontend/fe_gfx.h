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

// The 32-bit Switch build's home screen draws with a small batched 2D renderer
// on OpenGL 3.3 core (Mesa on the console, the Mac's GL in the preview tool).
// Coordinates are logical 1280x720 pixels; the renderer scales them to the
// drawable. Colors are straight alpha in, premultiplied out.

#pragma once

#include <cstdint>
#include <vector>

namespace vfe {

// Loads the GL entry points through the host's lookup (eglGetProcAddress).
bool load_gl(void *(*get_proc)(const char *name));

struct Color {
    float r = 1, g = 1, b = 1, a = 1;
    constexpr Color() = default;
    constexpr Color(float r, float g, float b, float a = 1.f)
        : r(r)
        , g(g)
        , b(b)
        , a(a) {}
    static constexpr Color hex(uint32_t rgb, float a = 1.f) {
        return { ((rgb >> 16) & 0xFF) / 255.f, ((rgb >> 8) & 0xFF) / 255.f, (rgb & 0xFF) / 255.f, a };
    }
    Color with_alpha(float alpha) const { return { r, g, b, a * alpha }; }
};

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    float cx() const { return x + w * 0.5f; }
    float cy() const { return y + h * 0.5f; }
    static Rect centered(float cx, float cy, float w, float h) { return { cx - w * 0.5f, cy - h * 0.5f, w, h }; }
};

// Pixels of the drawable from its top left corner; x1 and y1 are the first ones outside.
struct Pixels {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int area() const { return x0 < x1 && y0 < y1 ? (x1 - x0) * (y1 - y0) : 0; }
    bool operator==(const Pixels &) const = default;
};

// Scales everything about (ox, oy), then moves it, and fades it.
struct Transform {
    float scale = 1.f, ox = 0.f, oy = 0.f, tx = 0.f, ty = 0.f, alpha = 1.f;
};

struct Texture {
    uint32_t id = 0;
    int width = 0;
    int height = 0;
    bool opaque = false; // no pixel lets what is under it through
    explicit operator bool() const { return id != 0; }
};

class Gfx {
public:
    bool init();
    void shutdown();

    // Starts a frame on a drawable of this size, cleared to black.
    void begin(int drawable_width, int drawable_height);
    void end();

    // RGBA8 pixels, straight alpha; premultiplied on upload unless they already are.
    Texture create_texture(int width, int height, const uint8_t *rgba, bool mipmaps = false, bool premultiplied = false);
    Texture create_alpha_texture(int width, int height);
    void update_alpha_texture(const Texture &texture, int x, int y, int width, int height, const uint8_t *pixels);
    void destroy_texture(Texture &texture);

    // A rectangle with rounded corners; softness widens its edge into a soft
    // shadow. A vertical gradient goes from top to bottom.
    void rounded_rect(const Rect &rect, float radius, Color top, Color bottom, float softness = 1.f);
    void rounded_rect(const Rect &rect, float radius, Color color, float softness = 1.f) { rounded_rect(rect, radius, color, color, softness); }
    // Only the ring of a rounded rectangle, `width` thick.
    void rounded_outline(const Rect &rect, float radius, float width, Color color);
    void rect(const Rect &rect, Color top, Color bottom) { rounded_rect(rect, 0.f, top, bottom, 0.f); }
    // The same with the gradient from left to right: one shape where a fade would
    // otherwise be drawn as a stack of thinner ones.
    void rounded_rect_across(const Rect &rect, float radius, Color left, Color right);
    // A texture (or part of it, in texels) in a rectangle with rounded corners.
    // A radius of half the smaller side gives a circle.
    void image(const Texture &texture, const Rect &dest, float radius = 0.f, Color tint = {}, const Rect *source = nullptr);
    // A texture in the circle in `dest`, cut to a rounded rectangle it may stick out of.
    void round_image(const Texture &texture, const Rect &dest, const Rect &frame, float radius, Color tint);
    // A texture tinted from left to right (a picture fading out sideways).
    void image_across(const Texture &texture, const Rect &dest, Color left, Color right, const Rect *source = nullptr);
    // A line with round ends (check marks, arrows).
    void segment(float x0, float y0, float x1, float y1, float width, Color color);
    // A glyph from an alpha atlas.
    void glyph(const Texture &atlas, const Rect &dest, const Rect &source, Color color);

    // Everything drawn after this is cut to the rectangle (none: the screen).
    void set_clip(const Rect *clip);

    float scale() const { return m_scale; }

    // Draw calls and shapes since the last call, for the frame-time log.
    void take_counts(uint32_t &draws, uint32_t &quads) {
        draws = m_draws;
        quads = m_quads;
        m_draws = m_quads = 0;
    }

    void set_transform(const Transform &transform) { m_transform = transform; }
    void reset_transform() { m_transform = {}; }

private:
    struct Vertex {
        float x, y; // logical position
        float u, v; // texture coordinates
        float r, g, b, a; // premultiplied
        float lx, ly; // position relative to the shape's centre
        float hx, hy; // the shape's half size
        float radius, soft;
        float mode, ring;
    };
    // A shape of the frame. Nothing is drawn before flush(), which leaves out what
    // the shapes after it hide.
    struct Shape {
        Vertex corners[4]; // top left, top right, bottom left, bottom right
        uint32_t texture = 0, font = 0; // the ones it reads
        Pixels clip;
        bool upright = true; // not a line at some angle: a part of it can be drawn alone
        bool covers = false; // hides what is under it (inside its edge)
    };
    struct Part {
        uint32_t shape;
        Pixels area;
        bool inside; // away from the edge, where the mask changes nothing
    };
    void push_quad(const Rect &in, const Rect &uv, Color top, Color bottom, float radius, float soft, float mode, float ring, const Texture *texture,
        bool across = false, const Rect *frame = nullptr);
    Pixels reach(const Shape &shape) const;
    Pixels within(const Shape &shape, float depth) const;
    void find_parts();
    void add_part(const Shape &shape, const Part &part);
    void flush();

    uint32_t m_program = 0;
    uint32_t m_vao = 0;
    uint32_t m_vbo = 0;
    int m_u_screen = -1;
    int m_u_texture = -1;
    uint32_t m_bound = 0; // the picture on unit 0
    uint32_t m_font_bound = 0; // the font's atlas, on unit 1
    std::vector<Shape> m_shapes;
    std::vector<Part> m_parts; // of m_shapes, the last one drawn first
    std::vector<Pixels> m_hidden, m_pieces;
    std::vector<Vertex> m_vertices;
    Pixels m_clip;
    float m_scale = 1.f;
    Transform m_transform;
    int m_width = 0, m_height = 0;
    uint32_t m_draws = 0, m_quads = 0;
};

} // namespace vfe

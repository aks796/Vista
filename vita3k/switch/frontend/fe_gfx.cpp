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

#include "fe_gfx.h"

#include <glad/glad.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cmath>
#include <cstdio>

namespace vfe {

namespace {

constexpr float LOGICAL_W = 1280.f;
constexpr float LOGICAL_H = 720.f;

// mode 0: a solid shape, 1: an RGBA texture, 2: an alpha texture (glyphs), 3: an RGBA
// texture cut to the circle in it
constexpr float MODE_SOLID = 0.f;
constexpr float MODE_TEXTURE = 1.f;
constexpr float MODE_ALPHA = 2.f;
constexpr float MODE_ROUND = 3.f;

const char *const VERTEX_SHADER = R"(#version 330 core
layout(location = 0) in vec2 a_pos;
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec4 a_shape;
layout(location = 4) in vec4 a_params;
uniform vec2 u_screen;
out vec2 v_uv;
out vec4 v_color;
out vec4 v_shape;
out vec4 v_params;
void main() {
    vec2 ndc = a_pos / u_screen * 2.0 - 1.0;
    gl_Position = vec4(ndc.x, -ndc.y, 0.0, 1.0);
    v_uv = a_uv;
    v_color = a_color;
    v_shape = a_shape;
    v_params = a_params;
}
)";

// The shape is a rounded box (lx, ly from its centre, hx, hy its half size).
// A radius below zero turns the mask off; `soft` is the width of its edge in
// logical pixels (at least one physical pixel); `ring` keeps only a band
// that thick inside the edge.
const char *const FRAGMENT_SHADER = R"(#version 330 core
in vec2 v_uv;
in vec4 v_color;
in vec4 v_shape;
in vec4 v_params;
uniform sampler2D u_texture;
uniform sampler2D u_font;
uniform float u_pixel;
out vec4 o_color;
float rounded_box(vec2 p, vec2 b, float r) {
    vec2 q = abs(p) - b + r;
    return length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - r;
}
void main() {
    vec4 color = v_color;
    float mode = v_params.z;
    if (mode > 0.5) {
        if (mode > 2.5)
            color *= texture(u_texture, v_uv) * clamp((0.5 - length(v_uv - 0.5)) / fwidth(v_uv.x) + 0.5, 0.0, 1.0);
        else if (mode > 1.5)
            color *= texture(u_font, v_uv).r;
        else
            color *= texture(u_texture, v_uv);
    }
    float radius = v_params.x;
    if (radius >= 0.0) {
        float soft = max(v_params.y, u_pixel);
        float d = rounded_box(v_shape.xy, v_shape.zw, radius);
        float mask = 1.0 - smoothstep(-soft * 0.5, soft * 0.5, d);
        if (v_params.w > 0.0)
            mask *= smoothstep(-soft * 0.5, soft * 0.5, d + v_params.w);
        color *= mask;
    }
    o_color = color;
}
)";

uint32_t compile(GLenum type, const char *source) {
    const GLuint shader = glCreateShader(type);
    glShaderSource(shader, 1, &source, nullptr);
    glCompileShader(shader);
    GLint ok = 0;
    glGetShaderiv(shader, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetShaderInfoLog(shader, sizeof(log), nullptr, log);
        std::fprintf(stderr, "frontend: shader: %s\n", log);
        glDeleteShader(shader);
        return 0;
    }
    return shader;
}

Color premultiply(Color c) {
    return { c.r * c.a, c.g * c.a, c.b * c.a, c.a };
}

// Fewer pixels than this are not worth another rectangle.
constexpr int WORTH_CUTTING = 1024;

Pixels intersect(const Pixels &a, const Pixels &b) {
    return { std::max(a.x0, b.x0), std::max(a.y0, b.y0), std::min(a.x1, b.x1), std::min(a.y1, b.y1) };
}

// What is left of `p` around `hole`, a part of it.
std::array<Pixels, 4> around(const Pixels &p, const Pixels &hole) {
    return { { { p.x0, p.y0, p.x1, hole.y0 }, { p.x0, hole.y1, p.x1, p.y1 }, { p.x0, hole.y0, hole.x0, hole.y1 }, { hole.x1, hole.y0, p.x1, hole.y1 } } };
}

// Takes `hole` out of every piece.
void cut(std::vector<Pixels> &pieces, const Pixels &hole, bool upright) {
    for (size_t i = pieces.size(); i-- > 0;) {
        const Pixels p = pieces[i], h = intersect(p, hole);
        if (h.area() == 0 || (h != p && (!upright || h.area() < WORTH_CUTTING)))
            continue;
        pieces.erase(pieces.begin() + i);
        for (const Pixels &rest : around(p, h))
            if (rest.area() > 0)
                pieces.push_back(rest);
    }
}

} // namespace

bool load_gl(void *(*get_proc)(const char *name)) {
    return gladLoadGLLoader(reinterpret_cast<GLADloadproc>(get_proc)) != 0;
}

bool Gfx::init() {
    const GLuint vs = compile(GL_VERTEX_SHADER, VERTEX_SHADER);
    const GLuint fs = compile(GL_FRAGMENT_SHADER, FRAGMENT_SHADER);
    if (!vs || !fs)
        return false;
    m_program = glCreateProgram();
    glAttachShader(m_program, vs);
    glAttachShader(m_program, fs);
    glLinkProgram(m_program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(m_program, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[1024] = {};
        glGetProgramInfoLog(m_program, sizeof(log), nullptr, log);
        std::fprintf(stderr, "frontend: link: %s\n", log);
        return false;
    }
    m_u_screen = glGetUniformLocation(m_program, "u_screen");
    m_u_texture = glGetUniformLocation(m_program, "u_texture");

    glGenVertexArrays(1, &m_vao);
    glGenBuffers(1, &m_vbo);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    const GLsizei stride = sizeof(Vertex);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(offsetof(Vertex, x)));
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(offsetof(Vertex, u)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(offsetof(Vertex, r)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(offsetof(Vertex, lx)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, stride, reinterpret_cast<void *>(offsetof(Vertex, radius)));
    glBindVertexArray(0);

    m_vertices.reserve(6 * 1024);
    return true;
}

void Gfx::shutdown() {
    if (m_vbo)
        glDeleteBuffers(1, &m_vbo);
    if (m_vao)
        glDeleteVertexArrays(1, &m_vao);
    if (m_program)
        glDeleteProgram(m_program);
    m_vbo = m_vao = m_program = 0;
}

void Gfx::begin(int drawable_width, int drawable_height) {
    m_width = drawable_width;
    m_height = drawable_height;
    m_scale = std::min(drawable_width / LOGICAL_W, drawable_height / LOGICAL_H);
    glViewport(0, 0, drawable_width, drawable_height);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glClearColor(0.f, 0.f, 0.f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glUseProgram(m_program);
    glUniform2f(m_u_screen, LOGICAL_W, LOGICAL_H);
    glUniform1i(m_u_texture, 0);
    glUniform1i(glGetUniformLocation(m_program, "u_font"), 1);
    glUniform1f(glGetUniformLocation(m_program, "u_pixel"), 1.f / m_scale);
    glActiveTexture(GL_TEXTURE0);
    glBindVertexArray(m_vao);
    glBindBuffer(GL_ARRAY_BUFFER, m_vbo);
    m_bound = 0;
    m_font_bound = 0;
    m_clip = { 0, 0, m_width, m_height };
}

void Gfx::end() {
    flush();
    glBindVertexArray(0);
    glUseProgram(0);
}

Texture Gfx::create_texture(int width, int height, const uint8_t *rgba, bool mipmaps, bool premultiplied) {
    std::vector<uint8_t> pixels;
    if (!premultiplied) {
        pixels.resize(static_cast<size_t>(width) * height * 4);
        for (size_t i = 0; i < pixels.size(); i += 4) {
            const uint32_t a = rgba[i + 3];
            pixels[i + 0] = static_cast<uint8_t>((rgba[i + 0] * a + 127) / 255);
            pixels[i + 1] = static_cast<uint8_t>((rgba[i + 1] * a + 127) / 255);
            pixels[i + 2] = static_cast<uint8_t>((rgba[i + 2] * a + 127) / 255);
            pixels[i + 3] = static_cast<uint8_t>(a);
        }
        rgba = pixels.data();
    }
    flush();
    Texture texture;
    texture.width = width;
    texture.height = height;
    texture.opaque = true;
    for (size_t i = 3, size = static_cast<size_t>(width) * height * 4; i < size && texture.opaque; i += 4)
        texture.opaque = rgba[i] == 255;
    glGenTextures(1, &texture.id);
    glBindTexture(GL_TEXTURE_2D, texture.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mipmaps ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    if (mipmaps)
        glGenerateMipmap(GL_TEXTURE_2D);
    m_bound = texture.id;
    return texture;
}

Texture Gfx::create_alpha_texture(int width, int height) {
    flush();
    Texture texture;
    texture.width = width;
    texture.height = height;
    std::vector<uint8_t> zero(static_cast<size_t>(width) * height, 0);
    glGenTextures(1, &texture.id);
    glBindTexture(GL_TEXTURE_2D, texture.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, width, height, 0, GL_RED, GL_UNSIGNED_BYTE, zero.data());
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    m_bound = texture.id;
    return texture;
}

void Gfx::update_alpha_texture(const Texture &texture, int x, int y, int width, int height, const uint8_t *pixels) {
    flush();
    glBindTexture(GL_TEXTURE_2D, texture.id);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glTexSubImage2D(GL_TEXTURE_2D, 0, x, y, width, height, GL_RED, GL_UNSIGNED_BYTE, pixels);
    m_bound = texture.id;
}

void Gfx::destroy_texture(Texture &texture) {
    if (!texture.id)
        return;
    flush();
    glDeleteTextures(1, &texture.id);
    if (m_bound == texture.id)
        m_bound = 0;
    if (m_font_bound == texture.id)
        m_font_bound = 0;
    texture = {};
}

void Gfx::push_quad(const Rect &in, const Rect &uv, Color top, Color bottom, float radius, float soft, float mode, float ring, const Texture *texture,
    bool across, const Rect *frame) {
    const Transform &xf = m_transform;
    if (xf.alpha <= 0.f || (top.a <= 0.f && bottom.a <= 0.f))
        return;
    const float s = xf.scale;
    const auto moved = [&](const Rect &b) { return Rect{ (b.x - xf.ox) * s + xf.ox + xf.tx, (b.y - xf.oy) * s + xf.oy + xf.ty, b.w * s, b.h * s }; };
    const Rect r = moved(in), mask = frame ? moved(*frame) : r;
    radius = radius >= 0.f ? radius * s : radius;
    soft *= s;
    ring *= s;
    // The quad grows by the soft edge so a shadow is not cut off; the shape
    // keeps its own size.
    const float grow = soft > 1.5f ? soft : 0.f;
    const Rect q{ r.x - grow, r.y - grow, r.w + grow * 2, r.h + grow * 2 };
    const float hx = mask.w * 0.5f, hy = mask.h * 0.5f;
    const float cx = mask.cx(), cy = mask.cy();
    const Color t = premultiply(top.with_alpha(xf.alpha)), b = premultiply(bottom.with_alpha(xf.alpha));
    // Texture coordinates follow the quad's growth (only solid shapes grow).
    const auto vertex = [&](float x, float y, float u, float v, const Color &c) {
        return Vertex{ x, y, u, v, c.r, c.g, c.b, c.a, x - cx, y - cy, hx, hy, radius, soft, mode, ring };
    };
    const float u0 = uv.x, v0 = uv.y, u1 = uv.x + uv.w, v1 = uv.y + uv.h;
    // The gradient runs over the shape, so the grown margin takes the end colours.
    // Across: the first colour on the left, the second on the right.
    const Color &tl = t, &tr = across ? b : t, &bl = across ? t : b, &br = b;
    if (q.w <= 0.f || q.h <= 0.f)
        return;
    Shape shape;
    shape.corners[0] = vertex(q.x, q.y, u0, v0, tl);
    shape.corners[1] = vertex(q.x + q.w, q.y, u1, v0, tr);
    shape.corners[2] = vertex(q.x, q.y + q.h, u0, v1, bl);
    shape.corners[3] = vertex(q.x + q.w, q.y + q.h, u1, v1, br);
    // Solid shapes read no texture, and glyphs read the font's atlas on its own
    // unit, so neither ends a draw call.
    if (mode == MODE_TEXTURE || mode == MODE_ROUND)
        shape.texture = texture->id;
    else if (mode == MODE_ALPHA)
        shape.font = texture->id;
    shape.clip = m_clip;
    shape.covers = ring <= 0.f && std::min(t.a, b.a) >= 1.f && (mode == MODE_SOLID || (mode == MODE_TEXTURE && texture->opaque));
    m_shapes.push_back(shape);
}

// The pixels a shape may touch.
Pixels Gfx::reach(const Shape &shape) const {
    const Vertex *const c = shape.corners;
    float x0 = std::min({ c[0].x, c[1].x, c[2].x, c[3].x }), x1 = std::max({ c[0].x, c[1].x, c[2].x, c[3].x });
    float y0 = std::min({ c[0].y, c[1].y, c[2].y, c[3].y }), y1 = std::max({ c[0].y, c[1].y, c[2].y, c[3].y });
    if (shape.upright && c->radius >= 0.f) { // the mask ends half the soft edge outside the shape
        const float cx = c->x - c->lx, cy = c->y - c->ly, edge = std::max(c->soft, 1.f / m_scale) * 0.5f;
        x0 = std::max(x0, cx - c->hx - edge);
        x1 = std::min(x1, cx + c->hx + edge);
        y0 = std::max(y0, cy - c->hy - edge);
        y1 = std::min(y1, cy + c->hy + edge);
    }
    const float sx = m_width / LOGICAL_W, sy = m_height / LOGICAL_H;
    return intersect(shape.clip, { static_cast<int>(std::floor(x0 * sx)), static_cast<int>(std::floor(y0 * sy)), static_cast<int>(std::ceil(x1 * sx)),
                                     static_cast<int>(std::ceil(y1 * sy)) });
}

// The largest rectangle of pixels that lie at least `depth` inside an upright shape's edge.
Pixels Gfx::within(const Shape &shape, float depth) const {
    const Vertex &c = shape.corners[0];
    const float sx = m_width / LOGICAL_W, sy = m_height / LOGICAL_H;
    const float inset = c.radius < 0.f ? 0.f : std::max(depth, c.radius - (c.radius - depth) * 0.70710678f);
    const float cx = c.x - c.lx, cy = c.y - c.ly, hx = c.hx - inset, hy = c.hy - inset;
    // a pixel counts where its centre is; without a mask, one right on the edge may not be drawn
    const float slack = c.radius < 0.f ? -0.01f : 0.001f;
    return intersect(shape.clip, { static_cast<int>(std::ceil((cx - hx) * sx - 0.5f - slack)), static_cast<int>(std::ceil((cy - hy) * sy - 0.5f - slack)),
                                     static_cast<int>(std::floor((cx + hx) * sx - 0.5f + slack)) + 1, static_cast<int>(std::floor((cy + hy) * sy - 0.5f + slack)) + 1 });
}

// From the front to the back, the parts of each shape that can be seen: not what a
// later shape hides, nor the empty middle of an outline. The part inside the edge
// is kept apart, as it needs no mask.
void Gfx::find_parts() {
    m_parts.clear();
    m_hidden.clear();
    const int screen = m_width * m_height;
    for (size_t i = m_shapes.size(); i-- > 0;) {
        const Shape &shape = m_shapes[i];
        const Vertex &c = shape.corners[0];
        m_pieces.assign(1, reach(shape));
        for (size_t h = 0; h < m_hidden.size() && !m_pieces.empty(); h++)
            cut(m_pieces, m_hidden[h], shape.upright);
        const float edge = std::max(c.soft, 1.f / m_scale) * 0.5f;
        if (shape.upright && c.ring > 0.f)
            cut(m_pieces, within(shape, c.ring + edge), true);
        const Pixels inside = shape.upright && c.ring <= 0.f ? within(shape, edge) : Pixels{};
        for (const Pixels &piece : m_pieces) {
            const Pixels middle = intersect(piece, inside);
            if (piece.area() == 0)
                continue;
            if (middle == piece || c.radius < 0.f || middle.area() < WORTH_CUTTING) {
                m_parts.push_back({ static_cast<uint32_t>(i), piece, middle == piece });
                continue;
            }
            m_parts.push_back({ static_cast<uint32_t>(i), middle, true });
            for (const Pixels &rest : around(piece, middle))
                if (rest.area() > 0)
                    m_parts.push_back({ static_cast<uint32_t>(i), rest, false });
        }
        if (!shape.covers || inside.area() < WORTH_CUTTING)
            continue;
        if (inside.area() == screen)
            break; // nothing under it is seen
        if (std::none_of(m_hidden.begin(), m_hidden.end(), [&](const Pixels &hidden) { return intersect(hidden, inside) == inside; }))
            m_hidden.push_back(inside);
    }
}

void Gfx::add_part(const Shape &shape, const Part &part) {
    const Vertex *const c = shape.corners;
    Vertex v[4] = { c[0], c[1], c[2], c[3] };
    if (shape.upright) {
        // The part's corners, between the shape's own.
        const float px = LOGICAL_W / m_width, py = LOGICAL_H / m_height;
        const float x[2] = { std::max(c[0].x, part.area.x0 * px), std::min(c[3].x, part.area.x1 * px) };
        const float y[2] = { std::max(c[0].y, part.area.y0 * py), std::min(c[3].y, part.area.y1 * py) };
        const bool whole = x[0] == c[0].x && x[1] == c[3].x && y[0] == c[0].y && y[1] == c[3].y;
        for (int i = 0; i < 4; i++) {
            if (part.inside)
                v[i].radius = -1.f;
            if (whole)
                continue;
            const float fx = (x[i & 1] - c[0].x) / (c[3].x - c[0].x), fy = (y[i >> 1] - c[0].y) / (c[3].y - c[0].y);
            const auto between = [&](float Vertex::*m) {
                const float top = c[0].*m + (c[1].*m - c[0].*m) * fx, bottom = c[2].*m + (c[3].*m - c[2].*m) * fx;
                return top + (bottom - top) * fy;
            };
            v[i].x = x[i & 1];
            v[i].y = y[i >> 1];
            for (float Vertex::*m : { &Vertex::u, &Vertex::v, &Vertex::r, &Vertex::g, &Vertex::b, &Vertex::a, &Vertex::lx, &Vertex::ly })
                v[i].*m = between(m);
        }
    }
    for (const int i : { 0, 1, 2, 1, 3, 2 })
        m_vertices.push_back(v[i]);
}

void Gfx::flush() {
    if (m_shapes.empty())
        return;
    find_parts();
    m_vertices.clear();
    for (size_t i = m_parts.size(); i-- > 0;)
        add_part(m_shapes[m_parts[i].shape], m_parts[i]);
    glBufferData(GL_ARRAY_BUFFER, static_cast<GLsizeiptr>(m_vertices.size() * sizeof(Vertex)), m_vertices.data(), GL_STREAM_DRAW);

    GLint first = 0, count = 0;
    const auto draw = [&] {
        if (count > 0) {
            glDrawArrays(GL_TRIANGLES, first, count);
            m_draws++;
        }
        first += count;
        count = 0;
    };
    const Pixels screen{ 0, 0, m_width, m_height };
    Pixels clip = screen;
    bool blend = true;
    for (size_t i = m_parts.size(); i-- > 0;) {
        const Part &part = m_parts[i];
        const Shape &shape = m_shapes[part.shape];
        if (shape.texture && shape.texture != m_bound) {
            draw();
            glBindTexture(GL_TEXTURE_2D, shape.texture);
            m_bound = shape.texture;
        }
        if (shape.font && shape.font != m_font_bound) {
            draw();
            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, shape.font);
            glActiveTexture(GL_TEXTURE0);
            m_font_bound = shape.font;
        }
        if (shape.clip != clip) {
            draw();
            clip = shape.clip;
            if (clip == screen)
                glDisable(GL_SCISSOR_TEST);
            else
                glEnable(GL_SCISSOR_TEST);
            glScissor(clip.x0, m_height - clip.y1, std::max(clip.x1 - clip.x0, 0), std::max(clip.y1 - clip.y0, 0));
        }
        // A large opaque shape (the wallpaper) does not read the picture under it.
        const Vertex *const c = shape.corners;
        const bool large = (c[3].x - c[0].x) * (c[3].y - c[0].y) >= LOGICAL_W * LOGICAL_H / 16.f;
        const bool blended = !(shape.covers && part.inside && large);
        if (blended != blend) {
            draw();
            blend = blended;
            if (blend)
                glEnable(GL_BLEND);
            else
                glDisable(GL_BLEND);
        }
        count += 6;
    }
    draw();
    glEnable(GL_BLEND);
    glDisable(GL_SCISSOR_TEST);
    m_quads += static_cast<uint32_t>(m_shapes.size());
    m_shapes.clear();
}

void Gfx::rounded_rect(const Rect &rect, float radius, Color top, Color bottom, float softness) {
    push_quad(rect, { 0, 0, 1, 1 }, top, bottom, std::max(radius, 0.f), softness, MODE_SOLID, 0.f, nullptr);
}

void Gfx::rounded_rect_across(const Rect &rect, float radius, Color left, Color right) {
    push_quad(rect, { 0, 0, 1, 1 }, left, right, std::max(radius, 0.f), 1.f, MODE_SOLID, 0.f, nullptr, true);
}

void Gfx::rounded_outline(const Rect &rect, float radius, float width, Color color) {
    push_quad(rect, { 0, 0, 1, 1 }, color, color, std::max(radius, 0.f), 1.f, MODE_SOLID, width, nullptr);
}

void Gfx::image(const Texture &texture, const Rect &dest, float radius, Color tint, const Rect *source) {
    if (!texture)
        return;
    Rect uv{ 0, 0, 1, 1 };
    if (source)
        uv = { source->x / texture.width, source->y / texture.height, source->w / texture.width, source->h / texture.height };
    push_quad(dest, uv, tint, tint, radius > 0.f ? radius : -1.f, 1.f, MODE_TEXTURE, 0.f, &texture);
}

void Gfx::round_image(const Texture &texture, const Rect &dest, const Rect &frame, float radius, Color tint) {
    if (texture)
        push_quad(dest, { 0, 0, 1, 1 }, tint, tint, radius, 1.f, MODE_ROUND, 0.f, &texture, false, &frame);
}

void Gfx::image_across(const Texture &texture, const Rect &dest, Color left, Color right, const Rect *source) {
    if (!texture)
        return;
    Rect uv{ 0, 0, 1, 1 };
    if (source)
        uv = { source->x / texture.width, source->y / texture.height, source->w / texture.width, source->h / texture.height };
    push_quad(dest, uv, left, right, -1.f, 1.f, MODE_TEXTURE, 0.f, &texture, true);
}

void Gfx::segment(float x0, float y0, float x1, float y1, float width, Color color) {
    const Transform &xf = m_transform;
    if (xf.alpha <= 0.f)
        return;
    const float s = xf.scale;
    const auto map = [&](float &x, float &y) {
        x = (x - xf.ox) * s + xf.ox + xf.tx;
        y = (y - xf.oy) * s + xf.oy + xf.ty;
    };
    map(x0, y0);
    map(x1, y1);
    width *= s;
    const float dx = x1 - x0, dy = y1 - y0;
    const float length = std::max(std::sqrt(dx * dx + dy * dy), 0.001f);
    const float tx = dx / length, ty = dy / length; // along
    const float nx = -ty, ny = tx; // across
    // A capsule in the segment's own frame; the quad leaves a pixel for its edge.
    const float hx = length * 0.5f + width * 0.5f, hy = width * 0.5f;
    const float pad = 1.5f / m_scale;
    const float ex = hx + pad, ey = hy + pad;
    const float cx = (x0 + x1) * 0.5f, cy = (y0 + y1) * 0.5f;
    const Color c = premultiply(color.with_alpha(xf.alpha));
    const auto vertex = [&](float a, float b) {
        return Vertex{ cx + tx * a + nx * b, cy + ty * a + ny * b, 0.f, 0.f, c.r, c.g, c.b, c.a, a, b, hx, hy, hy, 1.f, MODE_SOLID, 0.f };
    };
    Shape shape;
    shape.corners[0] = vertex(-ex, -ey);
    shape.corners[1] = vertex(ex, -ey);
    shape.corners[2] = vertex(-ex, ey);
    shape.corners[3] = vertex(ex, ey);
    shape.clip = m_clip;
    shape.upright = false;
    m_shapes.push_back(shape);
}

void Gfx::glyph(const Texture &atlas, const Rect &dest, const Rect &source, Color color) {
    const Rect uv{ source.x / atlas.width, source.y / atlas.height, source.w / atlas.width, source.h / atlas.height };
    push_quad(dest, uv, color, color, -1.f, 1.f, MODE_ALPHA, 0.f, &atlas);
}

void Gfx::set_clip(const Rect *clip) {
    if (!clip) {
        m_clip = { 0, 0, m_width, m_height };
        return;
    }
    const float ox = (m_width - LOGICAL_W * m_scale) * 0.5f;
    const float oy = (m_height - LOGICAL_H * m_scale) * 0.5f;
    const int x = static_cast<int>(ox + clip->x * m_scale);
    const int w = static_cast<int>(clip->w * m_scale);
    const int h = static_cast<int>(clip->h * m_scale);
    const int y = static_cast<int>(m_height - (oy + (clip->y + clip->h) * m_scale));
    m_clip = intersect({ 0, 0, m_width, m_height }, { x, m_height - y - std::max(h, 0), x + std::max(w, 0), m_height - y });
}

} // namespace vfe

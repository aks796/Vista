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

// The wallpapers are painted here, pixel by pixel, in the spirit of the glossy
// skies and light ribbons of the late 2000s; the glass and bubbles over them
// are today's.

#include "fe_look.h"

#include <algorithm>
#include <string>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include <dirent.h>
#include <sys/stat.h>

namespace vfe {

namespace {

constexpr float SCREEN_W = 1280.f;
constexpr float SCREEN_H = 720.f;
constexpr float PI = 3.14159265f;

Color WHITE_A(float alpha) { return { 1, 1, 1, alpha }; }
float ease(float t) {
    t = 1.f - std::clamp(t, 0.f, 1.f);
    return 1.f - t * t * t;
}

struct V3 {
    float r = 0, g = 0, b = 0;
};
V3 hexv(uint32_t rgb) { return { ((rgb >> 16) & 0xFF) / 255.f, ((rgb >> 8) & 0xFF) / 255.f, (rgb & 0xFF) / 255.f }; }
V3 mix(V3 a, V3 b, float t) { return { a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t }; }
V3 scale(V3 a, float k) { return { a.r * k, a.g * k, a.b * k }; }
// Light added the way a screen blend adds it: bright, never past white.
V3 screen(V3 base, V3 light, float k) {
    k = std::clamp(k, 0.f, 1.f);
    return { 1.f - (1.f - base.r) * (1.f - light.r * k), 1.f - (1.f - base.g) * (1.f - light.g * k), 1.f - (1.f - base.b) * (1.f - light.b * k) };
}
float smooth(float e0, float e1, float x) {
    const float t = std::clamp((x - e0) / (e1 - e0), 0.f, 1.f);
    return t * t * (3.f - 2.f * t);
}
float gauss(float d, float width) { return std::exp(-(d * d) / (width * width)); }
uint32_t hash(uint32_t x) {
    x ^= x >> 16;
    x *= 0x7feb352dU;
    x ^= x >> 15;
    x *= 0x846ca68bU;
    x ^= x >> 16;
    return x;
}
float hash01(int x, int y, int seed = 0) { return (hash(static_cast<uint32_t>(x) * 73856093u ^ static_cast<uint32_t>(y) * 19349663u ^ static_cast<uint32_t>(seed) * 83492791u) & 0xFFFFFF) / 16777215.f; }

// Smooth value noise, for the ribbons' and curtains' unevenness.
float noise(float x, float y, int seed) {
    const int xi = static_cast<int>(std::floor(x)), yi = static_cast<int>(std::floor(y));
    const float fx = x - xi, fy = y - yi;
    const float u = fx * fx * (3 - 2 * fx), v = fy * fy * (3 - 2 * fy);
    const float a = hash01(xi, yi, seed), b = hash01(xi + 1, yi, seed), c = hash01(xi, yi + 1, seed), d = hash01(xi + 1, yi + 1, seed);
    return a + (b - a) * u + (c - a) * v + (a - b - c + d) * u * v;
}

struct Ribbon {
    float base, amp, freq, phase, amp2, freq2, phase2, width;
    V3 color;
    float strength, glow;
};

// A ribbon of light across the picture: its centre line waves, it is brightest
// on that line and glows softly around it.
float ribbon_light(const Ribbon &r, float u, float v) {
    const float centre = r.base + r.amp * std::sin(r.freq * u * PI + r.phase) + r.amp2 * std::sin(r.freq2 * u * PI + r.phase2);
    const float width = r.width * (0.75f + 0.5f * (0.5f + 0.5f * std::sin(u * 3.1f + r.phase)));
    const float d = v - centre;
    return gauss(d, width) * r.strength + gauss(d, width * 4.f) * r.glow;
}

struct Bokeh {
    float x, y, radius, alpha;
    V3 color;
};

std::vector<Bokeh> make_bokeh(int count, int seed, float y_min, float y_max, V3 a, V3 b) {
    std::vector<Bokeh> out;
    for (int i = 0; i < count; i++) {
        Bokeh k;
        k.x = hash01(i, 1, seed) * 1.78f;
        k.y = y_min + hash01(i, 2, seed) * (y_max - y_min);
        k.radius = 0.008f + std::pow(hash01(i, 3, seed), 2.2f) * 0.06f;
        k.alpha = 0.05f + hash01(i, 4, seed) * 0.13f;
        k.color = mix(a, b, hash01(i, 5, seed));
        out.push_back(k);
    }
    return out;
}

// Out-of-focus lights: soft discs with a slightly brighter edge.
V3 add_bokeh(V3 c, const std::vector<Bokeh> &bokeh, float x, float y) {
    for (const Bokeh &k : bokeh) {
        const float dx = x - k.x, dy = y - k.y;
        if (std::fabs(dx) > k.radius * 1.1f || std::fabs(dy) > k.radius * 1.1f)
            continue;
        const float d = std::sqrt(dx * dx + dy * dy) / k.radius;
        if (d >= 1.05f)
            continue;
        const float disc = 1.f - smooth(0.86f, 1.02f, d);
        const float rim = gauss(d - 0.9f, 0.08f) * 0.6f;
        c = screen(c, k.color, k.alpha * (disc * 0.8f + rim));
    }
    return c;
}

using Painter = V3 (*)(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh);

// Blue sky and light ribbons over a green glow, glossy and bright.
V3 paint_aero(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh) {
    V3 c = v < 0.55f ? mix(hexv(0x0a3a6e), hexv(0x1784c4), smooth(0.f, 0.55f, v))
                     : mix(hexv(0x1784c4), hexv(0x0b5a7e), smooth(0.55f, 1.f, v));
    c = screen(c, hexv(0xbff0ff), 0.42f * gauss(std::hypot(u - 0.8f, (v - 0.08f) * 0.8f), 0.42f)); // the sky's bright corner
    c = screen(c, hexv(0x46e39a), 0.55f * gauss(v - 1.08f, 0.28f) * (0.55f + 0.45f * u)); // green light from below
    static const Ribbon ribbons[] = {
        { 0.63f, 0.09f, 2.0f, 0.5f, 0.035f, 5.2f, 1.3f, 0.030f, hexv(0xc9f6ff), 0.55f, 0.20f },
        { 0.72f, 0.07f, 1.6f, 2.2f, 0.030f, 4.1f, 0.4f, 0.040f, hexv(0x8dffcf), 0.45f, 0.18f },
        { 0.585f, 0.11f, 2.1f, 0.3f, 0.020f, 6.0f, 2.0f, 0.0055f, hexv(0xffffff), 0.75f, 0.10f },
        { 0.81f, 0.05f, 2.8f, 1.1f, 0.020f, 6.6f, 0.7f, 0.022f, hexv(0x7fe8ff), 0.35f, 0.14f },
    };
    for (const Ribbon &r : ribbons)
        c = screen(c, r.color, ribbon_light(r, u, v) * (0.75f + 0.25f * noise(u * 6.f, v * 3.f, 7)));
    // Rays from the bright corner.
    const float angle = std::atan2(v + 0.1f, u - 0.95f);
    const float rays = std::pow(0.5f + 0.5f * std::sin(angle * 23.f + noise(angle * 6.f, 0.f, 3) * 4.f), 6.f);
    c = screen(c, hexv(0xe8fbff), rays * 0.07f * (1.f - smooth(0.f, 0.85f, v)));
    return add_bokeh(c, bokeh, x, y);
}

// Curtains of green and violet light over a night sky.
V3 paint_aurora(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh) {
    V3 c = mix(hexv(0x040816), hexv(0x0b1d33), smooth(0.f, 1.f, v));
    // Stars.
    const int sx = static_cast<int>(x * 380.f), sy = static_cast<int>(y * 380.f);
    if (hash01(sx, sy, 11) > 0.9965f)
        c = screen(c, hexv(0xffffff), (0.3f + 0.7f * hash01(sx, sy, 12)) * (1.f - v));
    for (int band = 0; band < 3; band++) {
        const float base = 0.42f + band * 0.09f + 0.08f * std::sin(u * PI * (1.3f + band * 0.4f) + band * 1.7f)
            + 0.03f * std::sin(u * PI * 5.f + band);
        const float above = base - v; // the curtain hangs up from its bright foot
        if (above < -0.05f)
            continue;
        const float foot = gauss(above, 0.035f);
        const float hang = above > 0.f ? std::exp(-above / (0.2f + 0.06f * band)) : gauss(above, 0.02f);
        const float rays = 0.35f + 0.65f * std::pow(noise(u * 46.f + band * 9.f, 0.5f, 21 + band), 2.f);
        const float k = (foot * 0.35f + hang * 0.7f) * rays * (0.55f + 0.45f * noise(u * 2.5f, band, 5));
        const V3 color = mix(hexv(band == 1 ? 0x48ffc0 : 0x3df59a), hexv(band == 2 ? 0xc06bff : 0x7a5cff), smooth(0.f, 0.22f, above));
        c = screen(c, color, k * 0.8f);
    }
    c = screen(c, hexv(0x1aa58c), 0.35f * gauss(v - 1.05f, 0.22f));
    return add_bokeh(c, bokeh, x, y);
}

// Under clear water: light shafts and the rippling web of caustics.
V3 paint_lagoon(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh) {
    V3 c = mix(hexv(0x1aa7c4), hexv(0x03304f), smooth(0.f, 1.f, v));
    const float wx = x * 9.f + 0.8f * std::sin(y * 7.f), wy = y * 9.f + 0.8f * std::sin(x * 6.f);
    const float web = std::pow(1.f - std::fabs(std::sin(wx + std::sin(wy * 1.3f)) * std::sin(wy + std::sin(wx * 1.1f))), 9.f);
    c = screen(c, hexv(0xd8fffb), web * 0.32f * (1.f - smooth(0.05f, 0.75f, v)));
    const float shaft = std::pow(0.5f + 0.5f * std::sin((u - v * 0.35f) * 26.f + noise(u * 4.f, 0.f, 9) * 5.f), 10.f);
    c = screen(c, hexv(0xbff8ff), shaft * 0.16f * (1.f - smooth(0.f, 0.9f, v)));
    c = screen(c, hexv(0xffffff), 0.3f * gauss(std::hypot(u - 0.35f, v + 0.15f), 0.45f));
    return add_bokeh(c, bokeh, x, y);
}

// A sunset seen through glass: indigo into rose into amber, with soft ribbons.
V3 paint_dusk(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh) {
    V3 c = v < 0.5f ? mix(hexv(0x1e1650), hexv(0x8e3a77), smooth(0.f, 0.5f, v))
                    : mix(hexv(0x8e3a77), hexv(0xe9894f), smooth(0.5f, 1.f, v));
    c = screen(c, hexv(0xffd08a), 0.6f * gauss(std::hypot(u - 0.72f, (v - 0.92f) * 1.3f), 0.32f));
    static const Ribbon ribbons[] = {
        { 0.6f, 0.08f, 1.8f, 1.0f, 0.03f, 4.6f, 0.2f, 0.028f, hexv(0xffd6e8), 0.45f, 0.16f },
        { 0.69f, 0.06f, 2.3f, 2.4f, 0.02f, 5.4f, 1.1f, 0.006f, hexv(0xffffff), 0.6f, 0.08f },
    };
    for (const Ribbon &r : ribbons)
        c = screen(c, r.color, ribbon_light(r, u, v));
    return add_bokeh(c, bokeh, x, y);
}

// Quiet charcoal with a little silver light.
V3 paint_graphite(float u, float v, float x, float y, const std::vector<Bokeh> &bokeh) {
    V3 c = mix(hexv(0x24282f), hexv(0x0b0c0f), smooth(0.f, 1.f, v));
    c = screen(c, hexv(0x9fb4cc), 0.18f * gauss(std::hypot(u - 0.25f, v - 0.1f), 0.5f));
    static const Ribbon ribbon{ 0.66f, 0.07f, 1.7f, 0.8f, 0.02f, 4.9f, 2.0f, 0.004f, hexv(0xdfe8f2), 0.35f, 0.05f };
    c = screen(c, ribbon.color, ribbon_light(ribbon, u, v));
    return add_bokeh(c, bokeh, x, y);
}

struct Builtin {
    const char *name;
    Painter paint;
    int seed;
    uint32_t bokeh_a, bokeh_b;
    int bokeh_count;
};
constexpr Builtin BUILTINS[] = {
    { "aero", paint_aero, 3, 0xffffff, 0xaef4ff, 28 },
    { "aurora", paint_aurora, 5, 0x9fffd8, 0xd7c2ff, 8 },
    { "lagoon", paint_lagoon, 9, 0xffffff, 0xc9fffa, 26 },
    { "dusk", paint_dusk, 13, 0xffe3c4, 0xffc4dd, 22 },
    { "graphite", paint_graphite, 17, 0xffffff, 0xc8d6e6, 14 },
};

} // namespace

std::vector<std::string> builtin_wallpapers() {
    std::vector<std::string> names;
    for (const Builtin &b : BUILTINS)
        names.push_back(b.name);
    return names;
}

bool is_builtin_wallpaper(const std::string &name) {
    for (const Builtin &b : BUILTINS)
        if (name == b.name)
            return true;
    return false;
}

Image make_wallpaper(const std::string &name, int width, int height) {
    const Builtin *builtin = &BUILTINS[0];
    for (const Builtin &b : BUILTINS)
        if (name == b.name)
            builtin = &b;
    Image image;
    image.width = width;
    image.height = height;
    image.rgba.resize(static_cast<size_t>(width) * height * 4);
    const float aspect = static_cast<float>(width) / height;
    const std::vector<Bokeh> bokeh = make_bokeh(builtin->bokeh_count, builtin->seed, 0.05f, 0.95f, hexv(builtin->bokeh_a), hexv(builtin->bokeh_b));
    for (int py = 0; py < height; py++) {
        for (int px = 0; px < width; px++) {
            const float u = (px + 0.5f) / width, v = (py + 0.5f) / height;
            V3 c = builtin->paint(u, v, u * aspect, v, bokeh);
            // Darker toward the corners, and dithered so the gradients never band.
            const float corner = std::hypot((u - 0.5f) * 1.2f, v - 0.45f);
            c = scale(c, 1.f - 0.32f * smooth(0.45f, 1.05f, corner));
            const float dither = (hash01(px, py, 99) - 0.5f) * 1.6f;
            uint8_t *out = &image.rgba[(static_cast<size_t>(py) * width + px) * 4];
            out[0] = static_cast<uint8_t>(std::clamp(c.r * 255.f + dither, 0.f, 255.f));
            out[1] = static_cast<uint8_t>(std::clamp(c.g * 255.f + dither, 0.f, 255.f));
            out[2] = static_cast<uint8_t>(std::clamp(c.b * 255.f + dither, 0.f, 255.f));
            out[3] = 255;
        }
    }
    return image;
}

namespace {

constexpr int WALLPAPER_SIDE = 1920;

// A picture as the wallpaper needs it: cut to the screen's shape (a little off, as a Vita
// theme's are, it is only stretched) and no larger than the TV's 1080p.
Image screen_shaped(Image source) {
    constexpr float SCREEN = SCREEN_W / SCREEN_H, NEAR = 1.06f;
    const float shape = static_cast<float>(source.width) / static_cast<float>(source.height);
    Image cut;
    cut.width = shape > SCREEN * NEAR ? std::max(1, static_cast<int>(source.height * SCREEN)) : source.width;
    cut.height = shape < SCREEN / NEAR ? std::max(1, static_cast<int>(source.width / SCREEN)) : source.height;
    if (cut.width != source.width || cut.height != source.height) {
        const size_t x0 = static_cast<size_t>(source.width - cut.width) / 2, y0 = static_cast<size_t>(source.height - cut.height) / 2;
        cut.rgba.resize(static_cast<size_t>(cut.width) * cut.height * 4);
        for (size_t y = 0; y < static_cast<size_t>(cut.height); y++)
            std::memcpy(&cut.rgba[y * cut.width * 4], &source.rgba[((y + y0) * source.width + x0) * 4], static_cast<size_t>(cut.width) * 4);
        source = std::move(cut);
    }
    return fitted(std::move(source), WALLPAPER_SIDE);
}

} // namespace

Image theme_wallpaper(const Theme &theme) {
    if (theme.wallpaper == "game")
        return {};
    if (!is_builtin_wallpaper(theme.wallpaper)) {
        Image image = load_image(theme.wallpaper);
        if (image) {
            for (size_t i = 3; i < image.rgba.size(); i += 4)
                image.rgba[i] = 255;
            return screen_shaped(std::move(image));
        }
    }
    return make_wallpaper(is_builtin_wallpaper(theme.wallpaper) ? theme.wallpaper : "aero", 800, 450);
}

namespace {

// Raise when a built-in wallpaper's painting changes, so old copies are made again.
constexpr uint32_t WALLPAPER_VERSION = 2;

std::string wallpaper_cache_path(const Theme &theme, const std::string &dir) {
    if (dir.empty() || theme.wallpaper == "game")
        return {};
    if (is_builtin_wallpaper(theme.wallpaper))
        return dir + "/wallpaper-" + theme.wallpaper + "-" + std::to_string(WALLPAPER_VERSION) + ".bin";
    // A picture of the user's: its name, size and time say when it changed, and the size
    // of the copy how it was made.
    struct stat st{};
    if (stat(theme.wallpaper.c_str(), &st) != 0)
        return {};
    uint32_t h = 2166136261u;
    for (const char c : theme.wallpaper + "|" + std::to_string(st.st_size) + "|" + std::to_string(st.st_mtime) + "|" + std::to_string(WALLPAPER_SIDE))
        h = (h ^ static_cast<uint8_t>(c)) * 16777619u;
    char name[64];
    std::snprintf(name, sizeof(name), "/wallpaper-picture-%08x.bin", h);
    return dir + name;
}

// Every picture looked at in Settings is kept: the oldest go once there are more than a
// Vita theme's ten and a few. (wallpaper-file-: of older versions, at their full size.)
void tidy_wallpapers(const std::string &dir) {
    std::vector<std::pair<time_t, std::string>> kept;
    if (DIR *folder = opendir(dir.c_str())) {
        while (const dirent *entry = readdir(folder)) {
            const std::string name = entry->d_name, path = dir + "/" + name;
            struct stat st{};
            if (name.starts_with("wallpaper-file-"))
                kept.push_back({ 0, path });
            else if (name.starts_with("wallpaper-picture-") && stat(path.c_str(), &st) == 0)
                kept.push_back({ st.st_mtime, path });
        }
        closedir(folder);
    }
    std::sort(kept.begin(), kept.end());
    for (size_t i = 0; i < kept.size() && (kept[i].first == 0 || kept.size() - i > 14); i++)
        std::remove(kept[i].second.c_str());
}

bool read_image(FILE *f, Image &image) {
    uint32_t size[2] = {};
    if (std::fread(size, sizeof(size), 1, f) != 1 || size[0] == 0 || size[1] == 0 || size[0] > 4096 || size[1] > 4096)
        return false;
    image.width = static_cast<int>(size[0]);
    image.height = static_cast<int>(size[1]);
    image.rgba.resize(static_cast<size_t>(size[0]) * size[1] * 4);
    return std::fread(image.rgba.data(), 1, image.rgba.size(), f) == image.rgba.size();
}

void write_image(FILE *f, const Image &image) {
    const uint32_t size[2] = { static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height) };
    std::fwrite(size, sizeof(size), 1, f);
    std::fwrite(image.rgba.data(), 1, image.rgba.size(), f);
}

} // namespace

bool wallpaper_cached(const Theme &theme, const std::string &cache_dir) {
    const std::string path = wallpaper_cache_path(theme, cache_dir);
    struct stat st{};
    return !path.empty() && stat(path.c_str(), &st) == 0;
}

bool cached_wallpaper(const Theme &theme, const std::string &cache_dir, Image &full, Image &blur) {
    const std::string path = wallpaper_cache_path(theme, cache_dir);
    if (path.empty())
        return false;
    FILE *f = std::fopen(path.c_str(), "rb");
    if (!f)
        return false;
    char magic[4] = {};
    const bool ok = std::fread(magic, 4, 1, f) == 1 && std::memcmp(magic, "VWP1", 4) == 0 && read_image(f, full) && read_image(f, blur);
    std::fclose(f);
    if (!ok) {
        full = {};
        blur = {};
    }
    return ok;
}

void make_theme_wallpaper(const Theme &theme, const std::string &cache_dir, Image &full, Image &blur) {
    if (cached_wallpaper(theme, cache_dir, full, blur))
        return;
    full = theme_wallpaper(theme);
    blur = blurred(full, 192, 4);
    const std::string path = wallpaper_cache_path(theme, cache_dir);
    if (path.empty() || !full || !blur)
        return;
    mkdir(cache_dir.c_str(), 0777);
    const std::string temporary = path + ".part";
    if (FILE *f = std::fopen(temporary.c_str(), "wb")) {
        std::fwrite("VWP1", 4, 1, f);
        write_image(f, full);
        write_image(f, blur);
        const bool ok = std::fclose(f) == 0;
        // The SD card's rename does not replace a file: the old copy goes first.
        if (ok)
            std::remove(path.c_str());
        if (!ok || std::rename(temporary.c_str(), path.c_str()) != 0)
            std::remove(temporary.c_str());
        if (!is_builtin_wallpaper(theme.wallpaper))
            tidy_wallpapers(cache_dir);
    }
}

Accent accent_of(const std::string &name) {
    if (name == "green")
        return { Color::hex(0x2fbf6a), Color::hex(0x8ff0b4), Color::hex(0x1b8a48) };
    if (name == "violet")
        return { Color::hex(0x8a63f2), Color::hex(0xc9b5ff), Color::hex(0x5d3fc4) };
    if (name == "amber")
        return { Color::hex(0xf09a2c), Color::hex(0xffd08f), Color::hex(0xc26f12) };
    if (name == "rose")
        return { Color::hex(0xe9507e), Color::hex(0xffadc6), Color::hex(0xb32d58) };
    return { Color::hex(0x1aa2df), Color::hex(0x7fd6ff), Color::hex(0x1381b8) };
}

std::string nearest_accent(const std::vector<int> &colors) {
    int best = -1;
    for (const int c : colors) {
        const int r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255;
        if (c >= 0 && std::max({ r, g, b }) - std::min({ r, g, b }) >= 56) {
            best = c;
            break;
        }
    }
    if (best < 0)
        return {};
    const float r = ((best >> 16) & 255) / 255.f, g = ((best >> 8) & 255) / 255.f, b = (best & 255) / 255.f;
    const float hi = std::max({ r, g, b }), d = hi - std::min({ r, g, b });
    float hue = hi == r ? 60.f * std::fmod((g - b) / d, 6.f) : hi == g ? 60.f * ((b - r) / d + 2.f) : 60.f * ((r - g) / d + 4.f);
    if (hue < 0.f)
        hue += 360.f;
    // Reds and pinks, oranges and yellows, greens, cyans and blues, purples.
    return hue < 15.f || hue >= 300.f ? "rose" : hue < 70.f ? "amber" : hue < 170.f ? "green" : hue < 235.f ? "aqua" : "violet";
}

// ---------------------------------------------------------------------------

void Look::init(Gfx &gfx, Fonts &fonts) {
    m_gfx = &gfx;
    m_fonts = &fonts;
    m_accent = accent_of(m_theme.accent);
}

void Look::shutdown() {
    if (!m_gfx)
        return;
    m_gfx->destroy_texture(m_wall);
    m_gfx->destroy_texture(m_wall_old);
    m_gfx->destroy_texture(m_blur);
}

void Look::set_theme(const Theme &theme) {
    m_theme = theme;
    m_accent = accent_of(theme.accent);
}

void Look::set_wallpaper(const Image &full, const Image &blur) {
    m_gfx->destroy_texture(m_wall_old);
    m_wall_old = m_wall;
    m_wall = full ? m_gfx->create_texture(full.width, full.height, full.rgba.data()) : Texture{};
    m_gfx->destroy_texture(m_blur);
    m_blur = blur ? m_gfx->create_texture(blur.width, blur.height, blur.rgba.data()) : Texture{};
    m_wall_mix = m_wall_old ? 0.f : 1.f;
}

void Look::set_game_picture(const Texture *picture, const Texture *old_picture, float mix) {
    m_game = picture;
    m_game_old = old_picture;
    m_game_mix = mix;
}

void Look::update(float dt) {
    m_time += dt;
    m_wall_mix = std::min(1.f, m_wall_mix + dt / 0.6f);
    if (m_wall_mix >= 1.f && m_wall_old)
        m_gfx->destroy_texture(m_wall_old);
}

void Look::wallpaper(float alpha) {
    Gfx &g = *m_gfx;
    const Rect full{ 0, 0, SCREEN_W, SCREEN_H };
    if (m_theme.wallpaper == "game") {
        // The focused game's own picture, blurred and dimmed.
        g.rect(full, Color::hex(0x132a4a, alpha), Color::hex(0x050912, alpha));
        if (m_game_old && *m_game_old)
            g.image(*m_game_old, full, 0, { 1, 1, 1, 0.62f * (1.f - m_game_mix) * alpha });
        if (m_game && *m_game)
            g.image(*m_game, full, 0, { 1, 1, 1, 0.62f * m_game_mix * alpha });
        g.rect(full, { 0, 0, 0, 0.3f * alpha }, { 0, 0, 0, 0.7f * alpha });
    } else {
        g.rect(full, Color::hex(0x0d2440, alpha), Color::hex(0x06101c, alpha));
        if (m_wall_old)
            g.image(m_wall_old, full, 0, { 1, 1, 1, alpha });
        if (m_wall)
            g.image(m_wall, full, 0, { 1, 1, 1, ease(m_wall_mix) * alpha });
        // A touch darker at the top and bottom, where the bars and text sit.
        g.rect({ 0, 0, SCREEN_W, 160.f }, { 0, 0, 0, 0.28f * alpha }, { 0, 0, 0, 0.f });
        g.rect({ 0, SCREEN_H - 150.f, SCREEN_W, 150.f }, { 0, 0, 0, 0.f }, { 0, 0, 0, 0.3f * alpha });
    }

    // Bubbles rising slowly through it.
    if (m_theme.moving_bubbles) {
        for (int i = 0; i < 14; i++) {
            const float seed = static_cast<float>(hash(static_cast<uint32_t>(i) * 2654435761u) & 0xFFFF) / 65535.f;
            const float seed2 = static_cast<float>(hash(static_cast<uint32_t>(i) * 40503u + 7u) & 0xFFFF) / 65535.f;
            const float radius = 5.f + seed2 * seed2 * 26.f;
            const float speed = 9.f + (1.f - seed2) * 18.f;
            const float span = SCREEN_H + radius * 4.f + 120.f;
            const float y = SCREEN_H + radius * 2.f - std::fmod(m_time * speed + seed * span, span);
            const float x = 40.f + seed * (SCREEN_W - 80.f) + std::sin(m_time * (0.4f + seed2 * 0.5f) + i) * 14.f;
            const float a = alpha * (0.5f + 0.5f * seed2) * smooth(-40.f, 80.f, y) * (1.f - smooth(SCREEN_H - 40.f, SCREEN_H + radius, y));
            const Rect body = Rect::centered(x, y, radius * 2.f, radius * 2.f);
            g.rounded_rect(body, radius, { 1, 1, 1, 0.035f * a }, { 1, 1, 1, 0.09f * a });
            g.rounded_outline(body, radius, std::max(1.f, radius * 0.08f), { 1, 1, 1, 0.28f * a });
            g.rounded_rect(Rect::centered(x - radius * 0.32f, y - radius * 0.4f, radius * 0.7f, radius * 0.4f), radius * 0.2f,
                { 1, 1, 1, 0.45f * a }, { 1, 1, 1, 0.05f * a });
        }
    }
}

// Behind an icon: the wallpaper blurred and tinted, as the glass is, so an
// icon's clear parts show glass (as SteamGridDB's own pictures do) not white.
void Look::frost(const Rect &rect, float radius, float alpha, float dark) {
    Gfx &g = *m_gfx;
    const Texture *behind = m_theme.wallpaper == "game" ? m_game : &m_blur;
    if (behind && *behind) {
        const Rect source{ rect.x / SCREEN_W * behind->width, rect.y / SCREEN_H * behind->height, rect.w / SCREEN_W * behind->width,
            rect.h / SCREEN_H * behind->height };
        g.rounded_rect(rect, radius, Color::hex(0x0c1a2a, alpha));
        g.image(*behind, rect, radius, { 1, 1, 1, alpha }, &source);
    } else {
        g.rounded_rect(rect, radius, Color::hex(0x6d8fb0, alpha), Color::hex(0x2b4561, alpha));
    }
    g.rounded_rect(rect, radius, { 0.03f, 0.05f, 0.09f, dark * alpha }, { 0.01f, 0.02f, 0.04f, (dark + 0.1f) * alpha });
    g.rounded_rect(rect, radius, { 1, 1, 1, 0.1f * alpha }, { 1, 1, 1, 0.02f * alpha });
}

void Look::glass(const Rect &rect, float radius, float alpha, float dark, Color tint) {
    Gfx &g = *m_gfx;
    g.rounded_rect({ rect.x, rect.y + 10.f, rect.w, rect.h }, radius, { 0, 0, 0, 0.32f * alpha }, 30.f);
    // What is behind, blurred: the wallpaper's soft copy at the same place.
    const Texture *behind = m_theme.wallpaper == "game" ? m_game : &m_blur;
    if (behind && *behind) {
        const Rect source{ rect.x / SCREEN_W * behind->width, rect.y / SCREEN_H * behind->height,
            rect.w / SCREEN_W * behind->width, rect.h / SCREEN_H * behind->height };
        g.rounded_rect(rect, radius, Color::hex(0x0c1a2a, alpha));
        g.image(*behind, rect, radius, { 1, 1, 1, alpha }, &source);
    } else {
        g.rounded_rect(rect, radius, Color::hex(0x1d2a3a, alpha), Color::hex(0x0e1520, alpha));
    }
    g.rounded_rect(rect, radius, { 0.03f, 0.05f, 0.09f, dark * alpha }, { 0.01f, 0.02f, 0.04f, std::min(1.f, dark + 0.14f) * alpha });
    if (tint.a > 0.f)
        g.rounded_rect(rect, radius, tint.with_alpha(alpha));
    // Light falling on it from above, and its edge catching the light.
    g.rounded_rect({ rect.x, rect.y, rect.w, std::min(rect.h, 120.f) }, radius, { 1, 1, 1, 0.11f * alpha }, { 1, 1, 1, 0.f });
    g.rounded_outline(rect, radius, 1.3f, { 1, 1, 1, 0.2f * alpha });
    if (rect.w > radius * 2.f + 8.f)
        g.rounded_rect({ rect.x + radius, rect.y + 0.8f, rect.w - radius * 2.f, 1.4f }, 0.7f, { 1, 1, 1, 0.5f * alpha });
}

void Look::bubble(const Texture &icon, float cx, float cy, float d, float focus, float alpha) {
    bubble_base(icon, cx, cy, d, focus, alpha);
    bubble_glass(cx, cy, d, focus, alpha);
}

void Look::bubble_base(const Texture &icon, float cx, float cy, float d, float focus, float alpha) {
    Gfx &g = *m_gfx;
    const float r = d * 0.5f;
    const Rect body = Rect::centered(cx, cy, d, d);
    g.rounded_rect(Rect::centered(cx, cy + d * 0.09f, d * 0.9f, d * 0.9f), r * 0.9f, { 0, 0, 0, 0.42f * alpha }, d * 0.14f);
    if (focus > 0.01f) {
        const float p = 0.5f + 0.5f * std::sin(m_time * 3.2f);
        g.rounded_rect(Rect::centered(cx, cy, d + 22.f, d + 22.f), r + 11.f, m_accent.color.with_alpha((0.42f + 0.18f * p) * focus * alpha), 30.f);
    }
    if (icon) {
        // An icon may leave parts clear: glass shows there (frost), not white.
        frost(body, r, alpha, 0.16f);
        // At full brightness focused or not (the glow, size and rim show the focus).
        g.image(icon, body, r, { 1, 1, 1, alpha });
    } else {
        g.rounded_rect(body, r, Color::hex(0x6d8fb0, alpha), Color::hex(0x2b4561, alpha));
    }
}

void Look::bubble_glass(float cx, float cy, float d, float focus, float alpha) {
    Gfx &g = *m_gfx;
    const float r = d * 0.5f;
    const Rect body = Rect::centered(cx, cy, d, d);
    // Volume: a little shade toward the bottom, and the Vita's glossy band
    // across the top, bright under the rim and gone by the middle (the same
    // glass on the games, Settings and the Store).
    // (Flat icons, a theme's choice: no volume and no gloss, only the rim.)
    if (!m_theme.flat_icons) {
        g.rounded_rect(body, r, { 0, 0, 0, 0.f }, { 0, 0, 0, 0.08f * alpha });
        // (inset so that all of it, its rounded corners too, stays inside the rim)
        g.rounded_rect({ cx - d * 0.31f, cy - r + d * 0.06f, d * 0.62f, d * 0.36f }, d * 0.18f, { 1, 1, 1, 0.4f * alpha },
            { 1, 1, 1, 0.02f * alpha });
    }
    g.rounded_outline(body, r, 1.6f + 1.6f * focus, { 1, 1, 1, (0.5f + 0.45f * focus) * alpha });
}

void Look::focus_ring(const Rect &rect, float radius, float alpha) {
    focus_glow(rect, radius, alpha);
    focus_outline(rect, radius, alpha);
}
void Look::focus_glow(const Rect &rect, float radius, float alpha) {
    const float p = 0.5f + 0.5f * std::sin(m_time * 3.2f);
    m_gfx->rounded_rect(Rect::centered(rect.cx(), rect.cy(), rect.w + 10.f, rect.h + 10.f), radius + 5.f,
        m_accent.color.with_alpha((0.28f + 0.22f * p) * alpha), 22.f);
}
void Look::focus_outline(const Rect &rect, float radius, float alpha) {
    const float p = 0.5f + 0.5f * std::sin(m_time * 3.2f);
    m_gfx->rounded_outline(rect, radius, 2.5f, { 1, 1, 1, (0.72f + 0.28f * p) * alpha });
}

void Look::button(char letter, float cx, float cy, float size, float alpha) {
    const Color ink = Color::hex(0x15181d, alpha);
    if (letter == 'L' || letter == 'R') {
        // The shoulder buttons: a keycap wider than tall, as the Switch's own
        // button guides draw them (a disc reads as a stick).
        const Rect key = Rect::centered(cx, cy, button_width(letter, size), size * 0.86f);
        m_gfx->rounded_rect(key, key.h * 0.34f, { 1, 1, 1, 0.96f * alpha }, { 0.86f, 0.89f, 0.93f, 0.96f * alpha });
        m_fonts->draw_centered(static_cast<char32_t>(letter), cx, cy, size * 0.56f, ink, true);
        return;
    }
    m_gfx->rounded_rect(Rect::centered(cx, cy, size, size), size * 0.5f, { 1, 1, 1, 0.96f * alpha }, { 0.86f, 0.89f, 0.93f, 0.96f * alpha });
    if (letter == '-')
        m_gfx->rounded_rect(Rect::centered(cx, cy, size * 0.4f, size * 0.1f), size * 0.05f, ink);
    else
        m_fonts->draw_centered(static_cast<char32_t>(letter), cx, cy, letter == '+' ? size * 0.74f : size * 0.6f, ink, true);
}

void Look::hints(const std::vector<std::pair<char, std::string>> &hints, float alpha) {
    if (alpha <= 0.f || hints.empty())
        return;
    const float size = 18.f, disc = 26.f, gap = 26.f, pad = 18.f;
    float width = pad * 2.f - gap;
    for (const auto &[letter, label] : hints)
        width += button_width(letter, disc) + 9.f + m_fonts->measure(label, size) + gap;
    const Rect dock{ SCREEN_W - 40.f - width, SCREEN_H - 66.f, width, 46.f };
    glass(dock, 23.f, alpha, 0.42f);
    const float baseline = dock.cy() + m_fonts->cap_height(size) * 0.5f;
    float x = dock.x + pad;
    for (const auto &[letter, label] : hints) {
        const float left = x;
        button(letter, x + button_width(letter, disc) * 0.5f, dock.cy(), disc, alpha);
        x += button_width(letter, disc) + 9.f;
        x += m_fonts->draw(label, x, baseline, size, { 1, 1, 1, 0.92f * alpha }) + gap;
        if (alpha > 0.5f) // (a finger needs some room around it)
            m_button_rects.push_back({ letter, { left - gap * 0.5f, dock.y - 8.f, x - left, dock.h + 20.f } });
    }
}

char Look::button_at(float x, float y) const {
    for (const auto &[letter, rect] : m_button_rects)
        if (x >= rect.x && x < rect.x + rect.w && y >= rect.y && y < rect.y + rect.h)
            return letter;
    return 0;
}

namespace {
float luminance(const Color &c) {
    return 0.2126f * std::pow(c.r, 2.2f) + 0.7152f * std::pow(c.g, 2.2f) + 0.0722f * std::pow(c.b, 2.2f);
}
} // namespace

Color Look::bar_tint() const {
    if (!m_theme.vita_look() || m_theme.bar_color < 0)
        return { 0, 0, 0, 0 };
    return Color::hex(static_cast<uint32_t>(m_theme.bar_color), 0.62f);
}

Color Look::bar_ink() const {
    const Color tint = bar_tint();
    if (tint.a <= 0.f)
        return { 1, 1, 1, 1 };
    const float bar = luminance(tint);
    if (m_theme.indicator_color >= 0) {
        const Color ink = Color::hex(static_cast<uint32_t>(m_theme.indicator_color));
        const float lit = luminance(ink);
        if ((std::max(lit, bar) + 0.05f) / (std::min(lit, bar) + 0.05f) >= 3.f)
            return ink;
    }
    return bar > 0.3f ? Color::hex(0x161616) : Color{ 1, 1, 1, 1 };
}

void Look::status(const Status &status, float alpha) {
    if (alpha <= 0.f)
        return;
    // The date and time as the System settings say: "Tue 11/24  10:43 PM".
    char date[48] = {}, clock[8] = {}, meridiem[4] = {}, percent[8] = {};
    if (status.month >= 1 && status.month <= 12 && status.day >= 1) {
        static const char *const WEEKDAYS[] = { "Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat" };
        const std::string weekday(status.weekday >= 0 && status.weekday < 7 ? m_fonts->words(WEEKDAYS[status.weekday]) : std::string_view());
        if (status.date_format == 1)
            std::snprintf(date, sizeof(date), "%s %d/%d", weekday.c_str(), status.day, status.month);
        else
            std::snprintf(date, sizeof(date), "%s %d/%d", weekday.c_str(), status.month, status.day);
    }
    if (status.hour >= 0) {
        if (status.hours_24) {
            std::snprintf(clock, sizeof(clock), "%d:%02d", status.hour % 24, status.minute % 60);
        } else {
            const int hour12 = status.hour % 12 == 0 ? 12 : status.hour % 12;
            std::snprintf(clock, sizeof(clock), "%d:%02d", hour12, status.minute % 60);
            std::snprintf(meridiem, sizeof(meridiem), "%s", status.hour % 24 < 12 ? "AM" : "PM");
        }
    }
    if (status.battery >= 0)
        std::snprintf(percent, sizeof(percent), "%d%%", std::clamp(status.battery, 0, 100));
    const float date_w = date[0] ? m_fonts->measure(date, 16.f) : 0.f;
    const float clock_w = clock[0] ? m_fonts->measure(clock, 20.f, true) : 0.f;
    const float meridiem_w = meridiem[0] ? m_fonts->measure(meridiem, 14.f, true) + 5.f : 0.f;
    const float percent_w = percent[0] ? m_fonts->measure(percent, 16.f) : 0.f;
    const float width = 22.f + (date[0] ? date_w + 12.f : 0.f) + clock_w + meridiem_w
        + (percent[0] ? 18.f + percent_w + 8.f + 33.f : 0.f) + 22.f;
    const Rect capsule{ SCREEN_W - 40.f - width, 22.f, width, 42.f };
    m_status_left = capsule.x;
    // In a Vita theme's bar colour, with what is on it in the theme's colour for it.
    const Color tint = bar_tint(), ink = bar_ink();
    glass(capsule, 21.f, alpha, tint.a > 0.f ? 0.12f : 0.3f, tint);
    const float cy = capsule.cy();
    float x = capsule.x + 22.f;
    if (date[0])
        x += m_fonts->draw(date, x, cy + m_fonts->cap_height(16.f) * 0.5f, 16.f, ink.with_alpha(0.8f * alpha)) + 12.f;
    if (clock[0]) {
        x += m_fonts->draw(clock, x, cy + m_fonts->cap_height(20.f, true) * 0.5f, 20.f, ink.with_alpha(alpha), Align::left, true);
        if (meridiem[0])
            x += 5.f + m_fonts->draw(meridiem, x + 5.f, cy + m_fonts->cap_height(20.f, true) * 0.5f, 14.f, ink.with_alpha(0.85f * alpha), Align::left, true);
        x += 18.f;
    }
    if (percent[0]) {
        x += m_fonts->draw(percent, x, cy + m_fonts->cap_height(16.f) * 0.5f, 16.f, ink.with_alpha(0.8f * alpha)) + 8.f;
        const Rect battery{ x, cy - 7.5f, 28.f, 15.f };
        m_gfx->rounded_outline(battery, 4.f, 1.6f, ink.with_alpha(0.85f * alpha));
        m_gfx->rounded_rect({ battery.x + battery.w + 1.f, cy - 3.f, 2.5f, 6.f }, 1.f, ink.with_alpha(0.85f * alpha));
        const float fill = (battery.w - 5.f) * std::clamp(status.battery / 100.f, 0.f, 1.f);
        const Color level = status.charging ? Color::hex(0x5fe08a, alpha)
            : status.battery <= 15          ? Color::hex(0xff5a4f, alpha)
                                            : ink.with_alpha(0.92f * alpha);
        if (fill > 0.f)
            m_gfx->rounded_rect({ battery.x + 2.5f, battery.y + 2.5f, fill, battery.h - 5.f }, 1.5f, level);
    }
}

void Look::tabs(const std::vector<std::string> &names, float at, float alpha, const std::vector<int> &badges, float center_x, float min_x,
    bool info_bar) {
    if (names.empty() || alpha <= 0.f)
        return;
    const float disc = 24.f;
    float size = 19.f, pad = 24.f;
    std::vector<float> widths;
    float total = 0.f;
    const auto measure_all = [&] {
        widths.clear();
        total = 0.f;
        for (const std::string &name : names) {
            widths.push_back(m_fonts->measure(name, size, true) + pad * 2.f);
            total += widths.back();
        }
    };
    measure_all();
    const float keys_w = 12.f + (button_width('L', disc) + 16.f) * 2.f;
    float capsule_w = total + keys_w;
    float capsule_x = center_x >= 0.f ? center_x - capsule_w * 0.5f : 40.f;
    // Clear of the clock: slide left (not over the title), then set the names smaller.
    const float max_right = m_status_left - 14.f;
    if (capsule_x + capsule_w > max_right) {
        capsule_x = std::max(min_x, max_right - capsule_w);
        if (capsule_x + capsule_w > max_right) {
            const float k = std::clamp((max_right - capsule_x - keys_w) / total, 0.7f, 1.f);
            size *= k;
            pad *= k;
            measure_all();
            capsule_w = total + keys_w;
            capsule_x = std::max(min_x, std::min(capsule_x, max_right - capsule_w));
        }
    }
    const Rect capsule{ capsule_x, 22.f, capsule_w, 46.f };
    const Color tint = info_bar ? bar_tint() : Color{ 0, 0, 0, 0 }, ink = info_bar ? bar_ink() : Color{ 1, 1, 1, 1 };
    const bool dark_ink = luminance(ink) < 0.3f;
    glass(capsule, 23.f, alpha, tint.a > 0.f ? 0.12f : 0.3f, tint); // as light as the clock's
    const float key_w = button_width('L', disc);
    button('L', capsule.x + 10.f + key_w * 0.5f, capsule.cy(), disc, 0.85f * alpha);
    button('R', capsule.x + capsule.w - 10.f - key_w * 0.5f, capsule.cy(), disc, 0.85f * alpha);
    if (alpha > 0.5f) {
        m_button_rects.push_back({ 'L', { capsule.x, capsule.y, key_w + 20.f, capsule.h } });
        m_button_rects.push_back({ 'R', { capsule.x + capsule.w - key_w - 20.f, capsule.y, key_w + 20.f, capsule.h } });
    }
    const float x0 = capsule.x + 10.f + key_w + 10.f;
    // The selected tab sits under a lens of liquid glass that glides between
    // them: what is behind it a little magnified, a clear tint, light along
    // its top and a bright rim; it stretches as it moves and settles round.
    std::vector<float> starts;
    float x = x0;
    for (float w : widths) {
        starts.push_back(x);
        x += w;
    }
    const int lo = std::clamp(static_cast<int>(std::floor(at)), 0, static_cast<int>(names.size()) - 1);
    const int hi = std::min(lo + 1, static_cast<int>(names.size()) - 1);
    const float f = std::clamp(at - lo, 0.f, 1.f);
    const float moving = std::sin(f * 3.14159265f); // 0 at rest, 1 half way
    const float pill_x = starts[lo] + (starts[hi] - starts[lo]) * f;
    const float pill_w = widths[lo] + (widths[hi] - widths[lo]) * f;
    const float stretch_w = pill_w + 14.f * moving, squash_h = (capsule.h - 10.f) * (1.f - 0.1f * moving);
    const Rect pill = Rect::centered(pill_x + pill_w * 0.5f, capsule.cy(), stretch_w, squash_h);
    const float pr = pill.h * 0.5f;
    m_gfx->rounded_rect({ pill.x + 2.f, pill.y + 3.f, pill.w - 4.f, pill.h }, pr, { 0, 0, 0, 0.22f * alpha }, 8.f);
    const Texture *behind = m_theme.wallpaper == "game" ? m_game : &m_blur;
    if (behind && *behind) {
        const float zoom = 0.82f; // the lens magnifies what is under it
        const Rect lens = Rect::centered(pill.cx(), pill.cy(), pill.w * zoom, pill.h * zoom);
        const Rect source{ lens.x / SCREEN_W * behind->width, lens.y / SCREEN_H * behind->height, lens.w / SCREEN_W * behind->width,
            lens.h / SCREEN_H * behind->height };
        m_gfx->image(*behind, pill, pr, { 1.08f, 1.08f, 1.1f, alpha }, &source);
    }
    if (tint.a > 0.f) // in the bar's colour too, so its word reads on any picture
        m_gfx->rounded_rect(pill, pr, tint.with_alpha(0.8f * alpha));
    m_gfx->rounded_rect(pill, pr, { 1, 1, 1, 0.24f * alpha }, { 1, 1, 1, 0.1f * alpha });
    m_gfx->rounded_rect({ pill.x + 5.f, pill.y + 2.f, pill.w - 10.f, pill.h * 0.46f }, pill.h * 0.23f, { 1, 1, 1, 0.42f * alpha },
        { 1, 1, 1, 0.f });
    m_gfx->rounded_rect({ pill.x + pr, pill.y + pill.h - 4.f, std::max(0.f, pill.w - pr * 2.f), 1.5f }, 0.75f, { 1, 1, 1, 0.3f * alpha });
    m_gfx->rounded_outline(pill, pr, 1.4f, { 1, 1, 1, 0.7f * alpha });
    m_tab_rects.clear();
    for (size_t i = 0; i < names.size(); i++) {
        const float near = 1.f - std::clamp(std::fabs(at - static_cast<float>(i)), 0.f, 1.f);
        const float tx = starts[i] + widths[i] * 0.5f, ty = capsule.cy() + m_fonts->cap_height(size, true) * 0.5f;
        if (!dark_ink)
            m_fonts->draw(names[i], tx, ty + 1.5f, size, { 0, 0, 0, 0.3f * near * alpha }, Align::center, true);
        m_fonts->draw(names[i], tx, ty, size, ink.with_alpha((0.62f + 0.38f * near) * alpha), Align::center, true);
        m_tab_rects.push_back({ starts[i], capsule.y, widths[i], capsule.h });
        // A count beside the name: an accent disc with its number.
        if (i < badges.size() && badges[i] > 0) {
            const std::string count = std::to_string(std::min(badges[i], 99));
            const float d = 20.f, bx = starts[i] + widths[i] * 0.5f + m_fonts->measure(names[i], size, true) * 0.5f + 4.f;
            const Rect disc{ bx, capsule.y + 3.f, std::max(d, m_fonts->measure(count, 12.f, true) + 10.f), d };
            m_gfx->rounded_rect(disc, d * 0.5f, m_accent.light.with_alpha(alpha), m_accent.color.with_alpha(alpha));
            m_fonts->draw(count, disc.cx(), disc.cy() + m_fonts->cap_height(12.f, true) * 0.5f, 12.f, WHITE_A(alpha), Align::center, true);
        }
    }
}

// A chosen chip: the accent, lit like a pill, with its shadow under it (as
// the glass of the others has).
void Look::lit(const Rect &rect, float radius, float alpha) {
    Gfx &g = *m_gfx;
    g.rounded_rect({ rect.x, rect.y + 6.f, rect.w, rect.h }, radius, { 0, 0, 0, 0.32f * alpha }, 14.f);
    g.rounded_rect(rect, radius, m_accent.color.with_alpha(alpha), m_accent.deep.with_alpha(alpha));
    g.rounded_rect({ rect.x + radius * 0.4f, rect.y + 2.f, rect.w - radius * 0.8f, rect.h * 0.44f }, rect.h * 0.22f, { 1, 1, 1, 0.3f * alpha },
        { 1, 1, 1, 0.f });
    g.rounded_outline(rect, radius, 1.3f, { 1, 1, 1, 0.5f * alpha });
}

void Look::pill(const Rect &rect, const std::string &label, char letter, bool lit, bool danger, float alpha) {
    Gfx &g = *m_gfx;
    const float r = rect.h * 0.5f;
    if (lit) {
        const Color top = danger ? Color::hex(0xf0605a) : m_accent.color;
        const Color bottom = danger ? Color::hex(0xc0352f) : m_accent.deep;
        g.rounded_rect({ rect.x, rect.y + 4.f, rect.w, rect.h }, r, { 0, 0, 0, 0.3f * alpha }, 12.f);
        g.rounded_rect(rect, r, top.with_alpha(alpha), bottom.with_alpha(alpha));
        g.rounded_rect({ rect.x + 10.f, rect.y + 3.f, rect.w - 20.f, rect.h * 0.42f }, rect.h * 0.21f, { 1, 1, 1, 0.3f * alpha }, { 1, 1, 1, 0.f });
        g.rounded_outline(rect, r, 1.4f, { 1, 1, 1, 0.55f * alpha });
    } else {
        g.rounded_rect(rect, r, { 1, 1, 1, 0.12f * alpha }, { 1, 1, 1, 0.05f * alpha });
        g.rounded_outline(rect, r, 1.2f, { 1, 1, 1, 0.22f * alpha });
    }
    const float size = 19.f;
    const float disc = letter ? 26.f : 0.f;
    const float room = rect.w - 24.f - (letter ? disc + 10.f : 0.f);
    const float text_w = std::min(m_fonts->measure(label, size, lit), room);
    const float content = text_w + (letter ? disc + 10.f : 0.f);
    float x = rect.cx() - content * 0.5f;
    if (letter) {
        button(letter, x + disc * 0.5f, rect.cy(), disc, alpha);
        x += disc + 10.f;
    }
    m_fonts->draw(label, x, rect.cy() + m_fonts->cap_height(size, lit) * 0.5f, size, { 1, 1, 1, alpha }, Align::left, lit, room);
}

void Look::text_shadowed(const std::string &text, float x, float y, float size, Color color, Align align, bool bold, float max_width) {
    m_fonts->draw(text, x, y + 2.f, size, { 0, 0, 0, 0.5f * color.a }, align, bold, max_width);
    m_fonts->draw(text, x, y, size, color, align, bold, max_width);
}

} // namespace vfe

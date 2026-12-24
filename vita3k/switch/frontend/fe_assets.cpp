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

#include "fe_assets.h"

#include <cmath>
#include "fe_look.h"

// Static, so this copy does not clash with the texture replacement's.
#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#define STBI_ONLY_JPEG
#include <stb_image.h>

#include <pugixml.hpp>

#include <algorithm>
#include <cstring>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <map>

namespace vfe {

Image load_image(const std::string &path) {
    Image image;
    int channels = 0;
    stbi_uc *pixels = stbi_load(path.c_str(), &image.width, &image.height, &channels, 4);
    if (!pixels) {
        image.width = image.height = 0;
        return image;
    }
    image.rgba.assign(pixels, pixels + static_cast<size_t>(image.width) * image.height * 4);
    stbi_image_free(pixels);
    return image;
}

const char *image_error() {
    const char *reason = stbi_failure_reason();
    return reason ? reason : "unknown";
}

namespace {

// The wall's layout: staggered rows of LiveArea-shaped tiles (four and a half
// across), the first row cut at the top.
constexpr int WALL_COLUMNS = 4;

struct WallLayout {
    float gap, radius, tile_w, tile_h;
    explicit WallLayout(int width)
        : gap(width * 0.008f)
        , radius(width * 0.01f)
        , tile_w((width - gap * (WALL_COLUMNS - 1)) / (WALL_COLUMNS - 0.5f))
        , tile_h(tile_w * 500.f / 840.f) {}
    float row_y(int row) const { return -tile_h * 0.35f + row * (tile_h + gap); }
    float column_x(int row, int column) const { return ((row % 2) ? -tile_w * 0.5f : -tile_w * 0.15f) + column * (tile_w + gap); }
    // Tiles wholly off the wall take no picture.
    bool shows(int row, int column, int width) const {
        const float x0 = column_x(row, column);
        return x0 < width && x0 + tile_w > 0.f;
    }
};

} // namespace

int store_wall_tiles(int width, int height) {
    const WallLayout layout(width);
    int tiles = 0;
    for (int row = 0; layout.row_y(row) < height; row++)
        for (int column = 0; column <= WALL_COLUMNS; column++)
            tiles += layout.shows(row, column, width) ? 1 : 0;
    return tiles;
}

Image store_wall(const std::vector<std::string> &pictures, int width, int height) {
    Image wall;
    if (width <= 0 || height <= 0)
        return wall;
    const WallLayout layout(width);
    const float radius = layout.radius, tile_w = layout.tile_w, tile_h = layout.tile_h;
    std::vector<Image> art;
    for (const std::string &path : pictures)
        if (const Image picture = load_image(path)) {
            // Shrunk to a tile's size first, every pixel of it counted: below, one is taken for each of the wall's.
            const float shown = std::min(static_cast<float>(picture.width), picture.height * tile_w / tile_h);
            art.push_back(blurred(picture, std::max(1, static_cast<int>(std::lround(picture.width * tile_w / shown))), 0));
        }
    if (art.empty())
        return wall;
    wall.width = width;
    wall.height = height;
    wall.rgba.resize(static_cast<size_t>(width) * height * 4);
    for (size_t i = 0; i < wall.rgba.size(); i += 4) { // the gaps: the panel's deep blue
        wall.rgba[i] = 0x0b;
        wall.rgba[i + 1] = 0x1d;
        wall.rgba[i + 2] = 0x3a;
        wall.rgba[i + 3] = 0xff;
    }
    size_t next = 0;
    for (int row = 0;; row++) {
        const float y0 = layout.row_y(row);
        if (y0 >= height)
            break;
        for (int column = 0; column <= WALL_COLUMNS; column++) {
            if (!layout.shows(row, column, width))
                continue;
            const Image &picture = art[next++ % art.size()];
            const float x0 = layout.column_x(row, column);
            // The picture cropped to the tile's shape, centred.
            float sx = 0, sy = 0, sw = static_cast<float>(picture.width), sh = static_cast<float>(picture.height);
            if (sw / sh > tile_w / tile_h) {
                sx = (sw - sh * tile_w / tile_h) * 0.5f;
                sw = sh * tile_w / tile_h;
            } else {
                sy = (sh - sw * tile_h / tile_w) * 0.5f;
                sh = sw * tile_h / tile_w;
            }
            const int px0 = std::max(0, static_cast<int>(std::floor(x0))), px1 = std::min(width, static_cast<int>(std::ceil(x0 + tile_w)));
            const int py0 = std::max(0, static_cast<int>(std::floor(y0))), py1 = std::min(height, static_cast<int>(std::ceil(y0 + tile_h)));
            for (int y = py0; y < py1; y++)
                for (int x = px0; x < px1; x++) {
                    // Rounded corners: the distance outside a corner's circle fades it.
                    const float cx = std::clamp(x + 0.5f, x0 + radius, x0 + tile_w - radius);
                    const float cy = std::clamp(y + 0.5f, y0 + radius, y0 + tile_h - radius);
                    const float out = std::hypot(x + 0.5f - cx, y + 0.5f - cy) - radius;
                    const float cover = std::clamp(0.5f - out, 0.f, 1.f) * std::clamp(x + 1.f - x0, 0.f, 1.f) * std::clamp(x0 + tile_w - x, 0.f, 1.f)
                        * std::clamp(y + 1.f - y0, 0.f, 1.f) * std::clamp(y0 + tile_h - y, 0.f, 1.f);
                    if (cover <= 0.f)
                        continue;
                    const int u = std::clamp(static_cast<int>(sx + (x + 0.5f - x0) / tile_w * sw), 0, picture.width - 1);
                    const int v = std::clamp(static_cast<int>(sy + (y + 0.5f - y0) / tile_h * sh), 0, picture.height - 1);
                    const uint8_t *src = &picture.rgba[(static_cast<size_t>(v) * picture.width + u) * 4];
                    uint8_t *dst = &wall.rgba[(static_cast<size_t>(y) * width + x) * 4];
                    for (int c = 0; c < 3; c++)
                        dst[c] = static_cast<uint8_t>(dst[c] + (src[c] - dst[c]) * cover);
                }
        }
    }
    return wall;
}

Image fitted(Image source, int max_side) {
    if (!source || std::max(source.width, source.height) <= max_side)
        return source;
    const int width = source.width >= source.height ? max_side : std::max(1, source.width * max_side / source.height);
    return blurred(source, width, 0);
}

void premultiply(Image &image) {
    if (image.premultiplied)
        return;
    for (size_t i = 0; i + 3 < image.rgba.size(); i += 4) {
        const uint32_t a = image.rgba[i + 3];
        if (a == 255)
            continue;
        image.rgba[i + 0] = static_cast<uint8_t>((image.rgba[i + 0] * a + 127) / 255);
        image.rgba[i + 1] = static_cast<uint8_t>((image.rgba[i + 1] * a + 127) / 255);
        image.rgba[i + 2] = static_cast<uint8_t>((image.rgba[i + 2] * a + 127) / 255);
    }
    image.premultiplied = true;
}

Image blurred(const Image &source, int width, int passes) {
    if (!source)
        return {};
    Image out;
    out.width = std::max(1, std::min(width, source.width));
    out.height = std::max(1, source.height * out.width / source.width);
    out.rgba.resize(static_cast<size_t>(out.width) * out.height * 4);
    // Box downscale: each output pixel averages the source pixels it covers.
    for (int y = 0; y < out.height; y++) {
        const int sy0 = y * source.height / out.height, sy1 = std::max(sy0 + 1, (y + 1) * source.height / out.height);
        for (int x = 0; x < out.width; x++) {
            const int sx0 = x * source.width / out.width, sx1 = std::max(sx0 + 1, (x + 1) * source.width / out.width);
            uint32_t sum[4] = {};
            for (int sy = sy0; sy < sy1; sy++)
                for (int sx = sx0; sx < sx1; sx++)
                    for (int c = 0; c < 4; c++)
                        sum[c] += source.rgba[(static_cast<size_t>(sy) * source.width + sx) * 4 + c];
            const uint32_t n = static_cast<uint32_t>((sy1 - sy0) * (sx1 - sx0));
            for (int c = 0; c < 4; c++)
                out.rgba[(static_cast<size_t>(y) * out.width + x) * 4 + c] = static_cast<uint8_t>(sum[c] / n);
        }
    }
    // Box blur passes (three approach a Gaussian), edges clamped.
    std::vector<uint8_t> tmp(out.rgba.size());
    const int r = 2;
    for (int pass = 0; pass < passes; pass++) {
        for (int y = 0; y < out.height; y++)
            for (int x = 0; x < out.width; x++)
                for (int c = 0; c < 4; c++) {
                    uint32_t sum = 0;
                    for (int k = -r; k <= r; k++) {
                        const int sx = std::clamp(x + k, 0, out.width - 1);
                        sum += out.rgba[(static_cast<size_t>(y) * out.width + sx) * 4 + c];
                    }
                    tmp[(static_cast<size_t>(y) * out.width + x) * 4 + c] = static_cast<uint8_t>(sum / (2 * r + 1));
                }
        for (int y = 0; y < out.height; y++)
            for (int x = 0; x < out.width; x++)
                for (int c = 0; c < 4; c++) {
                    uint32_t sum = 0;
                    for (int k = -r; k <= r; k++) {
                        const int sy = std::clamp(y + k, 0, out.height - 1);
                        sum += tmp[(static_cast<size_t>(sy) * out.width + x) * 4 + c];
                    }
                    out.rgba[(static_cast<size_t>(y) * out.width + x) * 4 + c] = static_cast<uint8_t>(sum / (2 * r + 1));
                }
    }
    return out;
}

// ---------------------------------------------------------------------------
// LiveArea templates. The layouts are the Vita's, as Vita3K's LiveArea view
// has them: positions measured from the bottom right of the 960x544 screen.

namespace {

struct FrameLayout {
    float right, bottom, width, height;
};

struct StyleLayout {
    float gate_right, gate_bottom;
    std::map<std::string, FrameLayout> frames;
};

const std::map<std::string, StyleLayout> &styles() {
    // clang-format off
    static const std::map<std::string, StyleLayout> layouts = {
        { "a1", { 620, 361, {
            { "frame1", { 900, 414, 260, 260 } },
            { "frame2", { 320, 414, 260, 260 } },
            { "frame3", { 900, 154, 840, 150 } } } } },
        { "a2", { 620, 395, {
            { "frame1", { 900, 404, 260, 400 } },
            { "frame2", { 320, 404, 260, 400 } },
            { "frame3", { 640, 204, 320, 200 } } } } },
        { "a3", { 620, 395, {
            { "frame1", { 900, 414, 260, 200 } },
            { "frame2", { 320, 414, 260, 200 } },
            { "frame3", { 900, 214, 260, 210 } },
            { "frame4", { 640, 214, 320, 210 } },
            { "frame5", { 320, 214, 260, 210 } } } } },
        { "a4", { 620, 395, {
            { "frame1", { 900, 414, 260, 200 } },
            { "frame2", { 320, 414, 260, 200 } },
            { "frame3", { 900, 214, 840, 70 } },
            { "frame4", { 900, 144, 840, 70 } },
            { "frame5", { 900, 74, 840, 70 } } } } },
        { "a5", { 380, 395, {
            { "frame1", { 900, 412, 480, 68 } },
            { "frame2", { 900, 344, 480, 68 } },
            { "frame3", { 900, 276, 480, 68 } },
            { "frame4", { 900, 208, 480, 68 } },
            { "frame5", { 900, 140, 480, 68 } },
            { "frame6", { 900, 72, 480, 68 } },
            { "frame7", { 420, 214, 360, 210 } } } } },
        { "psmobile", { 380, 345, {
            { "frame1", { 866, 414, 446, 154 } },
            { "frame2", { 866, 249.5f, 446, 109 } },
            { "frame3", { 866, 119, 196, 58 } },
            { "frame4", { 866, 34, 772, 30 } } } } },
    };
    // clang-format on
    return layouts;
}

std::string trimmed(const char *text) {
    if (!text)
        return {};
    const auto is_ws = [](char c) { return c == '\n' || c == '\r' || c == ' ' || c == '\t'; };
    const char *begin = text;
    while (*begin && is_ws(*begin))
        begin++;
    const char *end = begin;
    while (*end)
        end++;
    while (end > begin && is_ws(end[-1]))
        end--;
    return std::string(begin, end);
}

// What LiveArea templates call each of the Vita's languages (SceSystemParamLang order),
// with the other spellings seen for the same language.
std::vector<std::string> template_languages(int vita_language) {
    static const std::vector<std::vector<std::string>> names = {
        { "ja" }, { "en", "en-us" }, { "fr" }, { "es" }, { "de" }, { "it" }, { "nl" }, { "pt", "pt-pt" }, { "ru" }, { "ko" },
        { "zh-t", "zh-tw", "zh-hant", "ch", "tc" }, { "zh-s", "zh-cn", "zh-hans", "zh", "sc" }, { "fi" }, { "sv" }, { "da" }, { "no" },
        { "pl" }, { "pt-br" }, { "en-gb", "en" }, { "tr" },
    };
    return vita_language >= 0 && vita_language < static_cast<int>(names.size()) ? names[vita_language] : names[1];
}

std::string lowered(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// 2: made for this language (a <lang> naming it); 1: for every language (no <lang>);
// 0: for others, or excluded here (<exclude-lang>).
int fits_language(const pugi::xml_node &node, const std::vector<std::string> &language) {
    const auto names_it = [&](const char *child) {
        for (const pugi::xml_node &lang : node.children(child))
            if (std::ranges::find(language, lowered(trimmed(lang.text().as_string()))) != language.end())
                return true;
        return false;
    };
    if (names_it("exclude-lang"))
        return 0;
    if (node.child("lang").empty())
        return 1;
    return names_it("lang") ? 2 : 0;
}

// The child made for this language, else one for every language or marked
// default="on", else the first: of a list of localised children.
pugi::xml_node pick_for_language(const pugi::xml_node &parent, const char *child_name, const std::vector<std::string> &language) {
    pugi::xml_node best, general, first;
    for (const pugi::xml_node &child : parent.children(child_name)) {
        if (!first)
            first = child;
        const int fit = fits_language(child, language);
        if (fit == 2 && !best)
            best = child;
        else if (!general && (fit == 1 || std::string(child.attribute("default").as_string()) == "on"))
            general = child;
    }
    return best ? best : general ? general : first;
}

std::string pick_localised(const pugi::xml_node &parent, const char *child_name, const std::vector<std::string> &language) {
    std::string any;
    if (const pugi::xml_node picked = pick_for_language(parent, child_name, language)) {
        const std::string value = trimmed(picked.text().as_string());
        if (!value.empty())
            return value;
    }
    for (const pugi::xml_node &child : parent.children(child_name)) {
        const std::string value = trimmed(child.text().as_string());
        if (!value.empty())
            return value;
    }
    return any;
}

Color parse_color(const char *text) {
    std::string hex = text;
    if (!hex.empty() && hex[0] == '#')
        hex.erase(0, 1);
    if (hex.size() != 6)
        return { 1, 1, 1, 1 };
    return Color::hex(static_cast<uint32_t>(std::strtoul(hex.c_str(), nullptr, 16)));
}

// A background or image: its own size (fitted into the frame), centred, then
// moved by x (right) and y (up), or snapped to an edge by align/valign; it
// stays inside the frame.
void place_item(LiveAreaItem &out, const pugi::xml_node &node, const std::string &contents, const Rect &frame) {
    if (!node)
        return;
    const std::string name = trimmed(node.text().as_string());
    if (name.empty())
        return;
    out.picture = load_image(contents + name);
    if (!out.picture)
        return;
    float w = static_cast<float>(out.picture.width), h = static_cast<float>(out.picture.height);
    if (w > frame.w || h > frame.h) {
        const float fit = std::min(frame.w / w, frame.h / h);
        w *= fit;
        h *= fit;
    }
    const float x_offset = node.attribute("x").as_float(0.f), y_offset = node.attribute("y").as_float(0.f);
    const std::string align = node.attribute("align").as_string(), valign = node.attribute("valign").as_string();
    float x = frame.x + (frame.w - w) * 0.5f, y = frame.y + (frame.h - h) * 0.5f;
    if (align == "left" && x_offset >= 0)
        x = frame.x + x_offset;
    else if (align == "right" && x_offset <= 0)
        x = frame.x + frame.w - w + x_offset;
    else
        x += x_offset;
    if (valign == "top" && y_offset <= 0)
        y = frame.y - y_offset;
    else if (valign == "bottom" && y_offset >= 0)
        y = frame.y + frame.h - h - y_offset;
    else
        y -= y_offset;
    x = std::clamp(x, frame.x, frame.x + frame.w - w);
    y = std::clamp(y, frame.y, frame.y + frame.h - h);
    out.rect = { x, y, w, h };
}

} // namespace

LiveArea load_livearea(const std::string &app_dir, int vita_language) {
    const std::vector<std::string> language = template_languages(vita_language);
    LiveArea area;
    const std::string contents = app_dir + "/sce_sys/livearea/contents/";
    pugi::xml_document doc;
    if (!doc.load_file((contents + "template.xml").c_str()))
        return area;
    const pugi::xml_node root = doc.child("livearea");
    std::string style = root.attribute("style").as_string("a1");
    if (!styles().contains(style))
        style = "a1";
    const StyleLayout &layout = styles().at(style);

    const std::string background = pick_localised(root.child("livearea-background"), "image", language);
    if (!background.empty())
        area.background = load_image(contents + background);
    const std::string gate = pick_localised(root.child("gate"), "startup-image", language);
    if (!gate.empty())
        area.gate = load_image(contents + gate);
    area.gate_rect = { 960.f - layout.gate_right, 544.f - layout.gate_bottom, 280.f, 158.f };

    for (const pugi::xml_node &node : root.children("frame")) {
        const std::string id = node.attribute("id").as_string();
        const auto placed = layout.frames.find(id);
        if (placed == layout.frames.end())
            continue;
        const pugi::xml_node item = pick_for_language(node, "liveitem", language);
        if (!item)
            continue;
        LiveAreaFrame frame;
        const FrameLayout &f = placed->second;
        frame.rect = { 960.f - f.right, 544.f - f.bottom, f.width, f.height };
        place_item(frame.background, item.child("background"), contents, frame.rect);
        place_item(frame.image, item.child("image"), contents, frame.rect);

        const pugi::xml_node text = item.child("text");
        if (const pugi::xml_node str = pick_for_language(text, "str", language)) {
            std::string all = str.text().as_string();
            size_t start = 0;
            while (start <= all.size()) {
                const size_t end = all.find('\n', start);
                std::string line = all.substr(start, end == std::string::npos ? std::string::npos : end - start);
                if (!line.empty() && line.back() == '\r')
                    line.pop_back();
                frame.lines.push_back(line);
                if (end == std::string::npos)
                    break;
                start = end + 1;
            }
            while (!frame.lines.empty() && frame.lines.back().empty())
                frame.lines.pop_back();
            if (str.attribute("color"))
                frame.text_color = parse_color(str.attribute("color").as_string());
            if (str.attribute("size").as_float(0.f) > 0.f)
                frame.text_size = str.attribute("size").as_float();
            frame.bold = std::string(str.attribute("bold").as_string()) == "on";
            frame.line_height = frame.text_size * 1.15f + text.attribute("line-space").as_float(0.f);
            // Text sits on the background (or the image, if it says so), else on the frame.
            const std::string origin = text.attribute("origin").as_string();
            Rect on = frame.rect;
            if (origin == "image" && frame.image.picture)
                on = frame.image.rect;
            else if (origin != "frame" && frame.background.picture)
                on = frame.background.rect;
            std::string align = text.attribute("align").as_string();
            if (align.empty())
                align = text.attribute("text-align").as_string();
            if (align.empty())
                align = text.attribute("line-align").as_string();
            frame.text_align = align == "left" ? -1 : align == "right" ? 1 : 0;
            const float block_h = frame.line_height * static_cast<float>(frame.lines.size());
            frame.text_rect = { on.x + text.attribute("x").as_float(0.f), on.cy() - block_h * 0.5f - text.attribute("y").as_float(0.f),
                on.w, block_h };
        }
        if (frame.background.picture || frame.image.picture || !frame.lines.empty())
            area.frames.push_back(std::move(frame));
    }
    area.loaded = true;
    return area;
}

// ---------------------------------------------------------------------------

ImageLoader::ImageLoader() {
    m_thread = std::thread([this] { run(false); });
    m_long_thread = std::thread([this] { run(true); });
}

ImageLoader::~ImageLoader() {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_stop = true;
        m_requests.clear();
    }
    m_cv.notify_all();
    m_thread.join();
    m_long_thread.join();
}

namespace {

// What the screen is waiting for comes first (see ImageLoader::request).
int urgency(ImageLoader::Kind kind) {
    switch (kind) {
    case ImageLoader::Kind::livearea: return 0;
    case ImageLoader::Kind::backdrop:
    case ImageLoader::Kind::wallpaper: return 1;
    case ImageLoader::Kind::store_wall:
    case ImageLoader::Kind::store_art:
    case ImageLoader::Kind::picture: return 2;
    case ImageLoader::Kind::store_icon:
    case ImageLoader::Kind::theme_art: return 3;
    case ImageLoader::Kind::warm: return 4;
    }
    return 4;
}

double seconds_now() {
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

void ImageLoader::request(int app, Kind kind, const std::string &app_dir) {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        // Only the newest backdrop matters while the focus is moving.
        if (kind == Kind::backdrop || kind == Kind::wallpaper || kind == Kind::store_wall)
            std::erase_if(m_requests, [kind](const Request &r) { return r.kind == kind; });
        if (kind == Kind::picture || kind == Kind::store_art || kind == Kind::store_icon || kind == Kind::theme_art)
            std::erase_if(m_requests, [app, kind](const Request &r) { return r.kind == kind && r.app == app; });
        // A LiveArea asked for again (read ahead, then opened) keeps its place.
        if (kind == Kind::livearea
            && std::any_of(m_requests.begin(), m_requests.end(), [&](const Request &r) { return r.kind == kind && r.app_dir == app_dir; })) {
            return;
        }
        const int rank = urgency(kind);
        // The newest first of the Store's cards: the others may be off the screen by now.
        const bool card = kind == Kind::store_art || kind == Kind::theme_art;
        const auto later = std::find_if(m_requests.begin(), m_requests.end(),
            [&](const Request &r) { return urgency(r.kind) > rank || (card && r.kind == kind); });
        m_requests.insert(later, { app, kind, app_dir, seconds_now() });
    }
    m_cv.notify_all();
}

bool ImageLoader::take(Result &out) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_results.empty())
        return false;
    out = std::move(m_results.front());
    m_results.pop_front();
    return true;
}

// store_wall's cache (cache_dir/store_wall.bin): its pictures and their sizes, the
// list as asked, then the made picture, ready for the GPU.
static constexpr uint32_t WALL_MAGIC = 0x4C4C5753; // "SWLL"
static constexpr uint32_t WALL_FORMAT = 2;

std::string ImageLoader::wall_key(const std::vector<std::string> &pictures) const {
    std::string key;
    for (const std::string &path : pictures) {
        std::error_code ec;
        key += path + '\t' + std::to_string(std::filesystem::file_size(path, ec)) + '\n';
    }
    return key;
}

bool ImageLoader::read_wall(const std::string &key, Image &image, std::string &asked) const {
    if (m_cache_dir.empty())
        return false;
    FILE *f = std::fopen((m_cache_dir + "/store_wall.bin").c_str(), "rb");
    if (!f)
        return false;
    uint32_t header[6]{};
    bool ok = std::fread(header, sizeof(header), 1, f) == 1 && header[0] == WALL_MAGIC && header[1] == WALL_FORMAT && header[2] < (1u << 20)
        && header[3] < (1u << 20) && header[4] > 0 && header[4] <= 2048 && header[5] > 0 && header[5] <= 2048;
    std::string stored(ok ? header[2] : 0, '\0'), list(ok ? header[3] : 0, '\0');
    ok = ok && std::fread(stored.data(), 1, stored.size(), f) == stored.size() && std::fread(list.data(), 1, list.size(), f) == list.size();
    // No pictures asked: whichever was made last.
    ok = ok && (key.empty() || stored == key);
    if (ok) {
        image.width = static_cast<int>(header[4]);
        image.height = static_cast<int>(header[5]);
        image.rgba.resize(static_cast<size_t>(image.width) * image.height * 4);
        ok = std::fread(image.rgba.data(), 1, image.rgba.size(), f) == image.rgba.size();
        image.premultiplied = true;
        asked = list;
    }
    std::fclose(f);
    if (!ok)
        image = {};
    return ok;
}

void ImageLoader::write_wall(const std::string &key, const std::string &asked, const Image &image) const {
    if (m_cache_dir.empty() || !image)
        return;
    const std::string path = m_cache_dir + "/store_wall.bin", part = path + ".part";
    FILE *f = std::fopen(part.c_str(), "wb");
    if (!f)
        return;
    const uint32_t header[6] = { WALL_MAGIC, WALL_FORMAT, static_cast<uint32_t>(key.size()), static_cast<uint32_t>(asked.size()),
        static_cast<uint32_t>(image.width), static_cast<uint32_t>(image.height) };
    bool ok = std::fwrite(header, sizeof(header), 1, f) == 1 && std::fwrite(key.data(), 1, key.size(), f) == key.size()
        && std::fwrite(asked.data(), 1, asked.size(), f) == asked.size() && std::fwrite(image.rgba.data(), 1, image.rgba.size(), f) == image.rgba.size();
    ok = std::fclose(f) == 0 && ok;
    if (ok) {
        std::remove(path.c_str());
        ok = std::rename(part.c_str(), path.c_str()) == 0;
    }
    if (!ok)
        std::remove(part.c_str());
}

void ImageLoader::run(bool long_jobs) {
    while (true) {
        Request request;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            const auto mine = [long_jobs](const Request &r) { return long_job(r.kind) == long_jobs; };
            m_cv.wait(lock, [&] { return m_stop || std::any_of(m_requests.begin(), m_requests.end(), mine); });
            if (m_stop)
                return;
            const auto next = std::find_if(m_requests.begin(), m_requests.end(), mine);
            request = std::move(*next);
            m_requests.erase(next);
        }
        if (request.kind == Kind::warm) {
            Theme theme;
            theme.wallpaper = request.app_dir;
            if (!wallpaper_cached(theme, m_cache_dir)) {
                Image full, blur;
                make_theme_wallpaper(theme, m_cache_dir, full, blur);
            }
            continue;
        }
        Result result;
        result.app = request.app;
        result.kind = request.kind;
        if (request.kind == Kind::picture) {
            result.image = load_image(request.app_dir);
            // An icon's picture goes in a round bubble: a wide one (a theme's own
            // picture) gives its middle square, as a Vita's theme list crops it.
            if (result.image && result.image.width != result.image.height) {
                const int side = std::min(result.image.width, result.image.height);
                const int x0 = (result.image.width - side) / 2, y0 = (result.image.height - side) / 2;
                Image square;
                square.width = square.height = side;
                square.rgba.resize(static_cast<size_t>(side) * side * 4);
                for (int y = 0; y < side; y++)
                    std::memcpy(&square.rgba[static_cast<size_t>(y) * side * 4],
                        &result.image.rgba[(static_cast<size_t>(y + y0) * result.image.width + x0) * 4], static_cast<size_t>(side) * 4);
                result.image = std::move(square);
            }
        } else if (request.kind == Kind::store_wall) {
            // Kept on the card once made: the next start reads it back instead of
            // decoding and laying out its pictures again.
            std::vector<std::string> pictures;
            for (size_t at = 0; at < request.app_dir.size();) {
                const size_t nl = request.app_dir.find('\n', at);
                pictures.push_back(request.app_dir.substr(at, nl == std::string::npos ? std::string::npos : nl - at));
                if (nl == std::string::npos)
                    break;
                at = nl + 1;
            }
            const std::string key = wall_key(pictures);
            if (read_wall(key, result.image, result.path)) {
                result.cached = true;
            } else if (!pictures.empty()) {
                result.image = store_wall(pictures, STORE_WALL_W, STORE_WALL_H);
                premultiply(result.image);
                result.path = request.app_dir;
                write_wall(key, request.app_dir, result.image);
            }
        } else if (request.kind == Kind::theme_art) {
            // A theme's picture (the site's: 480x272) and its blur, for its page.
            result.image = fitted(load_image(request.app_dir), 480);
            if (result.image) {
                result.extra = blurred(result.image, 120, 3);
                premultiply(result.image);
                premultiply(result.extra);
            }
            result.path = request.app_dir;
        } else if (request.kind == Kind::store_art || request.kind == Kind::store_icon) {
            // Shrunk to the most the Store shows of it (an icon from SteamGridDB can be
            // 1024 square for a 100-pixel bubble) and made ready for the GPU here, so
            // the screen's thread only hands it over.
            result.image = fitted(load_image(request.app_dir), request.kind == Kind::store_art ? 1280 : 256);
            if (result.image) {
                result.extra = request.kind == Kind::store_art ? blurred(result.image, 120, 3) : blurred(result.image, 40, 3);
                premultiply(result.image);
                premultiply(result.extra);
            }
        } else if (request.kind == Kind::wallpaper) {
            Theme theme;
            theme.wallpaper = request.app_dir;
            make_theme_wallpaper(theme, m_cache_dir, result.image, result.extra);
        } else if (request.kind == Kind::backdrop) {
            Image picture = load_image(request.app_dir + "/sce_sys/pic0.png");
            if (!picture)
                picture = load_image(request.app_dir + "/sce_sys/icon0.png");
            result.image = blurred(picture, 112, 4);
        } else {
            result.livearea = load_livearea(request.app_dir, m_language.load(std::memory_order_relaxed));
        }
        if (request.kind != Kind::store_wall)
            result.path = request.app_dir;
        result.seconds = static_cast<float>(seconds_now() - request.asked);
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_stop)
            return;
        // A LiveArea is handed over before the pictures waiting there.
        if (result.kind == Kind::livearea)
            m_results.push_front(std::move(result));
        else
            m_results.push_back(std::move(result));
    }
}

} // namespace vfe

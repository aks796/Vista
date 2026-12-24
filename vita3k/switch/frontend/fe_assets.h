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

// What the home screen shows of a game comes from the game itself: its
// bubble (sce_sys/icon0.png), its picture (sce_sys/pic0.png) and its LiveArea
// (sce_sys/livearea/contents: template.xml, the background, the gate and the
// frames), laid out as the Vita lays them out.

#pragma once

#include "fe_gfx.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace vfe {

struct Image {
    int width = 0;
    int height = 0;
    std::vector<uint8_t> rgba;
    bool premultiplied = false; // made ready for the GPU off the screen's thread
    explicit operator bool() const { return width > 0 && height > 0; }
};

Image load_image(const std::string &path);
// The Store LiveArea's backdrop, width x height: the pictures in rows of LiveArea-
// shaped tiles, each row shifted like a shop window. Tiles are rounded only where
// their corners lie inside it; the edges cut them square (the panel rounds its own
// corners when it draws it).
Image store_wall(const std::vector<std::string> &pictures, int width, int height);
// Its size on screen (the LiveArea panel), and how many tiles it has: as many
// pictures as that, and none of them shows twice.
inline constexpr int STORE_WALL_W = 1050, STORE_WALL_H = 625;
int store_wall_tiles(int width, int height);
// Why the last load_image on this thread failed.
const char *image_error();
// A small, blurred copy for backgrounds: about `width` pixels wide.
Image blurred(const Image &source, int width, int passes);
// The picture at most max_side on its longer side (box-filtered down; never up).
Image fitted(Image source, int max_side);
// Colour times alpha, as the GPU blends it (Gfx::create_texture does it otherwise).
void premultiply(Image &image);

// A LiveArea, in the Vita's 960x544 screen space (y down).
struct LiveAreaItem {
    Image picture;
    Rect rect; // where it goes, worked out from the template's x/y/align/valign
};

struct LiveAreaFrame {
    Rect rect;
    LiveAreaItem background;
    LiveAreaItem image;
    std::vector<std::string> lines;
    Rect text_rect; // the text's block, centred on its origin and moved by x/y
    Color text_color{ 1, 1, 1, 1 };
    float text_size = 19.2f; // Vita pixels
    float line_height = 0;
    bool bold = false;
    int text_align = 0; // -1 left, 0 centre, 1 right
};

struct LiveArea {
    Image background; // drawn at BACKGROUND_RECT
    Image gate; // drawn at gate_rect
    Rect gate_rect;
    std::vector<LiveAreaFrame> frames;
    bool loaded = false;
};

inline constexpr Rect LIVEAREA_BACKGROUND_RECT{ 60.f, 44.f, 840.f, 500.f };

// vita_language (SceSystemParamLang) picks the template's items made for it (<lang>).
LiveArea load_livearea(const std::string &app_dir, int vita_language = 1);

// Decodes pictures on two worker threads, so moving between bubbles never waits
// for a PNG.
class ImageLoader {
public:
    // warm: a wallpaper made into the cache ahead of time (no result).
    // store_art, store_icon: a Store port's picture or icon (an image file) with
    // its blurred copy in extra, both made here, off the screen's thread.
    // store_wall: the Store LiveArea's backdrop composed from pictures (its path:
    // their files, one per line), see store_wall().
    // theme_art: a Store theme's picture (a file), with its blurred copy.
    enum class Kind { backdrop, livearea, picture, wallpaper, warm, store_art, store_icon, store_wall, theme_art };
    struct Result {
        int app = -1;
        Kind kind = Kind::backdrop;
        Image image; // backdrop, picture, wallpaper
        Image extra; // wallpaper, store_art, store_icon, theme_art: its blurred copy
        LiveArea livearea; // livearea
        std::string path; // what was asked for (the app's folder; store_wall: its pictures)
        bool cached = false; // store_wall: read back as it was made before
        float seconds = 0.f; // how long the request took, waiting included
    };

    ImageLoader();
    ~ImageLoader();
    // Where made wallpapers are kept (empty: nowhere). Before any request.
    void set_cache_dir(const std::string &dir) { m_cache_dir = dir; }
    // backdrop and livearea: an app's folder; picture: an image file, as it is;
    // wallpaper: the theme's wallpaper (a name of the home screen's own, or a file).
    // Requests are served by what the screen is waiting for: a LiveArea first, then
    // backdrops and wallpapers, Store pictures, Store icons, and warming last.
    // store_wall with no pictures: the one made last time, from the cache.
    void request(int app, Kind kind, const std::string &path);
    // The language LiveAreas are read in from now on (SceSystemParamLang).
    void set_language(int vita_language) { m_language.store(vita_language, std::memory_order_relaxed); }
    bool take(Result &out);

private:
    std::string wall_key(const std::vector<std::string> &pictures) const;
    bool read_wall(const std::string &key, Image &image, std::string &asked) const;
    void write_wall(const std::string &key, const std::string &asked, const Image &image) const;

    struct Request {
        int app;
        Kind kind;
        std::string app_dir;
        double asked = 0.0;
    };
    // Two workers: one for what the screen shows next, one for the Store's long jobs
    // (its LiveArea picture, its flood of icons), so a LiveArea never waits for those.
    static bool long_job(Kind kind) { return kind == Kind::store_wall || kind == Kind::store_icon || kind == Kind::theme_art; }
    void run(bool long_jobs);

    std::atomic<int> m_language{ 1 };
    std::mutex m_mutex;
    std::condition_variable m_cv;
    std::deque<Request> m_requests;
    std::deque<Result> m_results;
    bool m_stop = false;
    std::string m_cache_dir;
    std::thread m_thread, m_long_thread;
};

} // namespace vfe

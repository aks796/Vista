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

// The Store, opened from its bubble on the Games page: Vita ports from
// GitHub, shown as a store shows them. Discover has a featured banner (the
// ports' own LiveArea pictures) over shelves of new, popular and free ports;
// All ports is every port in a grid, sorted by downloads, release or name;
// Installed is what came from here. A port's page says what it is, which of
// the player's own files it needs and how big they are, and installs it.
//
// Part of frontend.cpp (the Frontend class), in its namespace.


constexpr float S_X = 64.f, S_W = 1152.f; // the content's sides
constexpr float S_TOP = 92.f; // under the Store's bar
constexpr float S_VIEW_BOTTOM = 650.f; // what is kept in view stays above the hints
constexpr float S_HERO_H = 320.f;
constexpr float S_SHELF_Y = S_TOP + S_HERO_H + 34.f; // the first shelf's top
constexpr float S_SHELF_H = 272.f;
constexpr float S_CARD_W = 256.f, S_CARD_H = 144.f, S_CARD_STEP = 276.f;
constexpr int S_COLUMNS = 4;
constexpr float S_GRID_W = 264.f, S_GRID_H = 148.5f, S_GRID_STEP_X = 296.f, S_GRID_STEP_Y = 254.f;
constexpr float S_GRID_TOP = S_TOP + 70.f;

enum ShopButton { SB_GET = 0, SB_WATCH = 100, SB_SEEN, SB_PAGE, SB_HISTORY };
// What a tap on the Store can hit: kind * HIT_KIND + its index.
enum ShopHitKind { HIT_SHELF_CARD = 1, HIT_GRID_CARD, HIT_HERO, HIT_TAB, HIT_SORT, HIT_SEARCH, HIT_RETRY };
// What a theme's page can do.
enum ThemeButton { TB_GET = 0, TB_USE };
constexpr int SHOP_PAGES = 4; // Discover, All ports, Installed, Themes
constexpr int THEMES_PAGE = 3;
constexpr const char *THEME_SORT_NAMES[] = { "Popular", "Most downloaded", "Newest", "Trending" };
constexpr int HIT_KIND = 100000;

// "940", "1.2k", "12k", "1.4M".
std::string count_text(uint64_t n) {
    char text[32];
    if (n < 1000)
        std::snprintf(text, sizeof(text), "%u", static_cast<unsigned>(n));
    else if (n < 10000)
        std::snprintf(text, sizeof(text), "%.1fk", n / 1000.0);
    else if (n < 1000000)
        std::snprintf(text, sizeof(text), "%uk", static_cast<unsigned>(n / 1000));
    else
        std::snprintf(text, sizeof(text), "%.1fM", n / 1000000.0);
    return text;
}

// "2026-11-22T..." as "Nov 22, 2026".
std::string date_text(const std::string &iso) {
    static const char *const MONTHS[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
    int y = 0, m = 0, d = 0;
    if (std::sscanf(iso.c_str(), "%d-%d-%d", &y, &m, &d) != 3 || m < 1 || m > 12)
        return {};
    // "Nov 22, 2026", or as the screen's language writes a date ({0} month, {1} day, {2} year).
    const std::string month(g_language ? (*g_language)(MONTHS[m - 1]) : std::string_view(MONTHS[m - 1]));
    return g_language ? (*g_language)("{0} {1}, {2}", month, std::to_string(d), std::to_string(y))
                      : month + " " + std::to_string(d) + ", " + std::to_string(y);
}

// "ux0:data/gtacw/" as the SD card's own folder for it.
std::string sd_folder(const std::string &vita) {
    std::string path = vita;
    for (const char *device : { "ux0:", "ur0:" })
        if (path.compare(0, 4, device) == 0) {
            std::string rest = path.substr(4);
            while (!rest.empty() && rest.front() == '/')
                rest.erase(rest.begin());
            path = std::string("switch/vista/vita/") + std::string(device, 3) + "/" + rest;
        }
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    return path;
}

// A release's notes without a first line that only repeats its version.
std::string release_notes(const StoreRelease &r) {
    std::string notes = r.notes;
    const size_t nl = notes.find('\n');
    const std::string first = notes.substr(0, nl);
    if (nl != std::string::npos && (first == r.tag || first == r.name || first == "v" + r.tag)) {
        notes.erase(0, nl + 1);
        while (!notes.empty() && notes.front() == '\n')
            notes.erase(notes.begin());
    }
    return notes;
}

std::string Frontend::port_name(int port) const {
    const StorePort &p = m_store.ports[port];
    return p.title.empty() ? p.name : p.title;
}

// What can be done with it, as a word on its card.
std::string Frontend::port_state(int port, Color &color) const {
    const StorePort &p = m_store.ports[port];
    color = { 1, 1, 1, 0.6f };
    if (p.update) {
        color = accent().light;
        return p.kind == "vpk" ? "Update" : "New release";
    }
    if (p.installed) {
        color = Color::hex(0x7fe0a0);
        return "Installed";
    }
    if (p.kind == "pc")
        return "Made on a PC";
    if (p.kind == "source")
        return "No release yet";
    return {};
}

// The Store port an installed game came from, when its own game files are
// still missing (-1: none, or not from the Store).
int Frontend::port_needing_files(const std::string &title_id) const {
    for (int i = 0; i < static_cast<int>(m_store.ports.size()); i++) {
        const StorePort &port = m_store.ports[i];
        if (port.installed && port.data_missing)
            for (const StoreAsset &asset : port.assets)
                if (asset.title_id == title_id)
                    return i;
    }
    return -1;
}

// Before a game starts: one with its files missing says what to bring.
bool Frontend::ask_for_files(const std::string &title_id) {
    const int port = port_needing_files(title_id);
    if (port < 0)
        return false;
    const StorePort &p = m_store.ports[port];
    std::string text(m_lang(p.needs.empty() ? std::string("Files from your own copy of the game") : p.needs));
    if (!p.needs_size.empty())
        text += " (" + std::string(m_lang(p.needs_size)) + ")";
    text += m_lang(". They go in SD card \u203A {}.", sd_folder(p.data_folder));
    m_menu.target = title_id;
    m_menu.name = port_name(port);
    ask("Game files needed", text, "Start anyway", ACT_START_ANYWAY, false);
    return true;
}

int Frontend::store_updates() const {
    int n = 0;
    for (const StorePort &port : m_store.ports)
        n += port.update ? 1 : 0;
    return n;
}

void Frontend::receive_store() {
    Store store;
    if (!m_host.take_store(store))
        return;
    const bool same = m_store_known && store.ports.size() == m_store.ports.size();
    std::vector<int> new_icons;
    if (same)
        for (size_t i = 0; i < store.ports.size(); i++) {
            if (store.ports[i].art != m_store.ports[i].art) {
                // Its official art has come (SteamGridDB): shown from now on.
                m_gfx.destroy_texture(m_store_art[i]);
                m_gfx.destroy_texture(m_store_art_blur[i]);
                m_store_art_asked[i] = 0;
            }
            if (store.ports[i].icon != m_store.ports[i].icon && !store.ports[i].icon.empty())
                new_icons.push_back(static_cast<int>(i)); // its square icon has come
        }
    m_store = std::move(store);
    m_store_known = true;
    if (!same) {
        for (auto *list : { &m_store_icons, &m_store_icon_blur, &m_store_art, &m_store_art_blur }) {
            for (Texture &t : *list)
                m_gfx.destroy_texture(t);
            list->assign(m_store.ports.size(), Texture{});
        }
        m_store_art_asked.assign(m_store.ports.size(), 0);
        m_store_art_drawn.assign(m_store.ports.size(), 0.f);
        // Every port's icon (small), decoded and blurred on the loader's thread
        // behind whatever the home screen asks for.
        for (size_t i = 0; i < m_store.ports.size(); i++)
            if (!m_store.ports[i].icon.empty())
                m_loader->request(static_cast<int>(i), ImageLoader::Kind::store_icon, m_store.ports[i].icon);
    }
    for (int i : new_icons)
        m_loader->request(i, ImageLoader::Kind::store_icon, m_store.ports[i].icon);
    shop_rebuild();
    // The LiveArea's backdrop, composed once (again only if its pictures change),
    // ready before the Store's bubble is opened.
    std::string pictures;
    for (int i : m_shop.wall)
        pictures += (pictures.empty() ? "" : "\n") + m_store.ports[i].art;
    if (!pictures.empty() && pictures != m_store_wall_asked) {
        m_store_wall_asked = pictures;
        m_loader->request(0, ImageLoader::Kind::store_wall, pictures);
    }
}

// The shelves, the banner's ports and the grids, from the catalog.
void Frontend::shop_rebuild() {
    Shop &s = m_shop;
    const std::vector<StorePort> &ports = m_store.ports;
    const int focused_all = s.focus[1] >= 0 && s.focus[1] < static_cast<int>(s.grid[1].size()) ? s.grid[1][s.focus[1]] : -1;
    std::vector<int> released, by_newest, by_downloads;
    for (int i = 0; i < static_cast<int>(ports.size()); i++)
        if (!ports[i].tag.empty())
            released.push_back(i);
    by_newest = by_downloads = released;
    std::stable_sort(by_newest.begin(), by_newest.end(), [&](int a, int b) { return ports[a].published > ports[b].published; });
    std::stable_sort(by_downloads.begin(), by_downloads.end(), [&](int a, int b) { return ports[a].downloads > ports[b].downloads; });

    s.shelves.clear();
    const auto shelf = [&](const std::string &title, const std::vector<int> &list, int subtitle, size_t most, size_t least) {
        Shelf out{ title, {}, subtitle };
        for (int i : list)
            if (out.ports.size() < most)
                out.ports.push_back(i);
        if (out.ports.size() >= least)
            s.shelves.push_back(std::move(out));
    };
    std::vector<int> updates, free, pc;
    for (int i : by_newest) {
        if (ports[i].update)
            updates.push_back(i);
        if (ports[i].free)
            free.push_back(i);
        if (ports[i].kind == "pc")
            pc.push_back(i);
    }
    shelf("Updates for you", updates, 1, 30, 1);
    shelf("New releases", by_newest, 1, 12, 1);
    shelf("Most downloaded", by_downloads, 2, 12, 1);
    // Then each kind of port, the most downloaded first.
    for (int kind = 1; kind < KIND_COUNT; kind++) {
        std::vector<int> of_kind;
        for (int i : by_downloads)
            if (ports[i].category == KIND_KEYS[kind])
                of_kind.push_back(i);
        shelf(KIND_NAMES[kind], of_kind, 2, 14, 3);
    }
    shelf("Free to play", free, 0, 12, 2);
    shelf("Put together on a PC", pc, 0, 12, 2);

    // The banner: the newest releases that have a picture of their own.
    s.featured.clear();
    for (int i : by_newest)
        if (s.featured.size() < 5 && !ports[i].art.empty())
            s.featured.push_back(i);
    for (int i : by_downloads)
        if (s.featured.size() < 3 && !ports[i].art.empty() && std::find(s.featured.begin(), s.featured.end(), i) == s.featured.end())
            s.featured.push_back(i);
    // The Store LiveArea's backdrop, a picture for each tile: the catalog's showcase
    // puts its ports on their tiles (rank 1 the first, row by row); a tile whose
    // port has no picture takes one of the showcase's reserves, then the most
    // downloaded port with a picture of its own (not a plain backdrop that
    // official art replaces). The other tiles keep their places.
    const size_t tiles = static_cast<size_t>(store_wall_tiles(STORE_WALL_W, STORE_WALL_H));
    std::vector<int> wall(tiles, -1), reserve;
    for (int i = 0; i < static_cast<int>(ports.size()); i++) {
        const int rank = ports[i].showcase;
        if (rank <= 0 || ports[i].art.empty())
            continue;
        if (static_cast<size_t>(rank) <= tiles && wall[rank - 1] < 0)
            wall[rank - 1] = i;
        else
            reserve.push_back(i);
    }
    std::sort(reserve.begin(), reserve.end(), [&](int a, int b) { return ports[a].showcase < ports[b].showcase; });
    std::vector<int> fill = reserve;
    for (int i : by_downloads)
        if (!ports[i].art.empty() && !ports[i].art_whole && !ports[i].prefer_official)
            fill.push_back(i);
    size_t next = 0;
    for (int &tile : wall) {
        while (tile < 0 && next < fill.size()) {
            const int i = fill[next++];
            if (std::find(wall.begin(), wall.end(), i) == wall.end())
                tile = i;
        }
    }
    s.wall.clear();
    for (int i : wall)
        if (i >= 0)
            s.wall.push_back(i);
    s.feature =s.featured.empty() ? 0 : s.feature % static_cast<int>(s.featured.size());
    s.feature_shown = static_cast<float>(s.feature);

    // All ports, sorted, of one kind or every kind; the ones with no release
    // only when asked for.
    s.grid[1].clear();
    for (int i = 0; i < static_cast<int>(ports.size()); i++)
        if ((s.unreleased || !ports[i].tag.empty()) && (s.kind == KIND_ALL || ports[i].category == KIND_KEYS[s.kind]))
            s.grid[1].push_back(i);
    const auto name = [&](int i) { return lowercase(port_name(i)); };
    if (s.sort == SORT_DOWNLOADS)
        std::stable_sort(s.grid[1].begin(), s.grid[1].end(), [&](int a, int b) { return ports[a].downloads > ports[b].downloads; });
    else if (s.sort == SORT_NEWEST)
        std::stable_sort(s.grid[1].begin(), s.grid[1].end(), [&](int a, int b) { return ports[a].published > ports[b].published; });
    else
        std::stable_sort(s.grid[1].begin(), s.grid[1].end(), [&](int a, int b) { return name(a) < name(b); });
    s.grid[2].clear();
    for (int i = 0; i < static_cast<int>(ports.size()); i++)
        if (ports[i].installed || ports[i].followed)
            s.grid[2].push_back(i);
    std::stable_sort(s.grid[2].begin(), s.grid[2].end(), [&](int a, int b) {
        return ports[a].update != ports[b].update ? ports[a].update : name(a) < name(b);
    });

    s.column.resize(s.shelves.size(), 0);
    s.shelf_x.resize(s.shelves.size(), 0.f);
    for (size_t r = 0; r < s.shelves.size(); r++)
        s.column[r] = std::clamp(s.column[r], 0, std::max(0, static_cast<int>(s.shelves[r].ports.size()) - 1));
    s.row = std::clamp(s.row, 0, static_cast<int>(s.shelves.size()));
    if (focused_all >= 0) {
        const auto it = std::find(s.grid[1].begin(), s.grid[1].end(), focused_all);
        if (it != s.grid[1].end())
            s.focus[1] = static_cast<int>(it - s.grid[1].begin());
    }
    for (int page = 1; page <= 2; page++)
        s.focus[page] = std::clamp(s.focus[page], page == 1 ? -1 : 0, std::max(0, static_cast<int>(s.grid[page].size()) - 1));
}

void Frontend::open_shop(int page) {
    m_shop.open = true;
    m_shop.page = std::clamp(page, 0, SHOP_PAGES - 1);
    m_shop.page_t = static_cast<float>(m_shop.page);
    m_shop.row = 0;
    m_shop.feature_wait = 0.f;
    m_shop.drag = -1;
    m_shop_fling.stop();
    m_shop_detail.open = false;
    m_shop_detail.t = 0.f;
    m_theme_detail.open = false;
    m_theme_detail.t = 0.f;
    if (m_shop.page == THEMES_PAGE && !m_themes_asked)
        themes_start(m_themes.sort, m_themes.search);
    m_shop_perf_frames = m_shop_perf_slow = 0;
    m_shop_perf_worst = m_shop_perf_time = 0.f;
    reset_frame_times();
}

void Frontend::close_shop() {
    m_shop.open = false;
    m_shop_detail.open = false;
    m_theme_detail.open = false;
    m_popover.open = false;
}

float Frontend::shop_max() const {
    const float view_h = SCREEN_H - S_TOP;
    float content = 0.f;
    if (m_shop.page == 0)
        content = (S_SHELF_Y - S_TOP) + m_shop.shelves.size() * S_SHELF_H + 30.f;
    else {
        const int n = m_shop.page == THEMES_PAGE ? static_cast<int>(m_themes.themes.size()) : static_cast<int>(m_shop.grid[m_shop.page].size());
        const int rows = (n + S_COLUMNS - 1) / S_COLUMNS;
        content = (S_GRID_TOP - S_TOP) + rows * S_GRID_STEP_Y + 30.f;
        if (m_shop.page == THEMES_PAGE && m_themes.busy && n > 0)
            content += 70.f; // the next page coming, under the last row
    }
    return std::max(0.f, content - view_h);
}

// The focused thing's top and bottom in the page (from its top, unscrolled).
float Frontend::shop_focus_y(float &bottom) const {
    const Shop &s = m_shop;
    float top = 0.f;
    if (s.page == 0) {
        top = s.row == 0 ? 0.f : (S_SHELF_Y - S_TOP) + (s.row - 1) * S_SHELF_H;
        bottom = top + (s.row == 0 ? S_HERO_H : S_SHELF_H - 20.f);
    } else if (s.focus[s.page] < 0) {
        top = 0.f;
        bottom = 60.f;
    } else {
        top = (S_GRID_TOP - S_TOP) + (s.focus[s.page] / S_COLUMNS) * S_GRID_STEP_Y - 12.f;
        bottom = top + S_GRID_STEP_Y;
    }
    return top;
}

int Frontend::shop_focus_key() const {
    const Shop &s = m_shop;
    if (s.page == 0)
        return s.row * 1000 + (s.row > 0 && s.row - 1 < static_cast<int>(s.column.size()) ? s.column[s.row - 1] : 0);
    return 10000 * s.page + s.focus[s.page] + 1;
}

int Frontend::shop_focused_port() const {
    const Shop &s = m_shop;
    if (s.page == THEMES_PAGE)
        return -1;
    if (s.page == 0) {
        if (s.row == 0)
            return s.featured.empty() ? -1 : s.featured[s.feature];
        const Shelf &shelf = s.shelves[s.row - 1];
        return shelf.ports.empty() ? -1 : shelf.ports[s.column[s.row - 1]];
    }
    const int f = s.focus[s.page];
    return f >= 0 && f < static_cast<int>(s.grid[s.page].size()) ? s.grid[s.page][f] : -1;
}

void Frontend::want_art(int port) {
    if (port < 0 || port >= static_cast<int>(m_store_art_asked.size()))
        return;
    m_store_art_drawn[port] = m_time;
    if (m_store_art_asked[port])
        return;
    m_store_art_asked[port] = 1;
    if (!m_store.ports[port].art.empty())
        m_loader->request(port, ImageLoader::Kind::store_art, m_store.ports[port].art);
}

void Frontend::shop_update(float dt, const Input &input) {
    Shop &s = m_shop;
    if (!s.open && s.t <= 0.f)
        return;
    // How smooth the Store is, in the log every 5 s while it is open: frames over
    // 20 ms and the slowest one.
    if (s.open) {
        m_shop_perf_frames++;
        m_shop_perf_slow += dt > 0.020f;
        m_shop_perf_worst = std::max(m_shop_perf_worst, dt);
        m_shop_perf_time += dt;
        if (m_shop_perf_time >= 5.f) {
            // Where a frame's time goes: making it (update, then the drawing this CPU
            // does), and handing it over (present: the wait for the GPU and the screen).
            const double n = std::max<uint64_t>(m_frame_count, 1);
            char line[320];
            std::snprintf(line, sizeof(line),
                "Store: %d frames in %.1f s, %d over 20 ms, slowest %.1f ms; a frame: update %.1f ms, draw %.1f ms, present %.1f ms, "
                "%.0f draw calls, %.0f shapes",
                m_shop_perf_frames, m_shop_perf_time, m_shop_perf_slow, m_shop_perf_worst * 1000.f, m_frame_update / n * 1000.0,
                m_frame_draw / n * 1000.0, m_frame_present / n * 1000.0, m_frame_draws / n, m_frame_quads / n);
            m_host.log(line);
            m_shop_perf_frames = m_shop_perf_slow = 0;
            m_shop_perf_worst = m_shop_perf_time = 0.f;
            reset_frame_times();
        }
    }
    // A port's version history: in over its page, gliding under a finger.
    ShopDetail &d = m_shop_detail;
    d.history = d.history && d.open;
    d.history_t = d.history ? std::min(1.f, d.history_t + dt / 0.22f) : std::max(0.f, d.history_t - dt / 0.16f);
    if (d.history) {
        // The stick scrolls it smoothly, as far as it is pushed, faster the longer it
        // is held (long histories); the D-pad keeps its steps.
        const float push = std::fabs(input.stick_y) > 0.18f ? input.stick_y : 0.f;
        m_history_stick_held = push != 0.f ? m_history_stick_held + dt : 0.f;
        if (push != 0.f) {
            m_history_fling.stop();
            const float speed = lerp(700.f, 3000.f, clamp01(m_history_stick_held / 1.2f));
            const float sign = push > 0.f ? -1.f : 1.f; // the stick's up is up the list
            const float amount = (std::fabs(push) - 0.18f) / 0.82f;
            d.history_target = std::clamp(d.history_target + sign * amount * amount * speed * dt, 0.f, d.history_max);
            d.history_scroll = approach(d.history_scroll, d.history_target, 24.f, dt);
        } else if (m_history_fling.busy()) {
            m_history_fling.step(d.history_scroll, d.history_max, dt);
            d.history_target = d.history_scroll;
        } else {
            d.history_scroll = approach(d.history_scroll, d.history_target, 14.f, dt);
        }
        scroll_tick(5, d.history_scroll, 90.f, m_history_fling.busy());
    }
    s.page_t = approach(s.page_t, static_cast<float>(s.page), 16.f, dt);
    if (std::fabs(s.page_t - s.page) < 0.002f)
        s.page_t = static_cast<float>(s.page);
    // The banner moves on by itself, unless a finger or a port's page has it.
    if (s.open && !m_shop_detail.open && s.featured.size() > 1 && s.drag != -2) {
        s.feature_wait += dt;
        if (s.feature_wait > 7.f) {
            s.feature = (s.feature + 1) % static_cast<int>(s.featured.size());
            s.feature_wait = 0.f;
        }
    }
    s.feature_shown = approach(s.feature_shown, static_cast<float>(s.feature), 9.f, dt);
    if (s.drag != -2)
        s.hero_dx = approach(s.hero_dx, 0.f, 14.f, dt);

    // Up and down: a finger's glide, else the focus stays in view.
    float &scroll = s.scroll[s.page];
    m_shop_fling.step(scroll, shop_max(), dt);
    if (!m_shop_fling.busy()) {
        float bottom = 0.f;
        const float top = shop_focus_y(bottom);
        const float view_h = S_VIEW_BOTTOM - S_TOP;
        float target = scroll;
        if (top - 8.f < target)
            target = top - 8.f;
        if (bottom > target + view_h)
            target = bottom - view_h;
        scroll = approach(scroll, std::clamp(target, 0.f, shop_max()), 14.f, dt);
    } else if (s.page == 0) {
        // The focus goes to the row the finger has brought into view.
        float bottom = 0.f;
        const float top = shop_focus_y(bottom);
        if (top < scroll - 40.f || bottom > scroll + (SCREEN_H - S_TOP) + 40.f) {
            const int rows = static_cast<int>(s.shelves.size()) + 1;
            for (int r = 0; r < rows; r++) {
                const float rt = r == 0 ? 0.f : (S_SHELF_Y - S_TOP) + (r - 1) * S_SHELF_H;
                if (rt >= scroll - 20.f) {
                    s.row = r;
                    break;
                }
            }
        }
    } else {
        const int n = s.page == THEMES_PAGE ? static_cast<int>(m_themes.themes.size()) : static_cast<int>(s.grid[s.page].size());
        float bottom = 0.f;
        const float top = shop_focus_y(bottom);
        if (n > 0 && (top < scroll - 40.f || bottom > scroll + (SCREEN_H - S_TOP) + 40.f)) {
            const int first_row = static_cast<int>(std::ceil(std::max(0.f, scroll - (S_GRID_TOP - S_TOP) + 12.f) / S_GRID_STEP_Y));
            const int column = std::max(0, s.focus[s.page]) % S_COLUMNS;
            s.focus[s.page] = std::min(n - 1, first_row * S_COLUMNS + column);
        }
    }
    // Sideways along the shelves: the dragged one glides, the others follow their focus.
    for (size_t r = 0; r < s.shelves.size(); r++) {
        const float max = std::max(0.f, s.shelves[r].ports.size() * S_CARD_STEP - (S_CARD_STEP - S_CARD_W) - S_W);
        if (static_cast<int>(r) == s.drag)
            continue;
        if (static_cast<int>(r) + 1 == s.row && s.shelf_fling.busy()) {
            s.shelf_fling.step(s.shelf_x[r], max, dt);
            // The focus stays on a card that can be seen.
            int &c = s.column[r];
            const float x = c * S_CARD_STEP - s.shelf_x[r];
            if (x < -S_CARD_W * 0.5f || x + S_CARD_W * 0.5f > S_W)
                c = std::clamp(static_cast<int>(std::ceil(s.shelf_x[r] / S_CARD_STEP)), 0, static_cast<int>(s.shelves[r].ports.size()) - 1);
            continue;
        }
        const float x = s.column[r] * S_CARD_STEP;
        float target = s.shelf_x[r];
        if (x < target)
            target = x;
        if (x + S_CARD_W > target + S_W)
            target = x + S_CARD_W - S_W;
        s.shelf_x[r] = approach(s.shelf_x[r], std::clamp(target, 0.f, max), 14.f, dt);
    }
    // Themes: the next page of the site's list once the end is near (by the
    // focus, or a finger's glide).
    if (s.open && s.page == THEMES_PAGE && !m_themes.themes.empty()) {
        const int rows = (static_cast<int>(m_themes.themes.size()) + S_COLUMNS - 1) / S_COLUMNS;
        const bool near_focus = s.focus[THEMES_PAGE] >= 0 && s.focus[THEMES_PAGE] / S_COLUMNS >= rows - 2;
        const bool near_scroll = scroll >= shop_max() - S_GRID_STEP_Y * 1.5f;
        if (near_focus || near_scroll)
            themes_want_more();
    }
    scroll_tick(3, scroll, s.page == 0 ? S_SHELF_H : S_GRID_STEP_Y, m_shop_fling.busy());
    const int moving = s.drag >= 0 ? s.drag : s.row - 1;
    scroll_tick(4, moving >= 0 && moving < static_cast<int>(s.shelf_x.size()) ? s.shelf_x[moving] : 0.f, S_CARD_STEP,
        s.drag >= 0 || s.shelf_fling.busy());
    (void)input;
}

// A finger on the Store: sideways it moves a shelf or the banner (or turns
// the page); up and down is the page's own list (drag_lists).
void Frontend::shop_touch(const Input &input) {
    Shop &s = m_shop;
    const double now = m_host.seconds();
    static float last_x = 0.f;
    if (input.touching && m_swiping && s.drag == -1) {
        s.drag = -3; // the pages, unless it is on the banner or a shelf
        if (s.page == 0) {
            const float sy = s.scroll[0];
            const float y = m_touch_start_y;
            if (y >= S_TOP - sy && y < S_TOP - sy + S_HERO_H && !s.featured.empty())
                s.drag = -2;
            for (size_t r = 0; r < s.shelves.size(); r++) {
                const float top = S_SHELF_Y - sy + r * S_SHELF_H + 40.f;
                if (y >= top && y < top + S_CARD_H + 64.f) {
                    s.drag = static_cast<int>(r);
                    s.row = static_cast<int>(r) + 1;
                    s.shelf_fling.press(input.touch_x, now);
                }
            }
        }
        last_x = m_touch_start_x;
    }
    if (input.touching && s.drag != -1) {
        const float dx = input.touch_x - last_x;
        last_x = input.touch_x;
        if (s.drag >= 0) {
            const Shelf &shelf = s.shelves[s.drag];
            const float max = std::max(0.f, shelf.ports.size() * S_CARD_STEP - (S_CARD_STEP - S_CARD_W) - S_W);
            s.shelf_fling.drag(s.shelf_x[s.drag], max, input.touch_x, dx, now);
        } else if (s.drag == -2) {
            s.hero_dx = input.touch_x - m_touch_start_x;
        }
        return;
    }
    if (!input.touching && m_touch_was && s.drag != -1) {
        const float dx = input.touch_x - m_touch_start_x;
        if (s.drag >= 0) {
            s.shelf_fling.release();
        } else if (s.drag == -2 && std::fabs(dx) > 90.f && !s.featured.empty()) {
            const int n = static_cast<int>(s.featured.size());
            s.feature = (s.feature + (dx < 0.f ? 1 : n - 1)) % n;
            s.feature_wait = 0.f;
            s.row = 0;
            if (m_host.sounds_enabled())
                m_mixer.play(Sound::page);
        } else if (s.drag == -3 && std::fabs(dx) > 120.f) {
            s.page = std::clamp(s.page + (dx < 0.f ? 1 : -1), 0, SHOP_PAGES - 1);
            if (s.page == THEMES_PAGE && !m_themes_asked)
                themes_start(m_themes.sort, m_themes.search);
        }
        s.drag = -1;
    }
}

void Frontend::handle_shop(uint32_t pressed, uint32_t repeated, const Input &input) {
    Shop &s = m_shop;
    if (m_shop_detail.open) {
        handle_shop_detail(pressed, repeated, input);
        return;
    }
    if (m_theme_detail.open) {
        handle_theme_detail(pressed, repeated, input);
        return;
    }
    if (pressed & BUTTON_B) {
        close_shop();
        return;
    }
    if (pressed & BUTTON_L)
        s.page = std::max(0, s.page - 1);
    if (pressed & BUTTON_R)
        s.page = std::min(SHOP_PAGES - 1, s.page + 1);
    if (s.page == THEMES_PAGE && !m_themes_asked)
        themes_start(m_themes.sort, m_themes.search);
    if ((pressed & BUTTON_Y) && s.page == 1) {
        open_shop_sort();
        return;
    }
    if (s.page == THEMES_PAGE && (pressed & (BUTTON_X | BUTTON_Y))) {
        if (pressed & BUTTON_X)
            theme_search();
        else
            open_theme_sort();
        return;
    }
    if (s.page == 0) {
        const int rows = static_cast<int>(s.shelves.size()) + 1;
        if (repeated & BUTTON_UP)
            s.row = std::max(0, s.row - 1);
        if (repeated & BUTTON_DOWN)
            s.row = std::min(rows - 1, s.row + 1);
        if (repeated & (BUTTON_LEFT | BUTTON_RIGHT)) {
            const int step = (repeated & BUTTON_LEFT) ? -1 : 1;
            if (s.row == 0 && s.featured.size() > 1) {
                const int n = static_cast<int>(s.featured.size());
                s.feature = (s.feature + step + n) % n;
                s.feature_wait = 0.f;
                if (m_host.sounds_enabled())
                    m_mixer.play(Sound::move);
            } else if (s.row > 0) {
                int &c = s.column[s.row - 1];
                c = std::clamp(c + step, 0, std::max(0, static_cast<int>(s.shelves[s.row - 1].ports.size()) - 1));
            }
        }
    } else if (s.page == THEMES_PAGE) {
        // The cards, and above them the search and the order (-1).
        const int n = static_cast<int>(m_themes.themes.size());
        int &f = s.focus[THEMES_PAGE];
        if (n == 0)
            f = -1;
        if (f < 0) {
            if (repeated & BUTTON_LEFT)
                s.top = 0;
            if (repeated & BUTTON_RIGHT)
                s.top = 1;
            if ((repeated & BUTTON_DOWN) && n > 0)
                f = 0;
        } else {
            if ((repeated & BUTTON_LEFT) && f % S_COLUMNS > 0)
                f--;
            if ((repeated & BUTTON_RIGHT) && f % S_COLUMNS < S_COLUMNS - 1 && f + 1 < n)
                f++;
            if (repeated & BUTTON_UP)
                f = f >= S_COLUMNS ? f - S_COLUMNS : -1;
            if (repeated & BUTTON_DOWN) {
                if (f + S_COLUMNS < n)
                    f += S_COLUMNS;
                else if (f / S_COLUMNS < (n - 1) / S_COLUMNS)
                    f = n - 1;
            }
        }
        if (pressed & BUTTON_A) {
            if (f >= 0 && f < n)
                open_theme_detail(m_themes.themes[f]);
            else if (n == 0 && m_themes.failed)
                themes_start(m_themes.sort, m_themes.search); // try again
            else if (s.top == 0)
                theme_search();
            else
                open_theme_sort();
            return;
        }
    } else {
        const int n = static_cast<int>(s.grid[s.page].size());
        int &f = s.focus[s.page];
        if (n == 0)
            f = s.page == 1 ? -1 : 0;
        else if (f >= 0) {
            if ((repeated & BUTTON_LEFT) && f % S_COLUMNS > 0)
                f--;
            if ((repeated & BUTTON_RIGHT) && f % S_COLUMNS < S_COLUMNS - 1 && f + 1 < n)
                f++;
            if (repeated & BUTTON_UP)
                f = f >= S_COLUMNS ? f - S_COLUMNS : s.page == 1 ? -1 : f;
            if (repeated & BUTTON_DOWN) {
                if (f + S_COLUMNS < n)
                    f += S_COLUMNS;
                else if (f / S_COLUMNS < (n - 1) / S_COLUMNS)
                    f = n - 1;
            }
        } else if (repeated & BUTTON_DOWN) {
            f = 0;
        }
    }
    if (pressed & BUTTON_A) {
        if (s.page == 1 && s.focus[1] < 0)
            open_shop_sort();
        else if (shop_focused_port() >= 0)
            open_shop_detail(shop_focused_port());
        return;
    }
    shop_touch(input);
    if (tapped(input))
        for (const auto &[id, rect] : s.hits) {
            if (!inside(rect, input.touch_x, input.touch_y))
                continue;
            const int kind = id / HIT_KIND, index = id % HIT_KIND;
            if (kind == HIT_TAB) {
                s.page = index;
                if (s.page == THEMES_PAGE && !m_themes_asked)
                    themes_start(m_themes.sort, m_themes.search);
            } else if (kind == HIT_SORT && s.page == THEMES_PAGE) {
                s.focus[THEMES_PAGE] = -1;
                s.top = 1;
                open_theme_sort();
            } else if (kind == HIT_SEARCH) {
                s.focus[THEMES_PAGE] = -1;
                s.top = 0;
                theme_search();
            } else if (kind == HIT_RETRY) {
                themes_start(m_themes.sort, m_themes.search);
            } else if (kind == HIT_GRID_CARD && s.page == THEMES_PAGE) {
                if (index < static_cast<int>(m_themes.themes.size())) {
                    s.focus[THEMES_PAGE] = index;
                    open_theme_detail(m_themes.themes[index]);
                }
            } else if (kind == HIT_SORT) {
                s.focus[1] = -1;
                open_shop_sort();
            } else if (kind == HIT_HERO) {
                s.row = 0;
                open_shop_detail(s.featured[s.feature]);
            } else if (kind == HIT_SHELF_CARD) {
                s.row = index / 1000 + 1;
                s.column[s.row - 1] = index % 1000;
                open_shop_detail(shop_focused_port());
            } else if (kind == HIT_GRID_CARD) {
                s.focus[s.page] = index;
                open_shop_detail(shop_focused_port());
            }
            break;
        }
}

void Frontend::open_shop_sort() {
    std::vector<std::string> items(SORT_NAMES, SORT_NAMES + SORT_COUNT);
    items.insert(items.end(), KIND_NAMES, KIND_NAMES + KIND_COUNT);
    items.push_back("Ports with no release yet");
    Rect anchor{};
    for (const auto &[id, rect] : m_shop.hits)
        if (id / HIT_KIND == HIT_SORT)
            anchor = rect;
    if (anchor.w <= 0.f)
        anchor = { S_X + S_W - 260.f, S_TOP + 10.f, 260.f, 40.f };
    open_popover(2, "Sort by", items, m_shop.sort, anchor);
    m_popover.group = SORT_COUNT;
    m_popover.checked2 = SORT_COUNT + m_shop.kind;
    m_popover.toggle = SORT_COUNT + KIND_COUNT;
    m_popover.toggle_on = m_shop.unreleased;
}

void Frontend::open_shop_detail(int port) {
    if (port < 0 || port >= static_cast<int>(m_store.ports.size()))
        return;
    m_shop_detail = {};
    m_shop_detail.open = true;
    m_shop_detail.port = port;
    want_art(port);
}

void Frontend::shop_act(int button) {
    ShopDetail &d = m_shop_detail;
    if (d.port < 0 || d.port >= static_cast<int>(m_store.ports.size()))
        return;
    const StorePort port = m_store.ports[d.port];
    if (button == SB_PAGE) {
        if (!m_host.open_web_page(port.url))
            show_dialog(m_lang("Its page is {}", port.url), port.url);
        return;
    }
    if (button == SB_HISTORY) {
        d.history = true;
        d.history_scroll = 0.f;
        d.history_laid_out = false;
        m_history_fling.stop();
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::open, 0.8f);
        return;
    }
    if (button == SB_WATCH) {
        m_host.follow_port(port.repo, !port.followed);
        m_store.ports[d.port].followed = !port.followed;
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::select);
        shop_rebuild();
        return;
    }
    if (button == SB_SEEN) {
        m_host.follow_port(port.repo, true); // noted at the newest release
        m_store.ports[d.port].update = false;
        shop_rebuild();
        d.open = false;
        return;
    }
    const int asset = button - SB_GET;
    if (asset < 0 || asset >= static_cast<int>(port.assets.size()))
        return;
    if (!m_host.start_job(Job::store_download, port.repo + "\n" + port.assets[asset].name)) {
        show_dialog("The download could not start.");
        return;
    }
    m_working.active = true;
    m_working.action = ACT_STORE_GET;
    m_working.target = port.repo;
    m_working.progress = -1.f;
    m_working.label = m_lang("Downloading {}", port_name(d.port));
}

void Frontend::handle_shop_detail(uint32_t pressed, uint32_t repeated, const Input &input) {
    ShopDetail &d = m_shop_detail;
    if (d.history) {
        // The version history: up and down through it, B back to the page.
        if (pressed & (BUTTON_B | BUTTON_A)) {
            d.history = false;
            if (m_host.sounds_enabled())
                m_mixer.play(Sound::back, 0.8f);
            return;
        }
        // (The stick scrolls it in shop_update; these are the D-pad's steps.)
        if ((repeated & (BUTTON_UP | BUTTON_DOWN)) && std::fabs(input.stick_y) < 0.18f) {
            m_history_fling.stop();
            d.history_target = std::clamp(d.history_target + ((repeated & BUTTON_UP) ? -90.f : 90.f), 0.f, d.history_max);
        }
        return;
    }
    const int count = static_cast<int>(d.buttons.size());
    if (pressed & BUTTON_B) {
        d.open = false;
        return;
    }
    if (count > 0) {
        if (repeated & BUTTON_LEFT)
            d.focus = std::max(0, d.focus - 1);
        if (repeated & BUTTON_RIGHT)
            d.focus = std::min(count - 1, d.focus + 1);
        d.focus = std::clamp(d.focus, 0, count - 1);
        if (pressed & BUTTON_A) {
            m_chose = true;
            shop_act(d.buttons[d.focus].first);
            return;
        }
    }
    if (!input.touching && m_touch_was && m_swiping && input.touch_x - m_touch_start_x > 140.f) {
        d.open = false; // swiped back
        return;
    }
    if (tapped(input))
        for (int i = 0; i < count; i++)
            if (inside(d.buttons[i].second, input.touch_x, input.touch_y)) {
                d.focus = i;
                m_chose = true;
                shop_act(d.buttons[i].first);
                return;
            }
}

// ---------------------------------------------------------------------------
// The sort list (the Library's and the Store's)

void Frontend::open_popover(int owner, const std::string &title, const std::vector<std::string> &items, int checked, const Rect &anchor) {
    m_popover = {};
    m_popover.open = true;
    m_popover.owner = owner;
    m_popover.title = title;
    m_popover.items = items;
    m_popover.checked = checked;
    m_popover.choice = std::max(0, checked);
    m_popover.anchor = anchor;
}

void Frontend::popover_chose(int choice) {
    Popover &p = m_popover;
    if (choice < 0 || choice >= static_cast<int>(p.items.size()))
        return;
    m_chose = true;
    if (choice == p.toggle) {
        // On or off, and the list stays up.
        p.toggle_on = !p.toggle_on;
        if (p.owner == 2) {
            m_shop.unreleased = p.toggle_on;
            m_host.set_preference("store-unreleased", p.toggle_on ? "true" : "false");
            shop_rebuild();
        }
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::select);
        return;
    }
    if (p.group >= 0 && choice >= p.group && p.owner == 2) {
        // A kind of port: the list stays up, so an order can be picked too.
        p.checked2 = choice;
        m_shop.kind = choice - p.group;
        m_shop.focus[1] = 0;
        m_shop.scroll[1] = 0.f;
        m_host.set_preference("store-kind", KIND_KEYS[m_shop.kind]);
        shop_rebuild();
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::select);
        return;
    }
    p.open = false;
    if (p.owner == 1) {
        m_library_sort = choice;
        m_host.set_preference("library-sort", LIBRARY_SORT_KEYS[choice]);
        rebuild_rows();
    } else if (p.owner == 3) {
        // The Themes page's order: the list starts over.
        if (choice != m_themes.sort)
            themes_start(choice, m_themes.search);
    } else if (p.owner == 2) {
        m_shop.sort = choice;
        m_shop.focus[1] = 0;
        m_shop.scroll[1] = 0.f;
        m_host.set_preference("store-sort", SORT_KEYS[choice]);
        shop_rebuild();
        m_shop.focus[1] = 0;
    }
}

void Frontend::handle_popover(uint32_t pressed, uint32_t repeated, const Input &input) {
    Popover &p = m_popover;
    const int count = static_cast<int>(p.items.size());
    if (repeated & BUTTON_UP)
        p.choice = std::max(0, p.choice - 1);
    if (repeated & BUTTON_DOWN)
        p.choice = std::min(count - 1, p.choice + 1);
    if (pressed & (BUTTON_B | BUTTON_X | BUTTON_Y)) {
        p.open = false;
        return;
    }
    if (pressed & BUTTON_A) {
        popover_chose(p.choice);
        return;
    }
    if (tapped(input)) {
        for (int i = 0; i < count; i++) {
            const Rect row{ p.panel.x, p.panel.y + 46.f + i * 50.f, p.panel.w, 50.f };
            if (inside(row, input.touch_x, input.touch_y)) {
                p.choice = i;
                popover_chose(i);
                return;
            }
        }
        if (!inside(p.panel, input.touch_x, input.touch_y))
            p.open = false;
    }
}

void Frontend::draw_popover() {
    Popover &p = m_popover;
    const float t = ease_out(p.t);
    float w = 0.f;
    for (const std::string &item : p.items)
        w = std::max(w, m_fonts.measure(item, 18.f, true));
    w = std::max(260.f, w + 96.f);
    const float h = 46.f + p.items.size() * 50.f + 10.f;
    float x = std::clamp(p.anchor.x + p.anchor.w - w, 20.f, SCREEN_W - 20.f - w);
    float y = p.anchor.y + p.anchor.h + 10.f;
    if (y + h > SCREEN_H - 76.f)
        y = std::max(80.f, p.anchor.y - 10.f - h);
    // On the screen whatever its button does: the Library's scrolls with the list,
    // and X opens the list's order from anywhere in it.
    y = std::clamp(y, 80.f, std::max(80.f, SCREEN_H - 76.f - h));
    p.panel = { x, y, w, h };
    // It grows out of its corner by what opened it, as the PS5's do.
    m_gfx.set_transform({ lerp(0.9f, 1.f, t), x + w, y, 0, (1.f - t) * -6.f, t });
    m_gfx.rounded_rect({ x, y + 10.f, w, h }, 24.f, { 0, 0, 0, 0.35f }, 24.f);
    m_look.glass(p.panel, 22.f, 1.f, 0.62f);
    m_fonts.draw(p.title, x + 24.f, y + 31.f, 15.f, accent().light, Align::left, true);
    for (int i = 0; i < static_cast<int>(p.items.size()); i++) {
        const Rect row{ x + 8.f, y + 46.f + i * 50.f, w - 16.f, 50.f };
        if (i == p.toggle || i == p.group)
            m_gfx.rect({ row.x + 14.f, row.y - 1.f, row.w - 28.f, 1.f }, { 1, 1, 1, 0.1f }, { 1, 1, 1, 0.1f });
        if (i == p.choice) {
            m_gfx.rounded_rect(row, 15.f, { 1, 1, 1, 0.16f }, { 1, 1, 1, 0.08f });
            m_gfx.rounded_outline(row, 15.f, 1.5f, { 1, 1, 1, 0.5f + 0.3f * pulse() });
        }
        const bool on = i == p.toggle ? p.toggle_on : (p.group >= 0 && i >= p.group) ? i == p.checked2 : i == p.checked;
        m_fonts.draw(p.items[i], row.x + 18.f, row.cy() + m_fonts.cap_height(18.f) * 0.5f, 18.f, WHITE, Align::left, on, row.w - 70.f);
        if (i == p.toggle) {
            const Rect track{ row.x + row.w - 62.f, row.cy() - 12.f, 46.f, 24.f };
            m_gfx.rounded_rect(track, 12.f, on ? accent().color : Color{ 1, 1, 1, 0.22f });
            m_gfx.rounded_rect(Rect::centered(on ? track.x + track.w - 12.f : track.x + 12.f, track.cy(), 18.f, 18.f), 9.f, WHITE);
        } else if (on) {
            draw_check(row.x + row.w - 30.f, row.cy(), 18.f, accent().light);
        }
    }
    m_gfx.reset_transform();
}

// A soft tick each time a list a finger moves (or that glides) passes a row.
void Frontend::scroll_tick(int list, float pos, float row_h, bool moving) {
    const int row = static_cast<int>(std::floor(pos / row_h));
    if (!moving || row == m_tick_row[list]) {
        m_tick_row[list] = row;
        return;
    }
    m_tick_row[list] = row;
    const double now = m_host.seconds();
    if (now - m_tick_time > 0.05 && pos >= 0.f && m_host.sounds_enabled()) {
        m_mixer.play(Sound::move, 0.4f);
        m_tick_time = now;
    }
}

// ---------------------------------------------------------------------------
// Drawing the Store

// The Store's mark: a shopping bag on blue glass, with an arrow down.
void Frontend::draw_store_icon(float cx, float cy, float d, float alpha, bool square) {
    const Rect r = Rect::centered(cx, cy, d - (square ? 0.f : 3.f), d - (square ? 0.f : 3.f));
    const float radius = square ? d * 0.2f : r.w * 0.5f;
    m_gfx.rounded_rect(r, radius, Color::hex(0x48a8ff, alpha), Color::hex(0x0b44b4, alpha));
    const Color ink = WHITE.with_alpha(alpha);
    // The handle, then the bag over its lower half.
    m_gfx.rounded_outline(Rect::centered(cx, cy - d * 0.12f, d * 0.24f, d * 0.26f), d * 0.12f, d * 0.045f, ink);
    const Rect bag = Rect::centered(cx, cy + d * 0.07f, d * 0.46f, d * 0.38f);
    m_gfx.rounded_rect(bag, d * 0.07f, ink, Color{ 0.86f, 0.92f, 1.f, alpha });
    draw_chevron(cx, cy + d * 0.09f, d * 0.15f, 2, Color::hex(0x1a63d6, alpha));
    if (square && !m_look.theme().flat_icons) // a bubble's gloss is Look::bubble_glass's
        m_gfx.rounded_rect({ r.x + r.w * 0.12f, r.y + r.h * 0.04f, r.w * 0.76f, r.h * 0.42f }, radius * 0.8f, { 1, 1, 1, 0.34f * alpha },
            { 1, 1, 1, 0.f });
}

// The Store's LiveArea backdrop: the wall the loader composed from the most
// downloaded ports' own LiveArea pictures (store_wall), with the panel's corners,
// under a blue tint that deepens toward the foot. (Its gate is drawn with the
// others, in draw_live.)
void Frontend::draw_store_live(const Rect &panel, float content) {
    constexpr float RADIUS = 16.f; // the panel's own corner (draw_live)
    if (m_store_wall)
        m_gfx.image(m_store_wall, panel, RADIUS, WHITE.with_alpha(content));
    m_gfx.rounded_rect(panel, RADIUS, Color::hex(0x1c6fe0, 0.42f * content), Color::hex(0x051634, 0.86f * content));
    m_gfx.rounded_rect({ panel.x, panel.y, panel.w, panel.h * 0.5f }, RADIUS, { 1, 1, 1, 0.1f * content }, { 1, 1, 1, 0.f });
}

// A port's picture, cropped to `rect`: its own art when it has one, else its
// icon over a blurred wash of it.
void Frontend::draw_port_art(int port, const Rect &rect, float radius, float alpha, bool wide) {
    want_art(port);
    const auto cover = [&](const Texture &t, const Rect &dest, float r, Color tint) {
        const float ratio = dest.w / dest.h;
        Rect src{ 0, 0, static_cast<float>(t.width), static_cast<float>(t.height) };
        if (src.w / src.h > ratio) {
            const float w = src.h * ratio;
            src.x = (src.w - w) * 0.5f;
            src.w = w;
        } else {
            const float h = src.w / ratio;
            src.y = (src.h - h) * (wide ? 0.5f : 0.35f);
            src.h = h;
        }
        m_gfx.image(t, dest, r, tint, &src);
    };
    const bool has = port >= 0 && port < static_cast<int>(m_store_art.size());
    if (has && m_store_art[port]) {
        // It fills the frame. Official art (its logo across the middle) is cut
        // evenly from both sides; a LiveArea picture keeps more of its top.
        const Texture &t = m_store_art[port];
        const float ratio = rect.w / rect.h;
        Rect src{ 0, 0, static_cast<float>(t.width), static_cast<float>(t.height) };
        if (src.w / src.h > ratio) {
            const float w = src.h * ratio;
            src.x = (src.w - w) * 0.5f;
            src.w = w;
        } else {
            const float h = src.w / ratio;
            src.y = (src.h - h) * (wide || m_store.ports[port].art_whole ? 0.5f : 0.35f);
            src.h = h;
        }
        m_gfx.image(t, rect, radius, WHITE.with_alpha(alpha), &src);
        return;
    }
    if (has && m_store_icon_blur[port])
        cover(m_store_icon_blur[port], rect, radius, Color{ 0.72f, 0.72f, 0.76f, alpha });
    else
        m_gfx.rounded_rect(rect, radius, Color::hex(0x2c4f7a, alpha), Color::hex(0x14283f, alpha));
    const float side = std::min(rect.h * 0.62f, rect.w * 0.5f);
    const Rect icon = Rect::centered(rect.cx(), rect.cy(), side, side);
    m_gfx.rounded_rect({ icon.x, icon.y + 5.f, icon.w, icon.h }, side * 0.24f, { 0, 0, 0, 0.3f * alpha }, 12.f);
    if (has && m_store_icons[port]) {
        m_look.frost(icon, side * 0.22f, alpha);
        m_gfx.image(m_store_icons[port], icon, side * 0.22f, WHITE.with_alpha(alpha));
    } else if (port >= 0 && port < static_cast<int>(m_store.ports.size())) {
        m_look.glass(icon, side * 0.22f, alpha, 0.3f);
        const std::string title = port_name(port);
        const auto initial = std::find_if(title.begin(), title.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)); });
        if (initial != title.end())
            m_fonts.draw_centered(static_cast<char32_t>(std::toupper(static_cast<unsigned char>(*initial))), icon.cx(), icon.cy(), side * 0.45f,
                WHITE.with_alpha(alpha), true);
    }
}

// A card: the port's picture, a word for what can be done with it, its name
// and a line under it (its author, release date or downloads).
void Frontend::draw_port_card(int port, const Rect &art, float focus, float alpha, int subtitle) {
    const StorePort &p = m_store.ports[port];
    const float grow = 1.f + 0.045f * focus;
    const Rect r = Rect::centered(art.cx(), art.cy() - 3.f * focus, art.w * grow, art.h * grow);
    const float radius = 18.f;
    if (focus > 0.01f)
        m_look.focus_glow(r, radius, focus * alpha);
    else
        m_gfx.rounded_rect({ r.x + 4.f, r.y + 10.f, r.w - 8.f, r.h - 4.f }, radius, { 0, 0, 0, 0.32f * alpha }, 18.f);
    draw_port_art(port, r, radius, alpha, false);
    m_gfx.rounded_rect({ r.x, r.y, r.w, r.h * 0.42f }, radius, { 1, 1, 1, 0.12f * alpha }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(r, radius, 1.2f + 1.2f * focus, { 1, 1, 1, (0.22f + 0.6f * focus) * alpha });
    Color state_color;
    const std::string state = port_state(port, state_color);
    if (!state.empty() && (p.update || p.installed)) {
        const float w = m_fonts.measure(state, 13.f, true) + 22.f;
        const Rect tag{ r.x + 12.f, r.y + 12.f, w, 26.f };
        m_gfx.rounded_rect(tag, 13.f, { 0.03f, 0.08f, 0.14f, 0.72f * alpha });
        m_gfx.rounded_outline(tag, 13.f, 1.f, state_color.with_alpha(0.7f * alpha));
        m_fonts.draw(state, tag.cx(), tag.cy() + m_fonts.cap_height(13.f, true) * 0.5f, 13.f, state_color.with_alpha(alpha), Align::center, true);
    }
    if (focus > 0.01f)
        m_look.focus_outline(r, radius, focus * alpha);
    const float ty = art.y + art.h + 30.f + 4.f * focus;
    m_look.text_shadowed(port_name(port), art.x + 2.f, ty, 18.f, WHITE.with_alpha(alpha), Align::left, true, art.w - 4.f);
    std::string line;
    if (subtitle == 1 && !p.published.empty())
        line = date_text(p.published);
    else if (subtitle == 2 && p.downloads > 0)
        line = m_lang("{} downloads", count_text(p.downloads));
    else
        line = m_lang("by {}", p.author);
    if (!state.empty() && !(p.update || p.installed))
        line += "  ·  " + std::string(m_lang(state));
    m_fonts.draw(line, art.x + 2.f, ty + 23.f, 15.f, { 1, 1, 1, 0.58f * alpha }, Align::left, false, art.w - 4.f);
}

void Frontend::draw_shop_bar(float alpha) {
    draw_store_icon(66.f, 45.f, 42.f, alpha, false);
    m_look.text_shadowed("Store", 98.f, 54.f, 26.f, WHITE.with_alpha(alpha), Align::left, true);
    int installed_updates = 0;
    for (int i : m_shop.grid[2])
        installed_updates += m_store.ports[i].update ? 1 : 0;
    const float title_end = 98.f + m_fonts.measure("Store", 26.f, true) + 22.f;
    m_look.tabs({ "Discover", "All ports", "Installed", "Themes" }, m_shop.page_t, alpha, { 0, 0, installed_updates, 0 }, 640.f, title_end);
    const std::vector<Rect> &rects = m_look.tab_rects();
    for (size_t i = 0; i < rects.size(); i++)
        m_shop.hits.push_back({ HIT_TAB * HIT_KIND + static_cast<int>(i), rects[i] });
}

void Frontend::draw_shop_discover(float alpha, float dx) {
    Shop &s = m_shop;
    const float sy = s.scroll[0];
    const bool current = s.page == 0;
    if (!m_store_known) {
        m_fonts.draw("Opening the Store", SCREEN_W * 0.5f + dx, SCREEN_H * 0.5f, 19.f, { 1, 1, 1, 0.6f * alpha }, Align::center);
        return;
    }
    // The banner: a featured port's picture, sharp on the right and blurred
    // under its words on the left.
    const Rect hero{ S_X + dx, S_TOP - sy, S_W, S_HERO_H };
    if (!s.featured.empty() && hero.y + hero.h > S_TOP - 10.f) {
        const int n = static_cast<int>(s.featured.size());
        const int port = s.featured[std::clamp(s.feature, 0, n - 1)];
        const StorePort &p = m_store.ports[port];
        const float focus = current && s.row == 0 ? 1.f : 0.f;
        const float fade = clamp01(1.f - std::fabs(s.feature_shown - s.feature) * 1.2f);
        const float a = alpha * (0.35f + 0.65f * fade);
        const float shift = s.hero_dx * 0.5f + (s.feature_shown - s.feature) * -60.f;
        if (focus > 0.f)
            m_look.focus_glow(hero, 30.f, alpha);
        else
            m_gfx.rounded_rect({ hero.x + 6.f, hero.y + 14.f, hero.w - 12.f, hero.h - 6.f }, 30.f, { 0, 0, 0, 0.4f * alpha }, 26.f);
        want_art(port);
        const Texture *blur = port < static_cast<int>(m_store_art_blur.size()) && m_store_art_blur[port] ? &m_store_art_blur[port] : nullptr;
        const Texture *sharp = port < static_cast<int>(m_store_art.size()) && m_store_art[port] ? &m_store_art[port] : nullptr;
        if (blur) {
            const Rect src{ 0, 0, static_cast<float>(blur->width), static_cast<float>(blur->height) };
            m_gfx.image(*blur, hero, 30.f, Color{ 0.55f, 0.6f, 0.68f, alpha }, &src);
        } else {
            m_look.glass(hero, 30.f, alpha, 0.5f);
        }
        if (sharp) {
            // A LiveArea background fills the right of the banner; official
            // art (its logo across it) is shown whole there instead.
            const float own = static_cast<float>(sharp->width) / static_cast<float>(std::max(1, sharp->height));
            const float art_w = p.art_whole ? std::min(hero.w * 0.64f, hero.h * own) : hero.w * 0.64f;
            const Rect art{ hero.x + hero.w - art_w + shift, hero.y, art_w, hero.h };
            // Cut to the banner and to the page (under the Store's bar).
            const Rect &view = m_shop_view;
            const float cx0 = std::max(hero.x, view.x), cy0 = std::max(hero.y, view.y);
            const Rect clip{ cx0, cy0, std::max(0.f, std::min(hero.x + hero.w, view.x + view.w) - cx0),
                std::max(0.f, std::min(hero.y + hero.h, view.y + view.h) - cy0) };
            m_gfx.set_clip(&clip);
            const float tw = static_cast<float>(sharp->width), th = static_cast<float>(sharp->height);
            const float ratio = art.w / art.h;
            Rect src{ 0, 0, tw, th };
            if (tw / th > ratio) {
                src.w = th * ratio;
                src.x = (tw - src.w) * 0.5f;
            } else {
                src.h = tw / ratio;
                src.y = (th - src.h) * 0.5f;
            }
            m_gfx.image(*sharp, art, 30.f, WHITE.with_alpha(a), &src);
            // Its left edge fades into the blur: the blurred picture over it, fading
            // out to the right along a smooth curve (four pieces of it).
            if (blur) {
                constexpr int PIECES = 4;
                const float feather = p.art_whole ? 80.f : 220.f;
                const auto opacity = [](float f) {
                    const float k = 1.f - f;
                    return k * k * (3.f - 2.f * k);
                };
                for (int i = 0; i < PIECES; i++) {
                    const float f0 = static_cast<float>(i) / PIECES, f1 = static_cast<float>(i + 1) / PIECES;
                    const float x0 = art.x - 2.f + feather * f0, x1 = art.x - 2.f + feather * f1;
                    const float u0 = (x0 - hero.x) / hero.w * blur->width, u1 = (x1 - hero.x) / hero.w * blur->width;
                    const Rect part{ u0, 0, u1 - u0, static_cast<float>(blur->height) };
                    const Color tint{ 0.55f, 0.6f, 0.68f, 1.f };
                    m_gfx.image_across(*blur, { x0, hero.y, x1 - x0, hero.h }, tint.with_alpha(alpha * opacity(f0)), tint.with_alpha(alpha * opacity(f1)),
                        &part);
                }
            }
            m_gfx.set_clip(&m_shop_view);
        }
        // Darker under the words, fading toward the picture (and keeping the
        // banner's round corners).
        const Color shade{ 0.02f, 0.05f, 0.1f, 1.f };
        m_gfx.rounded_rect_across({ hero.x, hero.y, hero.w * 0.56f, hero.h }, 30.f, shade.with_alpha(0.56f * alpha), shade.with_alpha(0.f));
        m_gfx.rounded_rect({ hero.x, hero.y, hero.w, hero.h * 0.36f }, 30.f, { 1, 1, 1, 0.1f * alpha }, { 1, 1, 1, 0.f });
        m_gfx.rounded_outline(hero, 30.f, 1.4f + 1.4f * focus, { 1, 1, 1, (0.28f + 0.5f * focus) * alpha });
        if (focus > 0.f)
            m_look.focus_outline(hero, 30.f, alpha);
        // Its words.
        const float tx = hero.x + 48.f + shift * 0.3f, tw = hero.w * 0.4f;
        Color state_color;
        std::string caption = "FEATURED";
        const std::string state = port_state(port, state_color);
        if (p.update || p.installed)
            caption += "  ·  " + std::string(m_lang(p.update ? "UPDATE" : "INSTALLED"));
        else if (!p.published.empty() && p.published >= m_store.ports[s.featured.back()].published)
            caption = "NEW RELEASE";
        m_fonts.draw(caption, tx, hero.y + 60.f, 14.f, accent().light.with_alpha(a), Align::left, true);
        float y = hero.y + 104.f;
        const std::vector<std::string> title = wrap(port_name(port), 36.f, tw);
        for (size_t i = 0; i < title.size() && i < 2; i++) {
            m_look.text_shadowed(title[i], tx, y, 36.f, WHITE.with_alpha(a), Align::left, true, tw);
            y += 40.f;
        }
        const std::string about = !p.summary.empty() ? p.summary : p.description;
        const std::vector<std::string> lines = wrap(about, 17.f, tw);
        y += 4.f;
        for (size_t i = 0; i < lines.size() && i < (title.size() > 1 ? 2u : 3u); i++) {
            std::string line = lines[i];
            if (i == (title.size() > 1 ? 1u : 2u) && i + 1 < lines.size())
                line += "…";
            m_fonts.draw(line, tx, y, 17.f, { 1, 1, 1, 0.82f * a }, Align::left, false, tw + 20.f);
            y += 25.f;
        }
        std::string meta = m_lang("by {}", p.author);
        if (!p.tag.empty())
            meta += "  ·  " + p.tag;
        if (p.downloads > 0)
            meta += "  ·  " + m_lang("{} downloads", count_text(p.downloads));
        m_fonts.draw(meta, tx, hero.y + hero.h - 38.f, 15.f, { 1, 1, 1, 0.6f * a }, Align::left, false, tw + 60.f);
        // Which of them it is: dots at the bottom right.
        for (int i = 0; i < n; i++) {
            const float near = clamp01(1.f - std::fabs(i - s.feature_shown));
            const float w = 9.f + 17.f * near;
            const float x = hero.x + hero.w - 40.f - (n - 1 - i) * 18.f - (i < n - 1 ? 17.f : 0.f) * 0.f;
            m_gfx.rounded_rect({ x - w, hero.y + hero.h - 30.f, w, 9.f }, 4.5f, { 1, 1, 1, (0.4f + 0.55f * near) * alpha });
        }
        if (current)
            s.hits.push_back({ HIT_HERO * HIT_KIND, hero });
    }
    // The shelves: a row of cards each, that move sideways.
    for (size_t r = 0; r < s.shelves.size(); r++) {
        const Shelf &shelf = s.shelves[r];
        const float top = S_SHELF_Y - sy + r * S_SHELF_H;
        if (top > SCREEN_H || top + S_SHELF_H < S_TOP - 20.f)
            continue;
        m_look.text_shadowed(shelf.title, S_X + 4.f + dx, top + 22.f, 22.f, WHITE.with_alpha(alpha), Align::left, true);
        for (size_t j = 0; j < shelf.ports.size(); j++) {
            const float x = S_X + dx + j * S_CARD_STEP - s.shelf_x[r];
            if (x > SCREEN_W + 20.f || x + S_CARD_W < -20.f)
                continue;
            const Rect art{ x, top + 40.f, S_CARD_W, S_CARD_H };
            const bool focused = current && s.row == static_cast<int>(r) + 1 && s.column[r] == static_cast<int>(j) && !m_shop_detail.open;
            draw_port_card(shelf.ports[j], art, focused ? 1.f : 0.f, alpha, shelf.subtitle);
            if (current)
                s.hits.push_back({ HIT_SHELF_CARD * HIT_KIND + static_cast<int>(r) * 1000 + static_cast<int>(j), { art.x, art.y, art.w, art.h + 56.f } });
        }
    }
}

void Frontend::draw_shop_grid(int page, float alpha, float dx) {
    Shop &s = m_shop;
    const float sy = s.scroll[page];
    const bool current = s.page == page;
    const std::vector<int> &ports = s.grid[page];
    const float hy = S_TOP + 38.f - sy;
    if (page == 1) {
        const int n = static_cast<int>(ports.size());
        const std::string heading = s.kind == KIND_ALL ? m_lang(n == 1 ? "{} port" : "{} ports", std::to_string(n))
                                                   : std::to_string(n) + "  " + std::string(m_lang(KIND_NAMES[s.kind]));
        m_look.text_shadowed(heading, S_X + 4.f + dx, hy, 24.f, WHITE.with_alpha(alpha), Align::left, true);
        if (!s.unreleased) {
            int hidden = 0;
            for (const StorePort &p : m_store.ports)
                hidden += p.tag.empty() ? 1 : 0;
            if (hidden > 0)
                m_fonts.draw(m_lang("·  {} with no release yet are hidden", std::to_string(hidden)), S_X + 4.f + dx + m_fonts.measure(heading, 24.f, true) + 14.f,
                    hy, 15.f, { 1, 1, 1, 0.5f * alpha });
        }
        // How they are sorted: a button that opens the list of orders.
        const std::string label = SORT_NAMES[s.sort];
        const float w = m_fonts.measure(label, 17.f) + 74.f;
        const Rect sort{ S_X + S_W - w + dx, hy - 26.f, w, 40.f };
        const bool focused = current && s.focus[1] < 0 && !m_popover.open;
        m_gfx.rounded_rect(sort, 20.f, { 1, 1, 1, (focused ? 0.22f : 0.12f) * alpha }, { 1, 1, 1, (focused ? 0.12f : 0.05f) * alpha });
        m_gfx.rounded_outline(sort, 20.f, 1.2f, { 1, 1, 1, 0.24f * alpha });
        m_look.button('Y', sort.x + 22.f, sort.cy(), 24.f, alpha);
        m_fonts.draw(label, sort.x + 42.f, sort.cy() + m_fonts.cap_height(17.f) * 0.5f, 17.f, WHITE.with_alpha(alpha));
        draw_chevron(sort.x + sort.w - 20.f, sort.cy(), 10.f, 2, { 1, 1, 1, 0.75f * alpha });
        if (focused)
            m_look.focus_ring(sort, 20.f, alpha);
        if (current)
            s.hits.push_back({ HIT_SORT * HIT_KIND, sort });
    } else {
        m_look.text_shadowed("From the Store", S_X + 4.f + dx, hy, 24.f, WHITE.with_alpha(alpha), Align::left, true);
        if (ports.empty() && m_store_known) {
            const std::vector<std::string> lines = wrap("Nothing yet. Ports you install from the Store, and ports made on a PC that you watch, show up here "
                                                        "with their updates.",
                19.f, 620.f);
            float y = SCREEN_H * 0.5f - lines.size() * 14.f;
            for (const std::string &line : lines) {
                m_fonts.draw(line, SCREEN_W * 0.5f + dx, y, 19.f, { 1, 1, 1, 0.6f * alpha }, Align::center);
                y += 28.f;
            }
        }
    }
    const int subtitle = page == 1 ? (s.sort == SORT_DOWNLOADS ? 2 : s.sort == SORT_NEWEST ? 1 : 0) : 0;
    for (int i = 0; i < static_cast<int>(ports.size()); i++) {
        const float x = S_X + dx + (i % S_COLUMNS) * S_GRID_STEP_X;
        const float y = S_GRID_TOP - sy + (i / S_COLUMNS) * S_GRID_STEP_Y;
        if (y > SCREEN_H || y + S_GRID_STEP_Y < S_TOP - 20.f)
            continue;
        const Rect art{ x, y, S_GRID_W, S_GRID_H };
        const bool focused = current && s.focus[page] == i && !m_shop_detail.open && !m_popover.open;
        draw_port_card(ports[i], art, focused ? 1.f : 0.f, alpha, subtitle);
        if (current)
            s.hits.push_back({ HIT_GRID_CARD * HIT_KIND + i, { art.x, art.y, art.w, art.h + 56.f } });
    }
}

void Frontend::draw_shop() {
    Shop &s = m_shop;
    const float t = ease_out(s.t);
    s.hits.clear();
    // Over the home screen, a little darker, zooming out of its bubble.
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0.01f, 0.03f, 0.07f, 0.4f * t }, { 0.01f, 0.03f, 0.07f, 0.55f * t });
    m_gfx.set_transform({ lerp(0.94f, 1.f, t), SCREEN_W * 0.5f, SCREEN_H * 0.45f, 0, 0, t });
    const float detail = ease_out(std::max(m_shop_detail.t, m_theme_detail.t));
    const float under = 1.f - 0.85f * detail;
    if (under > 0.01f) {
        draw_shop_bar(under);
        m_shop_view = { 0, S_TOP - 8.f, SCREEN_W, SCREEN_H - S_TOP + 8.f };
        m_gfx.set_clip(&m_shop_view);
        for (int page = 0; page < SHOP_PAGES; page++) {
            const float off = page - s.page_t;
            if (std::fabs(off) >= 1.f)
                continue;
            // The page going away fades out sooner than the one coming in arrives.
            const float near = 1.f - std::fabs(off);
            const float a = under * near * near;
            if (page == 0)
                draw_shop_discover(a, off * SCREEN_W * 0.5f);
            else if (page == THEMES_PAGE)
                draw_shop_themes(a, off * SCREEN_W * 0.5f);
            else
                draw_shop_grid(page, a, off * SCREEN_W * 0.5f);
        }
        m_gfx.set_clip(nullptr);
    }
    m_gfx.reset_transform();
    if (m_shop_detail.t > 0.f)
        draw_shop_detail();
    else if (m_theme_detail.t > 0.f)
        draw_theme_detail();
    else if (!m_popover.open && t > 0.5f && !m_working.active) {
        if (s.page == THEMES_PAGE)
            draw_hints({ { 'A', "View" }, { 'X', "Search" }, { 'Y', "Sort" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
        else if (s.page == 1)
            draw_hints({ { 'A', "View" }, { 'Y', "Sort" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
        else
            draw_hints({ { 'A', "View" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
    }
}

// A port's own page: its picture behind everything, what it is and needs on
// the left, its release on the right, and what can be done with it.
void Frontend::draw_shop_detail() {
    ShopDetail &d = m_shop_detail;
    if (d.port < 0 || d.port >= static_cast<int>(m_store.ports.size()))
        return;
    const StorePort &port = m_store.ports[d.port];
    const float t = ease_out(d.t);
    const Texture *blur = d.port < static_cast<int>(m_store_art_blur.size()) && m_store_art_blur[d.port] ? &m_store_art_blur[d.port]
        : d.port < static_cast<int>(m_store_icon_blur.size()) && m_store_icon_blur[d.port]       ? &m_store_icon_blur[d.port]
                                                                                                   : nullptr;
    const Rect screen{ 0, 0, SCREEN_W, SCREEN_H };
    if (blur)
        m_gfx.image(*blur, screen, 0.f, Color{ 0.64f, 0.68f, 0.76f, t });
    m_gfx.rect(screen, { 0.01f, 0.03f, 0.07f, 0.35f * t }, { 0.01f, 0.03f, 0.07f, 0.65f * t });
    m_gfx.set_transform({ 1.f, 0, 0, (1.f - t) * 70.f, 0, t });

    // Left: its icon, name, author and the facts in chips.
    const float x0 = 72.f, col_w = 600.f;
    const Rect icon{ x0, 96.f, 116.f, 116.f };
    m_gfx.rounded_rect({ icon.x, icon.y + 8.f, icon.w, icon.h }, 28.f, { 0, 0, 0, 0.4f }, 16.f);
    if (d.port < static_cast<int>(m_store_icons.size()) && m_store_icons[d.port]) {
        m_look.frost(icon, 28.f, 1.f);
        m_gfx.image(m_store_icons[d.port], icon, 28.f);
    } else {
        draw_port_art(d.port, icon, 28.f, 1.f, false);
    }
    m_gfx.rounded_outline(icon, 28.f, 1.4f, { 1, 1, 1, 0.5f });
    const float tx = icon.x + icon.w + 26.f, tw = x0 + col_w - tx;
    m_look.text_shadowed(port_name(d.port), tx, 146.f, 34.f, WHITE, Align::left, true, tw);
    m_fonts.draw(m_lang("by {}", port.author), tx, 180.f, 18.f, { 1, 1, 1, 0.66f }, Align::left, false, tw);
    std::vector<std::string> chips;
    for (int kind = 1; kind < KIND_COUNT; kind++)
        if (port.category == KIND_KEYS[kind])
            chips.push_back(KIND_LABELS[kind]);
    if (!port.tag.empty())
        chips.push_back(port.tag);
    if (!port.published.empty())
        chips.push_back(date_text(port.published));
    if (port.downloads > 0)
        chips.push_back(m_lang("{} downloads", count_text(port.downloads)));
    if (!port.assets.empty() && port.assets.front().size > 0)
        chips.push_back(size_text(port.assets.front().size));
    // Where a language's words make the row too long, the downloads go first,
    // then the date: the size and the version are what a player decides by.
    const auto row_width = [&] {
        float w = -8.f;
        for (const std::string &chip : chips)
            w += m_fonts.measure(chip, 14.f, true) + 24.f + 8.f;
        return w;
    };
    const float row_end = x0 + col_w + 40.f;
    for (const std::string &dropped : { port.downloads > 0 ? m_lang("{} downloads", count_text(port.downloads)) : std::string(),
             port.published.empty() ? std::string() : date_text(port.published) }) {
        if (tx + row_width() <= row_end || dropped.empty())
            continue;
        chips.erase(std::remove(chips.begin(), chips.end(), dropped), chips.end());
    }
    float cx = tx;
    for (const std::string &chip : chips) {
        const float w = m_fonts.measure(chip, 14.f, true) + 24.f;
        if (cx + w > row_end)
            break;
        const Rect r{ cx, 196.f, w, 28.f };
        m_gfx.rounded_rect(r, 14.f, { 1, 1, 1, 0.14f }, { 1, 1, 1, 0.07f });
        m_gfx.rounded_outline(r, 14.f, 1.f, { 1, 1, 1, 0.2f });
        m_fonts.draw(chip, r.cx(), r.cy() + m_fonts.cap_height(14.f, true) * 0.5f, 14.f, { 1, 1, 1, 0.88f }, Align::center, true);
        cx += w + 8.f;
    }

    // What it is.
    float y = 270.f;
    const std::string about = !port.summary.empty() ? port.summary
        : !port.description.empty()                 ? port.description
                                                    : std::string("A port of a game to the PlayStation Vita.");
    for (const std::string &line : wrap(about, 19.f, col_w)) {
        if (y > 390.f)
            break;
        m_fonts.draw(line, x0, y, 19.f, { 1, 1, 1, 0.9f });
        y += 28.f;
    }
    // What the player brings: the files, about how big, and where they go.
    y += 18.f;
    const Rect need{ x0 - 18.f, y - 30.f, col_w + 36.f, 0.f };
    std::vector<std::pair<std::string, Color>> lines;
    const std::string needs = !port.needs.empty() ? port.needs
        : port.kind == "pc"                       ? std::string("Files from your own copy of the game, put together on a computer")
                                                  : std::string("Files from your own copy of the game; its project page says which");
    lines.push_back({ needs, WHITE });
    if (!port.needs_size.empty()) {
        std::string size(m_lang(port.needs_size));
        if (!size.empty() && size[0] >= 'a' && size[0] <= 'z')
            size[0] = static_cast<char>(size[0] - 'a' + 'A'); // "About 2.6 GB" at the start of the line
        lines.push_back({ m_lang(port.free ? "Free  ·  {} of game files" : "{} of game files", size), accent().light });
    } else if (port.free)
        lines.push_back({ "Free to play", accent().light });
    if (!port.data_folder.empty())
        lines.push_back({ m_lang("They go in  SD card › {}", sd_folder(port.data_folder)), Color{ 1, 1, 1, 0.62f } });
    if (port.kind == "pc")
        lines.push_back({ "Made on a computer from your copy; the project page shows how. Watch it to hear of new releases.", Color{ 1, 1, 1, 0.62f } });
    else if (port.kind == "source")
        lines.push_back({ "No release yet. Watch it to hear when one is out.", Color{ 1, 1, 1, 0.62f } });
    float box_h = 58.f;
    std::vector<std::vector<std::string>> wrapped;
    for (const auto &[text, color] : lines) {
        const float size = &text == &lines.front().first ? 18.f : 16.f;
        wrapped.push_back(wrap(text, size, col_w - 12.f));
        box_h += wrapped.back().size() * (size + 8.f);
    }
    // Too long for the space above the buttons: the first text is cut, where the files go stays.
    const float room = 588.f - need.y;
    bool cut = false;
    for (; box_h > room && wrapped[0].size() > 1; cut = true) {
        wrapped[0].pop_back();
        box_h -= 26.f;
    }
    if (cut)
        wrapped[0].back() += "\u2026";
    box_h = std::min(box_h, room);
    m_look.glass({ need.x, need.y, need.w, box_h }, 22.f, 1.f, 0.45f);
    m_fonts.draw("WHAT YOU NEED", x0, y, 14.f, accent().light, Align::left, true);
    y += 30.f;
    for (size_t i = 0; i < lines.size(); i++) {
        const float size = i == 0 ? 18.f : 16.f;
        for (const std::string &line : wrapped[i]) {
            if (y > need.y + box_h - 10.f)
                break;
            m_fonts.draw(line, x0, y, size, lines[i].second);
            y += size + 8.f;
        }
    }

    // Right: its picture, and its release.
    const Rect art{ 722.f, 96.f, 486.f, 274.f };
    m_gfx.rounded_rect({ art.x + 6.f, art.y + 14.f, art.w - 12.f, art.h }, 24.f, { 0, 0, 0, 0.45f }, 24.f);
    draw_port_art(d.port, art, 24.f, 1.f, true);
    m_gfx.rounded_rect({ art.x, art.y, art.w, art.h * 0.4f }, 24.f, { 1, 1, 1, 0.1f }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(art, 24.f, 1.4f, { 1, 1, 1, 0.35f });
    // What's new: the newest release's notes (all of them in its version history).
    // It ends above the buttons' row (y 600), which can run under it.
    const Rect rel{ art.x, art.y + art.h + 22.f, art.w, 184.f };
    m_look.glass(rel, 22.f, 1.f, 0.45f);
    Color state_color;
    std::string state = port_state(d.port, state_color);
    if (state.empty())
        state = port.kind == "vpk" ? "Not installed" : "";
    m_fonts.draw(port.tag.empty() ? std::string("NO RELEASE YET") : std::string("WHAT\u2019S NEW"), rel.x + 24.f, rel.y + 36.f, 14.f,
        accent().light, Align::left, true, rel.w - 160.f);
    if (!state.empty())
        m_fonts.draw(state, rel.x + rel.w - 24.f, rel.y + 36.f, 15.f, state_color.a < 0.7f ? Color{ 1, 1, 1, 0.7f } : state_color, Align::right, true);
    float ry = rel.y + 66.f;
    if (!port.tag.empty()) {
        std::string version = port.tag;
        if (!port.published.empty())
            version += "  \u00B7  " + date_text(port.published);
        m_fonts.draw(version, rel.x + 24.f, ry, 17.f, WHITE, Align::left, true, rel.w - 48.f);
        ry += 28.f;
    }
    std::string notes = !port.releases.empty() && port.releases.front().tag == port.tag ? release_notes(port.releases.front()) : std::string();
    if (notes.empty())
        notes = port.kind == "pc"   ? "Its release is put together on a PC, so it cannot install from here."
            : port.kind == "source" ? "Its project has no release to download yet."
                                    : "Its release came with no notes.";
    std::vector<std::string> note_lines;
    for (size_t at = 0; at <= notes.size();) {
        const size_t nl = notes.find('\n', at);
        const std::string para = notes.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
        for (const std::string &line : wrap(para, 16.f, rel.w - 48.f))
            note_lines.push_back(line);
        if (nl == std::string::npos)
            break;
        at = nl + 1;
    }
    for (size_t i = 0; i < note_lines.size() && i < 3; i++) {
        std::string line = note_lines[i];
        if (i == 2 && note_lines.size() > 3)
            line += " \u2026";
        m_fonts.draw(line, rel.x + 24.f, ry, 16.f, { 1, 1, 1, 0.78f }, Align::left, false, rel.w - 40.f);
        ry += 23.f;
    }

    // What can be done: get it (each VPK when there are several), watch it, its page.
    std::vector<std::pair<int, std::string>> buttons;
    if (port.kind == "vpk") {
        const std::string verb = port.update ? "Update" : port.installed ? "Reinstall" : "Install";
        for (size_t i = 0; i < port.assets.size() && i < 3; i++) {
            std::string label(m_lang(verb));
            if (port.assets.size() > 1) {
                std::string variant = port.assets[i].name;
                if (variant.size() > 4)
                    variant.resize(variant.size() - 4);
                label += " " + variant;
            }
            buttons.push_back({ SB_GET + static_cast<int>(i), label });
        }
    } else {
        if (port.followed && port.update)
            buttons.push_back({ SB_SEEN, "Got it" });
        buttons.push_back({ SB_WATCH, port.followed ? "Stop watching" : "Watch for releases" });
    }
    buttons.push_back({ SB_PAGE, "Project page" });
    if (!port.releases.empty())
        buttons.push_back({ SB_HISTORY, "Version history" });
    d.buttons.clear();
    d.focus = std::clamp(d.focus, 0, static_cast<int>(buttons.size()) - 1);
    float bx = x0 - 4.f;
    for (size_t i = 0; i < buttons.size(); i++) {
        const float w = std::min(m_fonts.measure(buttons[i].second, 19.f, true) + 70.f, 330.f);
        const Rect r{ bx, 600.f, w, 54.f };
        d.buttons.push_back({ buttons[i].first, r });
        m_look.pill(r, buttons[i].second, static_cast<int>(i) == d.focus ? 'A' : 0, i == 0, false, 1.f);
        if (static_cast<int>(i) == d.focus)
            m_look.focus_ring(r, 27.f, 1.f);
        bx += w + 16.f;
    }
    m_gfx.reset_transform();
    if (d.history_t > 0.f)
        draw_shop_history();
    else if (t > 0.5f && !m_working.active)
        draw_hints({ { 'A', "Choose" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
}

// Every release the catalog knows of, the newest first, with its notes.
void Frontend::draw_shop_history() {
    ShopDetail &d = m_shop_detail;
    const StorePort &port = m_store.ports[d.port];
    const float t = ease_out(d.history_t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.45f * t }, { 0, 0, 0, 0.55f * t });
    const Rect panel = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f - 8.f, 900.f, 600.f);
    m_gfx.set_transform({ lerp(0.95f, 1.f, t), panel.cx(), panel.cy(), 0, (1.f - t) * 16.f, t });
    m_look.glass(panel, 30.f, 1.f, 0.62f);
    m_fonts.draw("Version history", panel.x + 44.f, panel.y + 56.f, 26.f, WHITE, Align::left, true);
    m_fonts.draw(port_name(d.port), panel.x + panel.w - 44.f, panel.y + 56.f, 17.f, { 1, 1, 1, 0.6f }, Align::right, false, panel.w * 0.45f);
    const Rect view{ panel.x, panel.y + 82.f, panel.w, panel.h - 96.f };
    m_gfx.set_clip(&view);
    const float text_w = panel.w - 88.f;
    using Line = ShopDetail::HistoryLine;
    if (!d.history_laid_out) {
        // Laid out once: every release's tag, date, name and wrapped notes.
        d.history_laid_out = true;
        d.history_lines.clear();
        float y = 16.f;
        for (size_t i = 0; i < port.releases.size(); i++) {
            const StoreRelease &r = port.releases[i];
            if (i > 0) {
                d.history_lines.push_back({ Line::rule, y - 6.f, {}, {} });
                y += 14.f;
            }
            d.history_lines.push_back({ Line::release, y, r.tag, date_text(r.published) });
            y += 34.f;
            if (!r.name.empty() && r.name != r.tag) {
                d.history_lines.push_back({ Line::name, y, r.name, {} });
                y += 28.f;
            }
            const std::string cleaned = release_notes(r);
            const std::string notes = cleaned.empty() ? std::string("No notes for this release.") : cleaned;
            for (size_t at = 0; at <= notes.size();) {
                const size_t nl = notes.find('\n', at);
                const std::string para = notes.substr(at, nl == std::string::npos ? std::string::npos : nl - at);
                if (para.empty())
                    y += 10.f;
                for (const std::string &line : wrap(para, 17.f, text_w)) {
                    d.history_lines.push_back({ cleaned.empty() ? Line::missing : Line::note, y, line, {} });
                    y += 25.f;
                }
                if (nl == std::string::npos)
                    break;
                at = nl + 1;
            }
            y += 18.f;
        }
        d.history_height = y;
    }
    // Only the lines in view are drawn.
    const float top = view.y - d.history_scroll;
    const auto first = std::lower_bound(d.history_lines.begin(), d.history_lines.end(), d.history_scroll - 60.f,
        [](const Line &line, float y) { return line.y < y; });
    for (auto it = first; it != d.history_lines.end() && top + it->y < view.y + view.h + 30.f; ++it) {
        const float y = top + it->y;
        switch (it->kind) {
        case Line::rule:
            m_gfx.rect({ panel.x + 44.f, y, panel.w - 88.f, 1.f }, { 1, 1, 1, 0.09f }, { 1, 1, 1, 0.09f });
            break;
        case Line::release: {
            const float title_w = m_fonts.draw(it->text, panel.x + 44.f, y + 22.f, 21.f, WHITE, Align::left, true, text_w * 0.6f);
            if (it == d.history_lines.begin())
                m_fonts.draw("NEWEST", panel.x + 44.f + title_w + 14.f, y + 20.f, 12.f, accent().light, Align::left, true);
            m_fonts.draw(it->date, panel.x + panel.w - 44.f, y + 22.f, 16.f, { 1, 1, 1, 0.55f }, Align::right);
            break;
        }
        case Line::name:
            m_fonts.draw(it->text, panel.x + 44.f, y + 16.f, 17.f, { 1, 1, 1, 0.85f }, Align::left, true, text_w);
            break;
        case Line::note:
        case Line::missing:
            m_fonts.draw(it->text, panel.x + 44.f, y + 16.f, 17.f, { 1, 1, 1, it->kind == Line::missing ? 0.5f : 0.78f });
            break;
        }
    }
    const float y = view.y + d.history_height - d.history_scroll;
    m_gfx.set_clip(nullptr);
    const float content = y + d.history_scroll - view.y;
    d.history_max = std::max(0.f, content - view.h);
    if (d.history_max > 0.f) {
        const float bar_h = std::max(40.f, view.h * view.h / content);
        const float bar_y = view.y + (view.h - bar_h) * clamp01(d.history_scroll / d.history_max);
        m_gfx.rounded_rect({ panel.x + panel.w - 14.f, bar_y, 4.f, bar_h }, 2.f, { 1, 1, 1, 0.22f });
    }
    m_gfx.reset_transform();
    if (t > 0.5f)
        draw_hints({ { 'B', "Back" } }, (t - 0.5f) * 2.f);
}

// ---------------------------------------------------------------------------
// Themes: custom Vita themes from PSVita Custom Themes (psvt.ovh, Red
// Squirrel's free repository), read a page of its list at a time as the
// player goes down it, searched and sorted as the site does. A theme's page
// downloads it into the install folder's Themes, installs it, and comes back
// to put it on the home screen.

// What the host has read: a page more, a picture come, or a new list.
void Frontend::receive_themes() {
    ThemeList list;
    if (!m_host.take_themes(list))
        return;
    // The same list grown (or its pictures come): its cards' pictures stay. A new
    // list (an order, a search): they go.
    bool same = list.sort == m_themes.sort && list.search == m_themes.search && list.themes.size() >= m_themes.themes.size();
    for (size_t i = 0; same && i < m_themes.themes.size(); i++)
        same = list.themes[i].id == m_themes.themes[i].id;
    if (!same) {
        for (auto *textures : { &m_theme_art, &m_theme_art_blur })
            for (Texture &t : *textures)
                m_gfx.destroy_texture(t);
        m_theme_art.clear();
        m_theme_art_blur.clear();
        m_theme_art_asked.clear();
    }
    m_themes = std::move(list);
    if (m_themes.failed)
        m_themes_retry = m_host.seconds() + 5.0;
    m_theme_art.resize(m_themes.themes.size());
    m_theme_art_blur.resize(m_themes.themes.size());
    m_theme_art_asked.resize(m_themes.themes.size());
    m_theme_art_drawn.resize(m_themes.themes.size());
    int &f = m_shop.focus[THEMES_PAGE];
    f = std::min(f, static_cast<int>(m_themes.themes.size()) - 1);
    // The open page's theme, now installed (or not).
    for (const StoreTheme &theme : m_themes.themes)
        if (m_theme_detail.open && theme.id == m_theme_detail.theme.id)
            m_theme_detail.theme.installed = theme.installed;
}

// A new list: its first page is asked for, the old one goes from the screen.
void Frontend::themes_start(int sort, std::string search) {
    m_themes_asked = true;
    for (auto *textures : { &m_theme_art, &m_theme_art_blur })
        for (Texture &t : *textures)
            m_gfx.destroy_texture(t);
    m_theme_art.clear();
    m_theme_art_blur.clear();
    m_theme_art_asked.clear();
    m_themes = {};
    m_themes.sort = std::clamp(sort, 0, THEME_SORTS - 1);
    m_themes.search = std::move(search);
    m_themes.busy = true;
    m_shop.focus[THEMES_PAGE] = -1;
    m_shop.scroll[THEMES_PAGE] = 0.f;
    m_host.find_themes(m_themes.sort, m_themes.search);
}

void Frontend::themes_want_more() {
    if (!m_themes.more() || (m_themes.failed && m_host.seconds() < m_themes_retry))
        return;
    m_themes.failed = false;
    m_themes.busy = true;
    m_host.more_themes();
}

// About 1.3 MB a picture and thousands of themes: past this many, the one not drawn
// for longest goes (it is read from the SD card again when its card comes back).
template <typename Asked>
void Frontend::keep_newest_art(std::vector<Texture> &sharp, std::vector<Texture> &soft, std::vector<Asked> &asked, const std::vector<float> &drawn) {
    constexpr int KEPT = 96;
    int count = 0, oldest = -1;
    for (int i = 0; i < static_cast<int>(sharp.size()); i++)
        if (sharp[i]) {
            count++;
            if (oldest < 0 || drawn[i] < drawn[oldest])
                oldest = i;
        }
    if (count <= KEPT)
        return;
    m_gfx.destroy_texture(sharp[oldest]);
    m_gfx.destroy_texture(soft[oldest]);
    asked[oldest] = {};
}

// A card's picture, once it is on the card and the card is shown.
void Frontend::want_theme_art(int index) {
    if (index < 0 || index >= static_cast<int>(m_themes.themes.size()) || index >= static_cast<int>(m_theme_art_asked.size()))
        return;
    m_theme_art_drawn[index] = m_time;
    const std::string &file = m_themes.themes[index].preview;
    if (file.empty() || m_theme_art_asked[index] == file)
        return;
    m_theme_art_asked[index] = file;
    m_loader->request(index, ImageLoader::Kind::theme_art, file);
}

// Typed on the console's keyboard; an empty search shows every theme again.
void Frontend::theme_search() {
    std::string text = m_themes.search;
    if (!m_host.edit_text(std::string(m_lang("Search themes")), text, 64))
        return;
    while (!text.empty() && text.back() == ' ')
        text.pop_back();
    while (!text.empty() && text.front() == ' ')
        text.erase(text.begin());
    m_chose = true;
    if (text != m_themes.search || m_themes.failed)
        themes_start(m_themes.sort, text);
}

void Frontend::open_theme_sort() {
    std::vector<std::string> items(THEME_SORT_NAMES, THEME_SORT_NAMES + THEME_SORTS);
    Rect anchor{};
    for (const auto &[id, rect] : m_shop.hits)
        if (id / HIT_KIND == HIT_SORT)
            anchor = rect;
    if (anchor.w <= 0.f)
        anchor = { S_X + S_W - 260.f, S_TOP + 10.f, 260.f, 40.f };
    open_popover(3, "Sort by", items, m_themes.sort, anchor);
}

// A theme's card: its picture (the site's look at it on a Vita), its name and
// its downloads.
void Frontend::draw_theme_card(int index, const Rect &art, float focus, float alpha) {
    const StoreTheme &theme = m_themes.themes[index];
    want_theme_art(index);
    const float grow = 1.f + 0.045f * focus;
    const Rect r = Rect::centered(art.cx(), art.cy() - 3.f * focus, art.w * grow, art.h * grow);
    const float radius = 18.f;
    if (focus > 0.01f)
        m_look.focus_glow(r, radius, focus * alpha);
    else
        m_gfx.rounded_rect({ r.x + 4.f, r.y + 10.f, r.w - 8.f, r.h - 4.f }, radius, { 0, 0, 0, 0.32f * alpha }, 18.f);
    if (index < static_cast<int>(m_theme_art.size()) && m_theme_art[index]) {
        const Texture &t = m_theme_art[index];
        const float ratio = r.w / r.h;
        Rect src{ 0, 0, static_cast<float>(t.width), static_cast<float>(t.height) };
        if (src.w / src.h > ratio) {
            const float w = src.h * ratio;
            src.x = (src.w - w) * 0.5f;
            src.w = w;
        } else {
            const float h = src.w / ratio;
            src.y = (src.h - h) * 0.5f;
            src.h = h;
        }
        m_gfx.image(t, r, radius, WHITE.with_alpha(alpha), &src);
    } else {
        m_gfx.rounded_rect(r, radius, Color::hex(0x2c4f7a, alpha), Color::hex(0x14283f, alpha));
    }
    m_gfx.rounded_rect({ r.x, r.y, r.w, r.h * 0.42f }, radius, { 1, 1, 1, 0.1f * alpha }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(r, radius, 1.2f + 1.2f * focus, { 1, 1, 1, (0.22f + 0.6f * focus) * alpha });
    if (theme.installed) {
        const std::string state(m_lang("Installed"));
        const Color green = Color::hex(0x7fe0a0);
        const float w = m_fonts.measure(state, 13.f, true) + 22.f;
        const Rect tag{ r.x + 12.f, r.y + 12.f, w, 26.f };
        m_gfx.rounded_rect(tag, 13.f, { 0.03f, 0.08f, 0.14f, 0.72f * alpha });
        m_gfx.rounded_outline(tag, 13.f, 1.f, green.with_alpha(0.7f * alpha));
        m_fonts.draw(state, tag.cx(), tag.cy() + m_fonts.cap_height(13.f, true) * 0.5f, 13.f, green.with_alpha(alpha), Align::center, true);
    }
    if (focus > 0.01f)
        m_look.focus_outline(r, radius, focus * alpha);
    const float ty = art.y + art.h + 30.f + 4.f * focus;
    m_look.text_shadowed(theme.title, art.x + 2.f, ty, 18.f, WHITE.with_alpha(alpha), Align::left, true, art.w - 4.f);
    if (theme.downloads > 0)
        m_fonts.draw(m_lang("{} downloads", count_text(theme.downloads)), art.x + 2.f, ty + 23.f, 15.f, { 1, 1, 1, 0.58f * alpha }, Align::left, false,
            art.w - 4.f);
}

// The Themes page: a search bar and the order over the cards; the next page
// of the list comes as the end nears.
void Frontend::draw_shop_themes(float alpha, float dx) {
    Shop &s = m_shop;
    const float sy = s.scroll[THEMES_PAGE];
    const bool current = s.page == THEMES_PAGE;
    const bool on_top = current && s.focus[THEMES_PAGE] < 0 && !m_theme_detail.open && !m_popover.open;
    const float hy = S_TOP + 38.f - sy;

    // The search bar: a field with a magnifying glass, the search in it (or what it is for).
    const Rect bar{ S_X + dx, hy - 28.f, 560.f, 46.f };
    const bool bar_focused = on_top && s.top == 0;
    m_gfx.rounded_rect(bar, 23.f, { 1, 1, 1, (bar_focused ? 0.2f : 0.12f) * alpha }, { 1, 1, 1, (bar_focused ? 0.11f : 0.06f) * alpha });
    m_gfx.rounded_outline(bar, 23.f, 1.2f, { 1, 1, 1, 0.26f * alpha });
    {
        const float gx = bar.x + 26.f, gy = bar.cy() - 2.f, rr = 8.f;
        const Color ink{ 1, 1, 1, 0.8f * alpha };
        m_gfx.rounded_outline(Rect::centered(gx, gy, rr * 2.f, rr * 2.f), rr, 2.4f, ink);
        for (int i = 0; i < 4; i++) {
            const float k = rr * 0.72f + i * 1.9f;
            m_gfx.rounded_rect(Rect::centered(gx + k, gy + k, 3.4f, 3.4f), 1.7f, ink);
        }
    }
    const bool searching = !m_themes.search.empty();
    m_fonts.draw(searching ? m_themes.search : std::string(m_lang("Search themes")), bar.x + 52.f, bar.cy() + m_fonts.cap_height(18.f) * 0.5f, 18.f,
        { 1, 1, 1, (searching ? 1.f : 0.55f) * alpha }, Align::left, searching, bar.w - 110.f);
    m_look.button('X', bar.x + bar.w - 26.f, bar.cy(), 24.f, alpha);
    if (bar_focused)
        m_look.focus_ring(bar, 23.f, alpha);
    if (current)
        s.hits.push_back({ HIT_SEARCH * HIT_KIND, bar });

    // The order: a button that opens the list of orders.
    const std::string label(m_lang(THEME_SORT_NAMES[std::clamp(m_themes.sort, 0, THEME_SORTS - 1)]));
    const float w = m_fonts.measure(label, 17.f) + 74.f;
    const Rect sort{ S_X + S_W - w + dx, hy - 25.f, w, 40.f };
    const bool sort_focused = on_top && s.top == 1;
    m_gfx.rounded_rect(sort, 20.f, { 1, 1, 1, (sort_focused ? 0.22f : 0.12f) * alpha }, { 1, 1, 1, (sort_focused ? 0.12f : 0.05f) * alpha });
    m_gfx.rounded_outline(sort, 20.f, 1.2f, { 1, 1, 1, 0.24f * alpha });
    m_look.button('Y', sort.x + 22.f, sort.cy(), 24.f, alpha);
    m_fonts.draw(label, sort.x + 42.f, sort.cy() + m_fonts.cap_height(17.f) * 0.5f, 17.f, WHITE.with_alpha(alpha));
    draw_chevron(sort.x + sort.w - 20.f, sort.cy(), 10.f, 2, { 1, 1, 1, 0.75f * alpha });
    if (sort_focused)
        m_look.focus_ring(sort, 20.f, alpha);
    if (current)
        s.hits.push_back({ HIT_SORT * HIT_KIND, sort });
    // Where they come from, between the two.
    const float credit_x = bar.x + bar.w + 24.f, credit_w = sort.x - 24.f - credit_x;
    if (credit_w > 120.f) {
        m_fonts.draw("PSVita Custom Themes", credit_x, hy - 9.f, 15.f, { 1, 1, 1, 0.75f * alpha }, Align::left, true, credit_w);
        m_fonts.draw(m_lang("psvt.ovh, by Red Squirrel"), credit_x, hy + 12.f, 14.f, { 1, 1, 1, 0.5f * alpha }, Align::left, false, credit_w);
    }

    const std::vector<StoreTheme> &themes = m_themes.themes;
    const int n = static_cast<int>(themes.size());
    // Nothing to show yet, or nothing found, or no connection.
    if (n == 0) {
        const float cy = S_TOP + (S_VIEW_BOTTOM - S_TOP) * 0.5f;
        if (m_themes.busy) {
            draw_spinner(SCREEN_W * 0.5f + dx, cy - 18.f, 18.f, alpha);
            m_fonts.draw(m_lang("Loading themes"), SCREEN_W * 0.5f + dx, cy + 34.f, 19.f, { 1, 1, 1, 0.6f * alpha }, Align::center);
        } else {
            const std::string text = m_themes.failed ? std::string(m_lang("The themes could not be loaded. Is the console online?"))
                : searching                         ? m_lang("No themes were found for “{}”.", m_themes.search)
                                                    : std::string(m_lang("No themes were found."));
            // Offline, how a theme still gets on the console: by hand, from a computer.
            const std::vector<std::string> by_hand = m_themes.failed
                ? wrap("Without a connection, a theme can still be added by hand: download its .zip from psvt.ovh on a computer, put it in switch/vista/install/Themes on the SD card, and install it from the Library.",
                      17.f, 620.f)
                : std::vector<std::string>{};
            float y = cy - 20.f - (by_hand.empty() ? 0.f : 26.f + by_hand.size() * 13.f);
            for (const std::string &line : wrap(text, 19.f, 620.f)) {
                m_fonts.draw(line, SCREEN_W * 0.5f + dx, y, 19.f, { 1, 1, 1, 0.62f * alpha }, Align::center);
                y += 28.f;
            }
            if (m_themes.failed) {
                const std::string again(m_lang("Try again"));
                const Rect r = Rect::centered(SCREEN_W * 0.5f + dx, y + 30.f, m_fonts.measure(again, 19.f, true) + 70.f, 54.f);
                m_look.pill(r, again, current && !m_popover.open ? 'A' : 0, true, false, alpha);
                if (current)
                    s.hits.push_back({ HIT_RETRY * HIT_KIND, r });
                y = r.y + r.h + 44.f;
                for (const std::string &line : by_hand) {
                    m_fonts.draw(line, SCREEN_W * 0.5f + dx, y, 17.f, { 1, 1, 1, 0.5f * alpha }, Align::center);
                    y += 26.f;
                }
            }
        }
        return;
    }
    for (int i = 0; i < n; i++) {
        const float x = S_X + dx + (i % S_COLUMNS) * S_GRID_STEP_X;
        const float y = S_GRID_TOP - sy + (i / S_COLUMNS) * S_GRID_STEP_Y;
        if (y > SCREEN_H || y + S_GRID_STEP_Y < S_TOP - 20.f)
            continue;
        const Rect art{ x, y, S_GRID_W, S_GRID_H };
        const bool focused = current && s.focus[THEMES_PAGE] == i && !m_theme_detail.open && !m_popover.open;
        draw_theme_card(i, art, focused ? 1.f : 0.f, alpha);
        if (current)
            s.hits.push_back({ HIT_GRID_CARD * HIT_KIND + i, { art.x, art.y, art.w, art.h + 56.f } });
    }
    // The next page coming, under the last row.
    const float y = S_GRID_TOP - sy + ((n + S_COLUMNS - 1) / S_COLUMNS) * S_GRID_STEP_Y + 10.f;
    if (m_themes.busy && y < SCREEN_H)
        draw_spinner(SCREEN_W * 0.5f + dx, y, 14.f, alpha);
    else if (m_themes.failed && y < SCREEN_H)
        m_fonts.draw("The themes could not be loaded. Is the console online?", SCREEN_W * 0.5f + dx, y + 6.f, 17.f, { 1, 1, 1, 0.6f * alpha }, Align::center);
}

void Frontend::open_theme_detail(const StoreTheme &theme) {
    ThemeDetail &d = m_theme_detail;
    m_gfx.destroy_texture(d.art);
    m_gfx.destroy_texture(d.blur);
    d = {};
    d.open = true;
    d.theme = theme;
    // Its picture: the card's when the list has it, else its own (after an install).
    bool listed = false;
    for (size_t i = 0; i < m_themes.themes.size(); i++)
        listed = listed || (m_themes.themes[i].id == theme.id && i < m_theme_art.size() && m_theme_art[i]);
    if (!listed && !theme.preview.empty()) {
        d.art_path = theme.preview;
        m_loader->request(-2, ImageLoader::Kind::theme_art, theme.preview);
    }
}

void Frontend::theme_act(int button) {
    ThemeDetail &d = m_theme_detail;
    if (button == TB_USE) {
        if (!m_host.use_vita_theme(d.theme.line())) {
            show_dialog(m_lang("{} is not installed any more. Download it again to use it.", d.theme.title));
            d.theme.installed = false;
            return;
        }
        // On the home screen at once: the Store goes, and the theme shows.
        apply_theme();
        close_shop();
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::select);
        return;
    }
    if (!m_host.start_job(Job::theme_download, d.theme.line())) {
        show_dialog("The download could not start.");
        return;
    }
    m_working.active = true;
    m_working.action = ACT_THEME_GET;
    m_working.target = d.theme.line();
    m_working.progress = -1.f;
    m_working.label = m_lang("Downloading {}", d.theme.title);
}

void Frontend::handle_theme_detail(uint32_t pressed, uint32_t repeated, const Input &input) {
    ThemeDetail &d = m_theme_detail;
    const int count = static_cast<int>(d.buttons.size());
    if (pressed & BUTTON_B) {
        d.open = false;
        return;
    }
    if (count > 0) {
        if (repeated & BUTTON_LEFT)
            d.focus = std::max(0, d.focus - 1);
        if (repeated & BUTTON_RIGHT)
            d.focus = std::min(count - 1, d.focus + 1);
        d.focus = std::clamp(d.focus, 0, count - 1);
        if (pressed & BUTTON_A) {
            m_chose = true;
            theme_act(d.buttons[d.focus].first);
            return;
        }
    }
    if (!input.touching && m_touch_was && m_swiping && input.touch_x - m_touch_start_x > 140.f) {
        d.open = false; // swiped back
        return;
    }
    if (tapped(input))
        for (int i = 0; i < count; i++)
            if (inside(d.buttons[i].second, input.touch_x, input.touch_y)) {
                d.focus = i;
                m_chose = true;
                theme_act(d.buttons[i].first);
                return;
            }
}

// A theme's page: its picture large over a blur of it, its name, downloads and
// tags beside it, and what can be done with it.
void Frontend::draw_theme_detail() {
    ThemeDetail &d = m_theme_detail;
    const StoreTheme &theme = d.theme;
    const float t = ease_out(d.t);
    const Texture *art = d.art ? &d.art : nullptr, *blur = d.blur ? &d.blur : nullptr;
    for (size_t i = 0; i < m_themes.themes.size() && !art; i++)
        if (m_themes.themes[i].id == theme.id && i < m_theme_art.size() && m_theme_art[i]) {
            art = &m_theme_art[i];
            blur = m_theme_art_blur[i] ? &m_theme_art_blur[i] : nullptr;
        }
    const Rect screen{ 0, 0, SCREEN_W, SCREEN_H };
    if (blur)
        m_gfx.image(*blur, screen, 0.f, Color{ 0.64f, 0.68f, 0.76f, t });
    m_gfx.rect(screen, { 0.01f, 0.03f, 0.07f, 0.35f * t }, { 0.01f, 0.03f, 0.07f, 0.65f * t });
    m_gfx.set_transform({ 1.f, 0, 0, (1.f - t) * 70.f, 0, t });

    // Left: the picture, as the site shows the theme on a Vita.
    const Rect pic{ 72.f, 96.f, 680.f, 385.f };
    m_gfx.rounded_rect({ pic.x + 6.f, pic.y + 14.f, pic.w - 12.f, pic.h }, 24.f, { 0, 0, 0, 0.45f }, 24.f);
    if (art)
        m_gfx.image(*art, pic, 24.f, WHITE);
    else
        m_gfx.rounded_rect(pic, 24.f, Color::hex(0x2c4f7a), Color::hex(0x14283f));
    m_gfx.rounded_rect({ pic.x, pic.y, pic.w, pic.h * 0.4f }, 24.f, { 1, 1, 1, 0.08f }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(pic, 24.f, 1.4f, { 1, 1, 1, 0.35f });
    m_fonts.draw(m_lang("From PSVita Custom Themes (psvt.ovh), Red Squirrel's free theme repository."), pic.x + 4.f, pic.y + pic.h + 34.f, 15.f,
        { 1, 1, 1, 0.55f }, Align::left, false, pic.w);

    // Right: its name, how many have it, and its tags.
    const float x0 = 792.f, col_w = SCREEN_W - 64.f - x0;
    float y = 132.f;
    const std::vector<std::string> name = wrap(theme.title, 30.f, col_w);
    for (size_t i = 0; i < name.size() && i < 3; i++) {
        m_look.text_shadowed(name[i], x0, y, 30.f, WHITE, Align::left, true, col_w);
        y += 38.f;
    }
    y += 4.f;
    std::vector<std::string> chips;
    if (theme.installed)
        chips.push_back(std::string(m_lang("Installed")));
    if (theme.downloads > 0)
        chips.push_back(m_lang("{} downloads", count_text(theme.downloads)));
    float cx = x0;
    for (const std::string &chip : chips) {
        const float w = m_fonts.measure(chip, 14.f, true) + 24.f;
        const Rect r{ cx, y - 20.f, w, 28.f };
        const bool installed = &chip == &chips.front() && theme.installed;
        m_gfx.rounded_rect(r, 14.f, { 1, 1, 1, 0.14f }, { 1, 1, 1, 0.07f });
        m_gfx.rounded_outline(r, 14.f, 1.f, installed ? Color::hex(0x7fe0a0, 0.7f) : Color{ 1, 1, 1, 0.2f });
        m_fonts.draw(chip, r.cx(), r.cy() + m_fonts.cap_height(14.f, true) * 0.5f, 14.f, installed ? Color::hex(0x7fe0a0) : Color{ 1, 1, 1, 0.88f },
            Align::center, true);
        cx += w + 8.f;
    }
    if (!chips.empty())
        y += 40.f;
    if (!theme.tags.empty()) {
        m_fonts.draw("TAGS", x0, y, 14.f, accent().light, Align::left, true);
        y += 28.f;
        const std::vector<std::string> lines = wrap(theme.tags, 16.f, col_w);
        for (size_t i = 0; i < lines.size() && y < 540.f; i++) {
            std::string line = lines[i];
            if (y + 24.f >= 540.f && i + 1 < lines.size())
                line += " …";
            m_fonts.draw(line, x0, y, 16.f, { 1, 1, 1, 0.72f }, Align::left, false, col_w);
            y += 24.f;
        }
    }

    // What can be done: put it on (once installed), or download it.
    std::vector<std::pair<int, std::string>> buttons;
    if (theme.installed) {
        buttons.push_back({ TB_USE, "Use this theme" });
        buttons.push_back({ TB_GET, "Download again" });
    } else {
        buttons.push_back({ TB_GET, "Download" });
    }
    d.buttons.clear();
    d.focus = std::clamp(d.focus, 0, static_cast<int>(buttons.size()) - 1);
    float bx = pic.x - 4.f;
    for (size_t i = 0; i < buttons.size(); i++) {
        const float w = std::min(m_fonts.measure(buttons[i].second, 19.f, true) + 70.f, 330.f);
        const Rect r{ bx, 600.f, w, 54.f };
        d.buttons.push_back({ buttons[i].first, r });
        m_look.pill(r, buttons[i].second, static_cast<int>(i) == d.focus ? 'A' : 0, i == 0, false, 1.f);
        if (static_cast<int>(i) == d.focus)
            m_look.focus_ring(r, 27.f, 1.f);
        bx += w + 16.f;
    }
    m_gfx.reset_transform();
    if (t > 0.5f && !m_working.active)
        draw_hints({ { 'A', "Choose" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
}

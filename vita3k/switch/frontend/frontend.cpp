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

// The home screen takes after the Vita's: bubbles on pages over the focused
// game's own picture, each game's LiveArea with its gate, a Settings app with
// its own bubble and LiveArea (pages of settings, their choices in a panel
// from the right) and message dialogs, drawn with today's glass and light.
// Pictures come from the games themselves and the installed firmware.

#include "frontend.h"

#include "fe_assets.h"
#include "fe_gfx.h"
#include "fe_lang.h"
#include "fe_look.h"
#include "fe_qr.h"
#include "fe_scroll.h"

#include <algorithm>
#include <unordered_map>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <sstream>

namespace vfe {

namespace {

constexpr float SCREEN_W = 1280.f;
constexpr float SCREEN_H = 720.f;

// The Vita's 960x544 screen at 1.25x; its information bar is the top 32 pixels.
constexpr float VITA = 1.25f;
constexpr float VITA_X = 40.f;
constexpr float VITA_Y = 40.f;

// The home screen: pages of bubbles in staggered rows.
constexpr int ROWS = 3;

// The Games page's grid: how many icons each row holds, where the rows sit,
// and how big the icons are. The Theme settings choose bubbles (rows of 5, 4
// and 5, as on the Vita) or square tiles, small, medium or large.
struct Grid {
    int counts[ROWS] = { 5, 4, 5 };
    float row_y[ROWS] = { 238.f, 394.f, 550.f };
    float step = 206.f; // from one icon's centre to the next
    float size = 124.f; // a bubble's diameter or a tile's side
};
Grid g_grid, g_folder_grid; // the page's, and a folder's
bool g_square_icons = false;
// The screen's language, for helpers outside the Frontend (date_text).
const Language *g_language = nullptr;
void set_grid(bool squares, int size) {
    g_square_icons = squares;
    size = std::clamp(size, 0, 2);
    static const Grid BUBBLES[3] = {
        { { 6, 5, 6 }, { 238.f, 394.f, 550.f }, 172.f, 104.f },
        { { 5, 4, 5 }, { 238.f, 394.f, 550.f }, 206.f, 124.f },
        { { 4, 3, 4 }, { 240.f, 402.f, 564.f }, 244.f, 142.f },
    };
    static const Grid SQUARES[3] = {
        { { 6, 6, 6 }, { 238.f, 394.f, 550.f }, 150.f, 116.f },
        { { 5, 5, 5 }, { 238.f, 394.f, 550.f }, 172.f, 132.f },
        { { 4, 4, 4 }, { 238.f, 400.f, 562.f }, 208.f, 146.f },
    };
    g_grid = g_folder_grid = squares ? SQUARES[size] : BUBBLES[size];
    // A folder holds three, four and three, as the Vita's.
    g_folder_grid.counts[0] = g_folder_grid.counts[2] = squares ? 4 : 3;
    g_folder_grid.counts[1] = 4;
}
int per_page(const Grid &grid) { return grid.counts[0] + grid.counts[1] + grid.counts[2]; }

// The focused bubble's name, at the top left under the tabs.
constexpr float HEADER_X = 48.f;
constexpr float HEADER_Y = 122.f;

// The Library's card, and its rows.
constexpr Rect LIBRARY{ 120.f, 90.f, 1040.f, 552.f };
constexpr float LIBRARY_LIST_Y = LIBRARY.y + 78.f;
constexpr float LIBRARY_LIST_BOTTOM = LIBRARY.y + LIBRARY.h - 14.f;
constexpr float LIBRARY_HEADER_H = 48.f;
constexpr float LIBRARY_ROW_H = 86.f;
constexpr float LIBRARY_EMPTY_H = 74.f;

// Menus of actions, and what they do.
constexpr float MENU_W = 300.f;
constexpr float MENU_ROW_H = 54.f;
// Pictures of the Store's ports come back from the image loader under these ids.
// How the Store's All ports are ordered (its Y menu), as kept.
enum ShopSort { SORT_DOWNLOADS, SORT_NEWEST, SORT_NAME, SORT_COUNT };
constexpr const char *SORT_NAMES[SORT_COUNT] = { "Most downloaded", "Newest release", "Name (A\u2013Z)" };
constexpr const char *SORT_KEYS[SORT_COUNT] = { "downloads", "newest", "name" };
// The kinds of port (StorePort::category), as the Store names them.
enum ShopKind { KIND_ALL, KIND_ANDROID, KIND_DECOMP, KIND_NATIVE, KIND_COUNT };
constexpr const char *KIND_KEYS[KIND_COUNT] = { "", "android", "decomp", "native" };
constexpr const char *KIND_NAMES[KIND_COUNT] = { "Every kind", "Mobile ports", "Recomps & decomps", "Native ports" };
constexpr const char *KIND_LABELS[KIND_COUNT] = { "", "Mobile port", "Recomp", "Native port" };
// How the Library orders the installed games (its X menu), as kept.
enum LibrarySort { LIBRARY_BY_NAME, LIBRARY_BY_SIZE, LIBRARY_BY_PLAYED, LIBRARY_BY_RECENT, LIBRARY_BY_ADDED, LIBRARY_SORTS };
constexpr const char *LIBRARY_SORT_KEYS[LIBRARY_SORTS] = { "name", "size", "played", "recent", "added" };
constexpr const char *LIBRARY_SORT_NAMES[LIBRARY_SORTS] = { "Name (A\u2013Z)", "Size", "Time played", "Last played", "Recently added" };
constexpr const char *LIBRARY_SORT_LABELS[LIBRARY_SORTS] = { "By name", "Biggest first", "Most played", "Last played", "Newest first" };
enum Act { ACT_CLOSE = 101, ACT_START_ANYWAY = 100, ACT_KERNEL_PAGE = 102, ACT_DEFAULT_SETTINGS = 103, ACT_DECRYPT = 104, ACT_VIEW_UPDATE = 105, ACT_RESTART = 106, ACT_DELETE_LOSSLESS = 107, ACT_START = 1, ACT_SETTINGS, ACT_DELETE_GAME, ACT_DELETE_SAVES, ACT_INSTALL, ACT_DELETE_FILE, ACT_INSTALL_ALL, ACT_SHORTCUT, ACT_ICON, ACT_SET_ICON, ACT_STORE_GET, ACT_THEME_GET, ACT_DELETE_THEME, ACT_RENAME_FOLDER, ACT_REMOVE_FOLDER, ACT_RENAME_GAME, ACT_PATCHES, ACT_PATCH,
    ACT_EXP_INSTALL = 200, ACT_EXP_INSTALL_ZRIF, ACT_EXP_OPEN_DIR, ACT_EXP_TOGGLE_SCAN, ACT_EXP_INSTALL_FOLDER, ACT_EXP_INSTALL_CURRENT_FOLDER, ACT_EXP_SMB_CONNECT, ACT_EXP_SMB_DISCONNECT, ACT_EXP_SMB_EDIT, ACT_EXP_SMB_DELETE, ACT_EXP_SMB_DELETE_CONFIRM, ACT_EXP_USB_EJECT };

// The bar the button hints sit on.

// The Settings app: a glass card of rows, and a glass panel of choices.
constexpr float CARD_X = 160.f;
constexpr float CARD_W = SCREEN_W - CARD_X * 2.f;
constexpr float CARD_Y = 136.f;
constexpr float CARD_BOTTOM = 650.f;
constexpr float LIST_Y = CARD_Y + 8.f;
constexpr float LIST_BOTTOM = CARD_BOTTOM - 8.f;
constexpr float ROW_H = 62.f;
constexpr float PANEL_W = 446.f;
constexpr float PANEL_X = SCREEN_W - PANEL_W - 24.f;
constexpr float PANEL_Y = 56.f;
constexpr float PANEL_BOTTOM = 650.f;
constexpr float PANEL_LIST_Y = PANEL_Y + 78.f;
constexpr float PANEL_ROW_H = 60.f;

const Color SEPARATOR{ 1.f, 1.f, 1.f, 0.07f };
const Color TEXT_DIM{ 1.f, 1.f, 1.f, 0.62f };
const Color SETTINGS_GREEN = Color::hex(0x2f9a14);
const Color WHITE{ 1, 1, 1, 1 };
const Color SHADOW{ 0, 0, 0, 0.55f };

// The firmware's Settings app: its bubble, picture and LiveArea.
constexpr const char *SETTINGS_APP = "NPXS10015";
// Where problems with Vista are reported (the Settings app's LiveArea).
// Where problems with Vista go: its Discord (opened on a phone or computer;
// the Switch's browser cannot run it).
constexpr const char *VISTA_DISCORD = "discord.gg/aZfS5TEeTh";
// Supporting Vista: its Ko-fi page (supporters get a role on the Discord).
constexpr const char *VISTA_KOFI = "ko-fi.com/aks796";
// The Store's bubble (not a Vita app: the home screen's own).
constexpr const char *STORE_APP = "VISTASTORE";
// The firmware's Welcome Park app: kept beside Settings and Store at the top.
constexpr const char *WELCOME_PARK_APP = "NPXS10007";

float clamp01(float t) { return std::clamp(t, 0.f, 1.f); }
float ease_out(float t) {
    t = 1.f - clamp01(t);
    return 1.f - t * t * t;
}
float ease_in_out(float t) {
    t = clamp01(t);
    return t < 0.5f ? 4.f * t * t * t : 1.f - std::pow(-2.f * t + 2.f, 3.f) * 0.5f;
}
float lerp(float a, float b, float t) { return a + (b - a) * t; }
// Past its end a little, then back: a thing that settles into place.
float ease_out_back(float t) {
    t = clamp01(t) - 1.f;
    return 1.f + t * t * (2.70158f * t + 1.70158f);
}
Rect lerp(const Rect &a, const Rect &b, float t) {
    return { lerp(a.x, b.x, t), lerp(a.y, b.y, t), lerp(a.w, b.w, t), lerp(a.h, b.h, t) };
}
// Moves `value` toward `target`, a fixed fraction of the way per second.
float approach(float value, float target, float rate, float dt) {
    return target + (value - target) * std::exp(-rate * dt);
}
// Vita3K's compatibility states (compat/state.h), as its PC list names them,
// in its colours made lighter for the glass.
const char *compat_label(int state) {
    static const char *const LABELS[] = { "Nothing", "Bootable", "Intro", "Menu", "Ingame \u2212", "Ingame +", "Playable" };
    return state >= 0 && state < 7 ? LABELS[state] : "";
}

Color compat_color(int state) {
    static const uint32_t COLORS[] = { 0xff6b6b, 0xa98be8, 0xe86aac, 0x5aa9ff, 0xf0a24a, 0xffd84a, 0x4fd66b };
    return state >= 0 && state < 7 ? Color::hex(COLORS[state]) : Color{ 1, 1, 1, 0.5f };
}

bool inside(const Rect &r, float x, float y) {
    return x >= r.x && x < r.x + r.w && y >= r.y && y < r.y + r.h;
}

// The Vita's screen space (960x544) to ours.
Rect vita_rect(const Rect &vita) {
    return { VITA_X + vita.x * VITA, VITA_Y + vita.y * VITA, vita.w * VITA, vita.h * VITA };
}

struct Slot {
    int page = 0, row = 0, column = 0;
    float x = 0, y = 0;
};

// The rows a page uses: a page with fewer bubbles sits in the middle.
int rows_on_page(int page, int count, const Grid &grid) {
    const int on_page = std::clamp(count - page * per_page(grid), 0, per_page(grid));
    int rows = 0;
    for (int used = 0; rows < ROWS && used < on_page; rows++)
        used += grid.counts[rows];
    return std::max(rows, 1);
}

Slot slot_of(int index, int count, const Grid &grid) {
    Slot slot;
    slot.page = index / per_page(grid);
    int k = index % per_page(grid);
    while (k >= grid.counts[slot.row]) {
        k -= grid.counts[slot.row];
        slot.row++;
    }
    slot.column = k;
    slot.x = SCREEN_W * 0.5f + (k - (grid.counts[slot.row] - 1) * 0.5f) * grid.step;
    const int rows = rows_on_page(slot.page, count, grid);
    slot.y = grid.row_y[slot.row] + (ROWS - rows) * (grid.row_y[1] - grid.row_y[0]) * 0.5f;
    return slot;
}

std::string lowercase(std::string text) {
    for (char &c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return text;
}

// GPU copies of a LiveArea's pictures.
struct LiveTextures {
    Texture background;
    Texture gate;
    struct Frame {
        Texture background, image;
        Rect background_rect, image_rect;
        std::vector<std::string> lines;
        Rect text_rect;
        Color text_color;
        float text_size = 0, line_height = 0;
        bool bold = false;
        int text_align = 0;
    };
    std::vector<Frame> frames;
    Rect gate_rect{ 340.f, 183.f, 280.f, 158.f }; // a1's, until the template says otherwise
    bool loaded = false;
};

class Frontend {
public:
    Frontend(Host &host, const std::vector<AppInfo> &apps, const Options &options)
        : m_host(host)
        , m_apps(apps)
        , m_options(options) {
        for (AppInfo &app : m_apps)
            if (app.own_title.empty())
                app.own_title = app.title;
        std::stable_sort(m_apps.begin(), m_apps.end(), [](const AppInfo &a, const AppInfo &b) {
            const bool a_sys = a.title_id == WELCOME_PARK_APP;
            const bool b_sys = b.title_id == WELCOME_PARK_APP;
            if (a_sys != b_sys)
                return a_sys;
            return lowercase(a.title) < lowercase(b.title);
        });
        // The Settings app comes first, as on the Vita's first page.
        AppInfo settings;
        settings.title_id = SETTINGS_APP;
        settings.title = "Settings";
        settings.settings_app = true;
        if (!options.system_dir.empty())
            settings.app_dir = options.system_dir + "/app/" + SETTINGS_APP;
        m_apps.insert(m_apps.begin(), settings);
        // Then the Store, as the Vita's PlayStation Store bubble sits by it.
        AppInfo store;
        store.title_id = STORE_APP;
        store.title = "Store";
        store.store_app = true;
        m_apps.insert(m_apps.begin() + 1, store);
        m_games = static_cast<int>(apps.size());
    }

    Result run();

private:
    enum class Mode { home, opening, live, closing, launching };

    // What the sounds follow: a frame's state, compared with the one before.
    struct UiState {
        Mode mode = Mode::home;
        int focus = 0, page = 0, live_focus = 0;
        bool settings_open = false, picker_open = false, dialog_open = false;
        int level = 0, row = 0, choice = 0;
        std::string dialog_text;
        int tab = 0, library_focus = -1;
        bool menu_open = false, question_open = false, working = false;
        int menu_choice = 0;
        bool shop_open = false, detail_open = false, popover_open = false;
        bool folder_open = false, moving = false;
        int shop_page = 0, shop_focus = 0, detail_focus = 0, popover_choice = 0;
        bool explorer_open = false;
        int explorer_sub = 0, explorer_focus = 0;
        bool patches_open = false;
        int patches_row = 0;
    };
    UiState ui_state() const;
    void play_sounds(const UiState &before, uint32_t pressed);
    const Accent &accent() const { return m_look.accent(); }

    void load();
    void unload();
    void update(float dt, const Input &input);
    void read_buttons(const Input &input, uint32_t &pressed, uint32_t &repeated);
    // Lists and pages a finger moves (with a glide after a flick).
    struct TouchList {
        Fling *fling = nullptr;
        float *pos = nullptr;
        float max = 0.f;
    };
    TouchList touch_list();
    void drag_lists(const Input &input, bool began);
    void keep_focus_in_lists();
    float settings_max() const;
    float picker_max() const;
    int focused_choices() const;
    float library_max() const;
    void handle_home(uint32_t pressed, uint32_t repeated, const Input &input);
    void handle_live(uint32_t pressed, uint32_t repeated, const Input &input);
    void handle_dialog(uint32_t pressed, const Input &input);
    void handle_settings(uint32_t pressed, uint32_t repeated, const Input &input);
    bool tapped(const Input &input) const;
    void focus_place(int place);
    int app_count() const { return static_cast<int>(m_apps.size()); }
    int nearest_in_row(int page, int row, float x) const;
    void open_app();
    bool is_game(int app) const { return !m_apps[app].settings_app && !m_apps[app].store_app && !m_apps[app].folder; }

    // The Games page's icons: their order, folders, and a finger moving them (fe_home.inc).
    struct Spot {
        float x = 0.f, y = 0.f;
        bool placed = false;
    };
    // The icons shown (the page's, or the open folder's) and how they are laid out.
    const std::vector<int> &icons() const { return m_folder_open ? m_apps[m_folder].inside : m_home; }
    const Grid &grid() const { return m_folder_open ? g_folder_grid : g_grid; }
    int pages() const { return (static_cast<int>(icons().size()) + per_page(grid()) - 1) / per_page(grid()); }
    Slot focus_slot() const { return slot_of(place_of(m_focus), static_cast<int>(icons().size()), grid()); }
    void load_home();
    void save_home();
    int folder_of(int app) const; // the folder an app is in, -1: none
    int place_of(int app) const;
    Spot icon_spot(int app) const;
    int icon_at(float x, float y) const;
    int make_folder(const std::string &name, int place);
    bool ask_folder_name(std::string &name);
    void rename_folder(int folder);
    void rename_game(int app);
    void remove_folder(int folder);
    bool new_folder(int app);
    void put_in_folder(int app, int folder);
    void open_folder(int folder);
    void close_folder();
    void stop_moving();
    bool hold_icons(const Input &input);
    void move_icon(const Input &input);
    int nearest_place(int page, float x, float y, float &distance) const;
    void let_go();
    void tap_while_moving(const Input &input);
    void update_home(float dt, const Input &input);
    void draw_icons(const std::vector<int> &list, const Grid &grid, float scroll, bool entrance);
    void draw_icon(int app, float x, float y, float size, float focus, float alpha);
    void draw_folder_icon(int folder, float cx, float cy, float d, float focus, float alpha);
    void draw_folder(float live_amount);
    void draw_new_folder();
    void draw_held_icon();

    void show_live(const LiveArea &area);
    void live_language_changed();
    void keep_live(const std::string &app_dir, LiveArea &&area);
    void start_live_app();
    void receive_images();
    void free_live();
    // `link`: a web address, shown as a QR code for a phone, with `shown` (the
    // address in short) under the text.
    void show_dialog(const std::string &text, const std::string &link = {}, const std::string &shown = {}, const std::string &title = {});
    void show_xenosphere_code(); // its download page for this Switch, as a QR code
    void load_update_icons();    // Vista's and Xenosphere's icons (the update page, notices)
    const Texture &qr_texture(const std::string &link);
    float text_with_qr(float x, float top, float w, const std::vector<std::string> &lines, float text_size, float line_h, Color color,
        const std::string &link, const std::string &shown, bool draw);

    // A game's Patches (its options): plugins and files from Vista's patch list and
    // Vita3K's code patches, each on or off, the recommended first.
    void receive_patches();
    const std::vector<GamePatch> *patches_of(const std::string &title_id) const;
    void open_patches(int app);
    void handle_patches(uint32_t pressed, uint32_t repeated, const Input &input);
    void switch_patch(bool update);
    void draw_patches();
    float patches_max() const;
    GamePatches m_game_patches;
    struct PatchesView {
        bool open = false;
        float t = 0.f;
        int app = -1;
        int row = 0;
        float scroll = 0.f;
        std::string job_name; // the patch being put on or taken off
        bool job_on = false;
    } m_patches;
    Fling m_patches_fling;

    // Settings
    void open_settings(int app);
    void close_settings();
    int settings_rows() const;
    std::vector<int> top_settings_pages() const;
    int find_settings_page(const std::string &title) const;
    // The open page's settings that show now, and the one the focus is on (none: null).
    std::vector<int> shown_settings() const;
    const Setting *focused_setting() const;
    Setting *focused_setting() { return const_cast<Setting *>(std::as_const(*this).focused_setting()); }
    void open_picker();
    void choose(int choice);
    void reset_to_global();
    Rect settings_button() const;
    // The Settings app's LiveArea: where problems are reported (its bottom-left card).
    Rect help_card() const;
    Rect support_card() const;
    void open_support();
    // Ko-fi's card: a cup with a heart on the accent badge, a title, one line or
    // two of text and the page's address.
    void draw_support_card(const Rect &card, float alpha, bool focused, const std::string &text);
    void draw_link_card(const Rect &card, float content, bool focused, const std::string &title, const std::string &text, const char *address,
        bool cup, const Texture *icon = nullptr);
    // Discord's own icon, on the Report a problem card (read when first shown).
    Texture m_discord_icon;
    bool m_discord_icon_tried = false;
    void open_issues();
    bool has_settings_button() const;

    // Theme
    void request_wallpaper();
    // The picture of the home page shown now: a Vita theme's page's (they change
    // as the pages move), else the wallpaper.
    const std::string &home_wallpaper() const;
    // A Vita theme's other pages' pictures, made into the cache ahead of time.
    void warm_theme_pages();
    // The colour of the home screen's words on the page shown now (a Vita theme's).
    Color home_ink() const;
    // The Settings bubble's icon: a Vita theme's own, else the firmware's.
    void load_settings_icon();
    void apply_theme();
    // The theme the Settings app's unsaved choices make (with the wallpaper
    // choice `wallpaper_choice` while its list is being looked through).
    Theme settings_theme(int wallpaper_choice = -1) const;
    // A Vita theme chosen in Settings: its picture and music in their rows.
    void choose_vita_theme(const std::string &value);
    void preview_theme(const Theme &theme);
    void set_home_songs(const std::string &theme_song);
    bool on_wallpaper_row() const;
    // The Vita theme row's list is open on an installed theme (not None): X deletes it.
    bool on_installed_theme() const;
    // After a Vita theme is deleted: its choices go from the Vita theme, Wallpaper and
    // Music rows, and a row that had one of them chosen goes back to Vista's own.
    void drop_deleted_theme(const std::string &value);

    // The Library, menus of actions, questions and the host's work.
    void receive_library();
    void rebuild_rows();
    void handle_library(uint32_t pressed, uint32_t repeated, const Input &input);
    void focus_library_row(int row);
    float library_row_y(int row) const { return m_row_y[row]; }
    float library_row_h(int row) const;
    Rect library_row_rect(int row) const;
    Rect library_sort_rect(); // the installed games' order, on their header
    Rect library_sort_anchor(); // where its list opens, fixed
    void open_app_menu(int app, const Rect &anchor);
    void open_pending_menu(int index, const Rect &anchor);
    void handle_menu(uint32_t pressed, uint32_t repeated, const Input &input);
    void act(int action);
    void ask(const std::string &title, const std::string &text, const std::string &yes, int action, bool danger);
    void ask_to_close();
    void handle_question(uint32_t pressed, const Input &input);
    // Supporting Vista: asked once, after some hours of play (offer_support),
    // and its QR code whenever the Ko-fi card is pressed.
    void offer_support();
    void handle_support(uint32_t pressed, const Input &input);
    // Lossless.dll (frame generation) in Vista's own folder: a notice, then it moves to
    // config/lsfg, the folder homebrew shares it in. With one there already, asked once
    // whether Vista's copy is deleted.
    void offer_lossless();
    void draw_support();
    // Software Update (Settings' first page, fe_update.inc): a notice once for each
    // new Vista or Xenosphere build (offer_update), a count on the Settings icon and
    // its row while one waits, and the page itself.
    void offer_update();
    void open_update_page();
    bool on_update_page() const;
    int update_badges() const;
    void start_update();
    void finish_update(bool ok);
    void open_release_page();
    void handle_update_page(uint32_t pressed, uint32_t repeated, const Input &input);
    void draw_update_page();
    std::vector<std::pair<char, const char *>> update_hints() const;
    void draw_count_badge(int count, float cx, float cy, float alpha);
    void finish_job(bool ok);
    void remove_app(const std::string &title_id);
    int app_index(const std::string &title_id) const;
    std::string size_text(uint64_t bytes) const;
    int waiting_files() const {
        return static_cast<int>(std::count_if(m_library.pending.begin(), m_library.pending.end(), [](const LibraryItem &i) { return !i.download; }));
    }
    void offer_downloads();
    // The Store (its bubble on the Games page): Vita ports from GitHub, as a
    // store shows them (fe_shop.inc).
    void receive_store();
    int store_updates() const;
    int port_needing_files(const std::string &title_id) const;
    bool ask_for_files(const std::string &title_id);
    // Without Xenosphere (Atmosphère's own kernel) games cannot start: say so, and where to get it.
    bool ask_for_kernel();
    // A game copied into ux0:app still encrypted: offer to decrypt it where it is.
    bool ask_to_decrypt(const std::string &title_id, const std::string &name);
    std::string xenosphere_text(const std::string &atmosphere);
    void open_xenosphere_page(bool in_setup);
    void open_shop(int page = 0);
    void close_shop();
    void shop_rebuild();
    void shop_update(float dt, const Input &input);
    void handle_shop(uint32_t pressed, uint32_t repeated, const Input &input);
    void shop_touch(const Input &input);
    float shop_max() const;
    float shop_focus_y(float &bottom) const;
    int shop_focus_key() const;
    int shop_focused_port() const;
    void open_shop_detail(int port);
    void handle_shop_detail(uint32_t pressed, uint32_t repeated, const Input &input);
    void shop_act(int button);
    void open_shop_sort();
    void draw_shop();
    void draw_shop_bar(float alpha);
    void draw_shop_discover(float alpha, float dx);
    void draw_shop_grid(int page, float alpha, float dx);
    void draw_shop_detail();
    void draw_shop_history();
    void draw_port_card(int port, const Rect &art, float focus, float alpha, int subtitle);
    void draw_port_art(int port, const Rect &rect, float radius, float alpha, bool wide);
    void draw_store_icon(float cx, float cy, float d, float alpha, bool square);
    void want_art(int port);
    std::string port_name(int port) const;
    std::string port_state(int port, Color &color) const;
    // The Store's Themes page (fe_shop.inc): custom Vita themes from psvt.ovh.
    void receive_themes();
    void themes_start(int sort, std::string search); // (a copy: it can be the shown list's own)
    void themes_want_more();
    void want_theme_art(int index);
    void theme_search();
    void open_theme_sort();
    void draw_shop_themes(float alpha, float dx);
    void draw_theme_card(int index, const Rect &art, float focus, float alpha);
    void open_theme_detail(const StoreTheme &theme);
    void handle_theme_detail(uint32_t pressed, uint32_t repeated, const Input &input);
    void theme_act(int button);
    void draw_theme_detail();
    // A small list of choices under what opened it (how a list is sorted).
    void open_popover(int owner, const std::string &title, const std::vector<std::string> &items, int checked, const Rect &anchor);
    void handle_popover(uint32_t pressed, uint32_t repeated, const Input &input);
    void popover_chose(int choice);
    void draw_popover();
    // A soft tick as a list a finger moves passes each row.
    void scroll_tick(int list, float pos, float row_h, bool moving);

    // The setup screens (the first start, or from Settings).
    // From Settings (over_screen): the screen fades into the wallpaper first,
    // and setup is made (prepare_setup) behind it, then comes in.
    void open_setup(bool over_screen = false);
    void prepare_setup();
    void close_setup();
    void look_at_system_software();
    void setup_step(int step);
    // A step that is skipped (Xenosphere's when it is there, Vita3K-nx's when it
    // has nothing to bring over).
    bool setup_step_hidden(int step) const {
        if (m_setup.only_nx)
            return step != SETUP_NX;
        return (step == SETUP_KERNEL && m_setup.kernel_ok) || (step == SETUP_NX && !m_setup.nx.any());
    }
    // The bring over's list (Vita3K-nx's step, and from Settings alone).
    void setup_nx_tiles();
    void load_step_icons();
    void open_bring_over(const BringOver &nx);
    int nx_chosen() const {
        int n = 0;
        for (const auto &tile : m_setup.nx_tiles)
            n += tile.chosen ? 1 : 0;
        return n;
    }
    // Whether that tile is there and chosen (the system software or compiler coming over).
    bool nx_brings(const std::string &key) const {
        for (const auto &tile : m_setup.nx_tiles)
            if (tile.key == key)
                return tile.chosen;
        return false;
    }
    std::vector<std::string> nx_left() const {
        std::vector<std::string> left;
        for (const auto &tile : m_setup.nx_tiles)
            if (!tile.chosen)
                left.push_back(tile.key);
        return left;
    }
    void draw_nx_list(const Rect &view, float in);
    void setup_activate(int id);
    void handle_setup(uint32_t pressed, uint32_t repeated, const Input &input);
    void draw_setup();
    void open_icon_picker(const std::string &title_id, std::vector<IconChoice> choices);
    void close_icon_picker();
    void handle_icon_picker(uint32_t pressed, uint32_t repeated, const Input &input);
    void draw_icon_picker();
    void reload_icon(const std::string &title_id);

    void draw();
    void draw_library(float alpha, float offset); // offset: how far right it is (sliding in)
    void draw_menu();
    void draw_question();
    void draw_working();
    void draw_background(float alpha = 1.f);
    void draw_status(float live_amount);
    // "● Playable" for a game on the compatibility list; its width (0: not listed).
    float draw_compat(const std::string &title_id, float x, float baseline, float size, float alpha, bool shadow = false);
    float draw_status_line(const std::string &title_id, float x, float baseline, float size, float alpha, bool shadow = false, float max_w = 0.f);
    void draw_home(float live_amount);
    void draw_header(float alpha);
    void draw_live(float live_amount);
    void draw_store_live(const Rect &panel, float content);
    void draw_launch();
    void draw_settings();
    void draw_dialog();
    void draw_bottom(float live_amount);
    void draw_hint_bar();
    void draw_hints(const std::vector<std::pair<char, const char *>> &hints, float alpha);
    void draw_bubble(const Texture &icon, float cx, float cy, float d, float focus, float alpha, bool settings_app = false, bool store_app = false);
    void make_settings_glyph(const Image &icon);
    void draw_tile(const Texture &icon, float cx, float cy, float side, float focus, float alpha, bool settings_app = false, bool store_app = false);
    int tab_at(float x, float y) const; // 0 Games, 1 Library; -1 none
    void draw_spinner(float cx, float cy, float radius, float alpha);
    void draw_glow_ring(const Rect &rect, float radius, float alpha);
    void draw_row_highlight(const Rect &rect, float alpha);
    void draw_glass(const Rect &rect, float radius, float alpha);
    void draw_sliders_icon(float cx, float cy, float size, Color color);
    void draw_folder_glyph(float cx, float cy, float size, Color color);
    void draw_check(float cx, float cy, float size, Color color);
    void draw_chevron(float cx, float cy, float size, int direction, Color color); // 0 right, 1 up, 2 down

    // File Explorer (fe_explorer.inc): SD, USB, SMB, and Library scan folders.
    enum class ExplorerSub { browse, smb_form, scan_list };
    struct ExplorerSidebar {
        enum Kind { sd, usb, smb, add_smb, scan_list } kind = sd;
        int index = -1;
        std::string path, title, subtitle;
    };
    struct Explorer {
        bool open = false;
        float t = 0.f;
        ExplorerSub sub = ExplorerSub::browse;
        int pane = 1; // 0 sidebar, 1 file list
        int side_focus = 0;
        float side_scroll = 0.f;
        float side_h = 0.f; // all its rows, as last drawn
        int list_focus = 0;
        float list_scroll = 0.f;
        int smb_focus = 1;
        bool smb_editing = false;
        bool smb_testing = false;
        std::string smb_status;
        ExplorerSmb smb_draft;
        int scan_focus = 0;
        float scan_scroll = 0.f;
        std::string current_path;
        std::string came_from;
        std::string pending_smb_id;
        ExplorerState state;
        bool state_loaded = false;
        ExplorerListing listing;
        std::vector<ExplorerSidebar> sidebar;
        std::vector<std::pair<int, Rect>> side_hits;
        std::string toast;
        float toast_timer = 0.f;
    } m_explorer;
    Fling m_explorer_list_fling;
    Rect library_explorer_rect();
    void explorer_toast(const std::string &text);
    void explorer_refresh_state();
    void open_explorer();
    void close_explorer();
    void explorer_navigate(std::string path);
    static bool explorer_at_root(const std::string &path);
    std::string explorer_breadcrumbs(const std::string &path) const;
    int explorer_list_count() const;
    float explorer_list_max() const;
    float explorer_side_max() const;
    float explorer_scan_max() const;
    void open_explorer_smb_form(const ExplorerSmb *existing);
    void open_explorer_scan_list();
    void open_explorer_entry_menu(const ExplorerEntry &entry, const Rect &anchor);
    void open_explorer_smb_menu(const ExplorerSmb &share, const Rect &anchor);
    void update_explorer(float dt);
    void handle_explorer(uint32_t pressed, uint32_t repeated, const Input &input);
    void draw_explorer();
    void text_shadowed(const std::string &text, float x, float y, float size, Color color, Align align, bool bold = false, float max_width = 0);
    std::vector<std::string> wrap(const std::string &text, float size, float width);
    std::unordered_map<std::string, std::vector<std::string>> m_wrapped; // wrap()'s results
    float pulse() const { return 0.5f + 0.5f * std::sin(m_time * 3.2f); }

    Host &m_host;
    std::vector<AppInfo> m_apps;
    int m_games = 0;
    const Options &m_options;
    Gfx m_gfx;
    Fonts m_fonts;
    Language m_lang; // the screen in the Vita's language (fe_lang.h)
    Look m_look;
    std::unique_ptr<ImageLoader> m_loader;
    std::vector<Texture> m_icons;
    // The firmware Settings icon's toolbox alone and its green (load), for the square
    // tile (draw_tile).
    Texture m_settings_glyph;
    Color m_settings_green;
    std::vector<float> m_focus_amount;

    std::vector<int> m_home; // the Games page: apps and folders (places in m_apps), in order
    std::vector<Spot> m_spots; // where each app's icon is, on its way to its place
    int m_folder = -1; // the folder shown
    bool m_folder_open = false;
    float m_folder_t = 0.f;
    float m_other_scroll = 0.f; // the page's m_page_scroll while a folder is open, then the folder's
    float home_scroll() const { return m_folder_open ? m_other_scroll : m_page_scroll; }
    int m_touched_icon = -1; // the icon the finger came down on
    enum class Over { nothing, place, folder, corner, page };
    struct Moving {
        bool on = false;
        float t = 0.f;
        int app = -1; // the icon the finger has
        int original_home_place = -1; // where the drag began, -1 if inside a folder
        int selected = -1; // the one touched last, which a new folder takes
        int page = 0; // the page it is held over
        float x = 0.f, y = 0.f, grip_x = 0.f, grip_y = 0.f;
        Over over = Over::nothing;
        int over_at = -1;
        double over_since = 0;
        float rest_x = 0.f, rest_y = 0.f; // where the finger last stopped
        double rest_since = 0;
        bool left_folder = false; // in the corner since it came out of a folder there
        float into = 0.f; // over a folder or the corner, about to go into it
        int sinking = -1; // the one going into a folder
        float sunk = 0.f;
    } m_moving;
    Mixer m_mixer;
    bool m_chose = false; // a choice was made this frame (its sound, not "back")
    bool m_sounds_logged = false;

    // The name at the top, crossfading from the bubble before.
    int m_header_app = -1, m_header_old = -1;
    float m_header_mix = 1.f;
    float m_header_time = 0.f; // since it is the one shown

    Mode m_mode = Mode::home;
    int m_focus = 0;
    float m_page_scroll = 0;
    float m_live_t = 0; // 0 home .. 1 LiveArea
    float m_launch_t = 0;
    float m_time = 0;
    LiveTextures m_live;
    int m_live_app = -1;
    float m_live_content = 0; // the LiveArea's pictures fading in
    // The home screen's entrance when Vista starts, as the Wii U's menu: the wallpaper
    // out of black, then the icons one after another, the bars last (intro_at). A
    // button ends it; setup has its own.
    float m_intro = 0.f;
    float m_history_stick_held = 0.f; // seconds the stick has scrolled the version history
    bool m_intro_on = true;
    float intro_at(float start, float length) const { return m_intro_on ? clamp01((m_intro - start) / length) : 1.f; }
    static constexpr float INTRO_END = 2.f;
    int m_live_focus = 0; // 0 the gate, 1 the settings button, 2 the Settings app's help card, 3 its Ko-fi card

    // The focused app's own picture, blurred, crossfading as the focus moves.
    Texture m_backdrop, m_backdrop_old;
    float m_backdrop_mix = 1;
    int m_backdrop_app = -1;
    int m_backdrop_wanted = -1;
    float m_backdrop_wait = 0;

    uint32_t m_held = 0;
    double m_repeat_at[4] = {};
    bool m_touch_was = false;
    float m_touch_start_x = 0, m_touch_start_y = 0;
    float m_touch_last_x = 0, m_touch_last_y = 0;
    float m_drag_y = 0;
    bool m_dragging = false; // a finger moving a list (its release is not a tap)
    bool m_swiping = false; // a finger moving sideways (to the other tab)
    bool m_caught = false; // the touch stopped a gliding list (not a tap)
    double m_touch_start_time = 0;
    Fling m_library_fling, m_settings_fling, m_picker_fling, m_page_fling;
    bool m_page_drag = false; // the pages of bubbles follow the finger

    struct DialogText {
        std::string text, link, shown, title;
    };
    struct Dialog {
        std::vector<DialogText> pending;
        std::string text, link, shown, title;
        bool open = false;
        float t = 0;
    } m_dialog;

    // The Settings app: the list of pages (level 0) or one page (level 1),
    // and the panel of choices for the selected row.
    struct SettingsView {
        bool open = false;
        float t = 0;
        int app = -1; // the game, or -1 for the global settings
        SettingsScope scope;
        int level = 0, page = 0, row = 0;
        int saved_row = 0;
        int parent_page = 0, parent_row = 0;
        float parent_scroll = 0;
        float scroll = 0;
        bool dirty = false;
        struct Picker {
            bool open = false;
            float t = 0;
            int choice = 0;
            float scroll = 0;
        } picker;
    } m_settings;

    // The setup screens: a glass panel over the wallpaper, one step at a time.
    // In the order a new device's setup goes: hello, the language, what it is,
    // what it fetches (or what to bring on the SD card), the name, the look.
    enum SetupStep { SETUP_VISTA, SETUP_LANGUAGE, SETUP_WELCOME, SETUP_KERNEL, SETUP_NX, SETUP_SYSTEM, SETUP_COMPILER, SETUP_NAME, SETUP_ART, SETUP_LOOK, SETUP_DONE,
        SETUP_STEPS };
    enum SetupId { SC_BACK = 1, SC_NEXT, SC_DOWNLOAD, SC_NAME, SC_MUSIC, SC_RETRY, SC_KERNEL_PAGE, SC_NX_ALL, SC_WALLPAPER = 100, SC_ACCENT = 200, SC_LANGUAGE = 300,
        SC_ICONS = 400, SC_SIZE = 410, SC_STYLE = 420, SC_KEY_TYPE = 500, SC_KEY_FOUND = 510, SC_NX_TILE = 1000 };
    struct Setup {
        bool open = false;
        bool from_settings = false; // B leaves it on its first step
        float t = 0.f;
        float cover = 1.f; // the screen under it fading into the wallpaper, first (from Settings)
        bool prepare_pending = false; // made once that has
        int step = 0;
        float slide = 1.f; // the step coming in
        float anim = 0.f; // seconds on this step (the name's card plays out)
        bool intro_pending = false; // the card waits for its music to be made
        float intro_wait = 0.f;
        bool music_started = false; // the home screen's music, after the intro
        int direction = 1;
        int focus_id = SC_NEXT;
        std::vector<std::pair<int, Rect>> controls; // laid out by the last draw
        bool firmware_fetched = false; // downloaded now: installs when setup ends
        bool fw_installed = false, fw_waiting = false, compiler = false; // looked at on each step
        int downloading = -1; // the step whose download runs
        bool cancelled = false; // that download, with B
        float progress = -1.f;
        std::string progress_label, error;
        std::vector<Texture> wallpapers;
        std::vector<std::string> wallpaper_names;
        Texture icon; // Vista's own, on the welcome card
        Texture kernel_icon; // Xenosphere's, on its card
        Theme theme;
        int language = 1; // the Vita's (SceSystemParamLang)
        // The game art step: the SteamGridDB key in use, and the ones found on the card.
        std::string key;
        std::vector<FoundKey> keys;
        bool key_changed = false;
        bool online = true; // looked at on the download steps
        // Xenosphere: whether the system gives the Vita layout (its step shows only
        // when not), and Atmosphère's version, for the release to get.
        bool kernel_ok = true;
        std::string atmosphere;
        // Vita3K-nx on the card: what it has that Vista lacks (its step shows only
        // then). Its list: the games, then ux0:data, the system software and the
        // shader compiler, each chosen unless the player leaves it behind; what
        // is chosen comes over when setup ends.
        BringOver nx;
        struct NxTile {
            std::string key; // the title ID, or BRING_OVER_DATA, _FIRMWARE or _COMPILER
            std::string name, what;
            std::string icon_path;
            Texture icon;
            bool icon_tried = false;
            bool chosen = true;
        };
        std::vector<NxTile> nx_tiles;
        float nx_scroll = 0.f; // the list's, following the focus
        Rect nx_view; // where it shows: a tap outside it is not on it
        bool only_nx = false; // opened from Settings: this step alone
        Texture step_icons[SETUP_STEPS]; // each step's own (data/home/setup)
        Texture nx_icon; // Vita3K-nx's
        bool loaded = false; // has textures to free
    } m_setup;

    // SteamGridDB's icons for a game, its own first.
    struct IconPicker {
        bool open = false;
        float t = 0.f;
        int choice = 0;
        std::string target, name;
        std::vector<Texture> pictures; // [0] the game's own icon (icon0.png)
        std::vector<std::string> urls; // [0] empty: the game's own icon
        std::vector<Rect> tiles;
    } m_icon_picker;

    // The wallpaper list shows each choice on the screen as it is looked at.
    int m_preview_choice = -1;
    float m_preview_wait = 0.f;
    bool m_warmed = false; // the other wallpapers made ahead of time
    std::string m_wall_want; // the picture the wallpaper was last asked to be

    // The Store's catalog and its pictures (icons, and the wider art: the
    // ports' LiveArea backgrounds, sharp and blurred, asked for when shown).
    Store m_store;
    bool m_store_known = false;
    std::vector<Texture> m_store_icons, m_store_icon_blur, m_store_art, m_store_art_blur;
    std::vector<char> m_store_art_asked;
    std::vector<float> m_store_art_drawn; // when (m_time)
    Texture m_store_wall; // the Store LiveArea's backdrop (store_wall, composed by the loader)
    // The Themes page's list (the host reads it a page at a time) and the
    // themes' pictures, sharp and blurred, by their place in it.
    ThemeList m_themes;
    bool m_themes_asked = false;
    double m_themes_retry = 0; // when a page that failed may be asked for again
    std::vector<Texture> m_theme_art, m_theme_art_blur;
    std::vector<std::string> m_theme_art_asked; // the picture file each was asked for
    std::vector<float> m_theme_art_drawn;
    template <typename Asked>
    void keep_newest_art(std::vector<Texture> &sharp, std::vector<Texture> &soft, std::vector<Asked> &asked, const std::vector<float> &drawn);
    std::string m_store_wall_asked, m_store_wall_shown;
    // LiveAreas read ahead (the focused bubble's once it rests a moment, and the
    // Settings app's from the start), by app folder, so opening one shows it at once.
    std::vector<std::pair<std::string, LiveArea>> m_live_ahead;
    int m_live_rest_app = -1;
    float m_live_rest = 0.f;
    double m_live_asked_at = 0.0;
    int m_shop_perf_frames = 0, m_shop_perf_slow = 0;
    float m_shop_perf_worst = 0.f, m_shop_perf_time = 0.f;
    // Every frame's parts, summed until the Store's log line (run(), shop_update).
    uint64_t m_frame_count = 0, m_frame_draws = 0, m_frame_quads = 0;
    double m_frame_update = 0, m_frame_draw = 0, m_frame_present = 0;
    // The home screen's slowest frame every 5 s, when one went over 20 ms: its parts
    // and what was on the screen, for the log.
    struct SlowFrames {
        double window_start = -1.0, worst = 0.0, update = 0.0, draw = 0.0, present = 0.0;
        int frames = 0, slow = 0;
        uint32_t draws = 0;
        std::string where;
    } m_slow;
    void log_slow_frames(double now, double update, double draw, double present, uint32_t draws);
    std::string screen_now() const;
    void reset_frame_times() {
        m_frame_count = m_frame_draws = m_frame_quads = 0;
        m_frame_update = m_frame_draw = m_frame_present = 0;
    }

    // The Store app: Discover (a featured banner and shelves), every port in
    // a grid to sort, and what is installed; a port's page over them.
    struct Shelf {
        std::string title;
        std::vector<int> ports;
        int subtitle = 0; // under a card: 0 its author, 1 its release date, 2 its downloads
    };
    struct Shop {
        bool open = false;
        float t = 0.f;
        int page = 0; // 0 Discover, 1 All ports, 2 Installed, 3 Themes
        float page_t = 0.f;
        float scroll[4] = {};
        int row = 0; // Discover: 0 the banner, then the shelves
        std::vector<Shelf> shelves;
        std::vector<int> column; // each shelf's focused card
        std::vector<float> shelf_x; // and how far along it is scrolled
        std::vector<int> featured;
        std::vector<int> wall; // the LiveArea's backdrop: the most downloaded ports with a picture
        int feature = 0;
        float feature_shown = 0.f, feature_wait = 0.f;
        std::vector<int> grid[3]; // pages 1 and 2: their ports in order
        int focus[4] = { 0, 0, 0, 0 }; // pages 1 to 3: the focused card (-1: the buttons above them)
        int top = 0; // Themes, on the row above the cards: 0 the search bar, 1 the order
        int sort = 0; // ShopSort
        int kind = 0; // ShopKind: All ports shows every kind, or one
        bool unreleased = false; // ports with no release yet are shown
        std::vector<std::pair<int, Rect>> hits; // what a tap can hit, by the last draw
        int drag = -1; // a finger moving: -2 the banner, a shelf (0..), -1 none
        Fling shelf_fling;
        float hero_dx = 0.f;
    } m_shop;
    Fling m_shop_fling;
    Rect m_shop_view; // where the Store's pages show (under its bar)
    struct ShopDetail {
        bool open = false;
        float t = 0.f;
        int port = -1;
        int focus = 0;
        std::vector<std::pair<int, Rect>> buttons; // action, where (by the last draw)
        bool history = false; // its version history is open over it
        float history_t = 0.f, history_scroll = 0.f, history_target = 0.f, history_max = 0.f;
        // The history laid out once (its notes wrapped), drawn a screenful at a time.
        struct HistoryLine {
            enum Kind : uint8_t { rule, release, name, note, missing } kind;
            float y; // from the top of the list
            std::string text, date;
        };
        std::vector<HistoryLine> history_lines;
        float history_height = 0.f;
        bool history_laid_out = false;
    } m_shop_detail;
    Fling m_history_fling;
    // A theme's page: the theme as it was chosen (the list can start over under it).
    struct ThemeDetail {
        bool open = false;
        float t = 0.f;
        StoreTheme theme;
        int focus = 0;
        std::vector<std::pair<int, Rect>> buttons; // action, where (by the last draw)
        Texture art, blur; // its picture, when it is not one the list has
        std::string art_path;
    } m_theme_detail;

    struct Popover {
        bool open = false;
        float t = 0.f;
        int owner = 0; // 1 the Library's order, 2 the Store's
        std::string title;
        std::vector<std::string> items;
        int checked = -1; // the one in use
        int group = -1; // from here on a second set of choices (the Store's kinds)...
        int checked2 = -1; // ...and the one of them in use
        int toggle = -1; // an item that is on or off (the Store's "no release yet")
        bool toggle_on = false;
        int choice = 0;
        Rect anchor, panel;
    } m_popover;

    // Soft ticks while a finger moves a list: the row each list was on.
    int m_tick_row[8] = { -1000, -1000, -1000, -1000, -1000, -1000, -1000, -1000 };
    double m_tick_time = 0.0;

    // Tabs: 0 the games, 1 the Library. Between them the pages follow a
    // finger sideways and settle on a spring (m_tab_t, its speed m_tab_v).
    int m_tab = 0;
    float m_tab_t = 0.f, m_tab_v = 0.f;
    bool m_tab_drag = false;
    float m_tab_drag_from = 0.f;
    Fling m_tab_fling; // only for the finger's speed

    // The Library: what waits in the install folder, then the installed games.
    struct LibraryRow {
        enum Kind { pending_header, pending, pending_empty, installed_header, installed } kind;
        int index = -1; // into m_library.pending, or the app
    };
    Library m_library;
    bool m_library_known = false;
    int m_library_gen = 0;
    std::vector<LibraryRow> m_rows;
    std::vector<float> m_row_y; // each row's top in the list
    float m_rows_h = 0.f;
    int m_library_focus = -1;
    float m_library_scroll = 0.f;
    int m_library_sort = 0; // LibrarySort: how the installed games are ordered
    std::vector<Texture> m_pending_icons;

    // A menu of actions beside what it is for.
    struct Menu {
        bool open = false;
        float t = 0.f;
        struct Item {
            std::string label;
            int action = 0;
            bool danger = false;
        };
        std::vector<Item> items;
        int choice = 0;
        Rect anchor;
        std::string target; // a title ID or a file
        std::string name; // what it is called
        Rect panel; // where it was drawn
    } m_menu;

    // A question with two answers.
    struct SupportAsk {
        bool open = false;
        float t = 0.f;
        bool asking = false; // the one-time ask; else (or once Support is pressed) the QR code
        bool discord = false; // the code of the Discord (Report a problem), not Ko-fi's
        Texture discord_qr;
        bool checked = false; // looked at for this start
        int hours = 0;
        float stage_t = 1.f; // the QR code coming in after the ask
        Texture qr;
        Rect yes_rect, no_rect;
    } m_support;

    struct Question {
        bool open = false;
        float t = 0.f;
        std::string title, text, yes;
        std::string no = "Cancel";
        int icon = 0; // above the title: 1 Vista's, 2 Xenosphere's
        bool danger = false;
        int action = 0;
        std::string target, name;
        Rect yes_rect, no_rect;
    } m_question;

    // Software Update: what the host knows, whether a notice may still be due,
    // and the update while it downloads and installs (the screen goes on meanwhile).
    SoftwareUpdate m_update;
    bool m_update_offer = false;
    enum class LosslessStep { check, told, done } m_lossless = LosslessStep::check;
    bool m_setup_shown = false; // setup ran in this start (it said what Xenosphere needs)
    struct UpdateJob {
        bool active = false;
        bool installed = false; // done: Vista starts again to use it
        float progress = -1.f;
        std::string step;
    } m_update_job;
    float m_update_scroll = 0.f, m_update_content = 0.f, m_update_view = 0.f;
    Texture m_vista_icon, m_xeno_icon;
    Texture m_qr; // the QR code of m_qr_for (qr_texture)
    std::string m_qr_for;
    bool m_update_icons = false;
    std::vector<std::pair<int, Rect>> m_update_buttons; // laid out by draw_update_page: 'A', 'Y', 'X'


    // The host's work (deleting), while the screen waits.
    struct Working {
        bool active = false;
        float t = 0.f;
        std::string label;
        int action = 0;
        std::string target;
        float progress = -1.f; // a download's share done
        bool cancelled = false; // with B: its end says nothing
    } m_working;
    bool working_stops() const { // a download, which B stops
        return m_working.active && !m_working.cancelled
            && (m_working.action == ACT_STORE_GET || m_working.action == ACT_THEME_GET || (m_working.action == ACT_PATCH && m_patches.job_on));
    }

    bool m_done = false;
    Result m_result;
};

// ---------------------------------------------------------------------------

void Frontend::load() {
    load_home();
    m_icons.resize(m_apps.size());
    m_focus_amount.assign(m_apps.size(), 0.f);
    for (size_t i = 0; i < m_apps.size(); i++) {
        if (!m_apps[i].app_dir.empty() && !m_apps[i].settings_app) { // Settings: load_settings_icon()
            Image icon = m_apps[i].icon.empty() ? Image{} : load_image(m_apps[i].icon);
            const std::string path = m_apps[i].app_dir + "/sce_sys/icon0.png";
            if (!icon)
                icon = load_image(path);
            if (icon)
                m_icons[i] = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
            else
                m_host.log("Home screen: no icon for " + m_apps[i].title_id + " (" + m_apps[i].title + "): " + path + ": " + image_error());
        }
        if (!m_options.focus_title_id.empty() && m_apps[i].title_id == m_options.focus_title_id)
            m_focus = static_cast<int>(i);
    }
    load_settings_icon();
    if (m_focus == 0 && m_games > 0 && m_options.focus_title_id.empty()) // the first game, rather than Settings
        m_focus = *std::find_if(m_home.begin(), m_home.end(), [this](int app) { return !m_apps[app].settings_app && !m_apps[app].store_app; });
    if (const int folder = folder_of(m_focus); folder >= 0)
        m_focus = folder;
    m_focus_amount[m_focus] = 1.f;
    m_page_scroll = static_cast<float>(focus_slot().page);
    m_header_app = m_focus;

    m_backdrop_wanted = m_focus;
    m_loader = std::make_unique<ImageLoader>();
    m_loader->set_cache_dir(m_options.cache_dir);
    m_loader->set_language(m_lang.current());
    // Read ahead: the Store's LiveArea picture as it was made last time, and the
    // Settings app's LiveArea (the first bubble, opened often).
    m_loader->request(0, ImageLoader::Kind::store_wall, std::string());
    for (size_t i = 0; i < m_apps.size(); i++) {
        if (m_apps[i].settings_app && !m_apps[i].app_dir.empty())
            m_loader->request(static_cast<int>(i), ImageLoader::Kind::livearea, m_apps[i].app_dir);
    }
    // A wallpaper made before is up from the first frame (a Vita theme's: the
    // picture of the page the focus is on).
    {
        Theme shown = m_look.theme();
        shown.wallpaper = m_wall_want = home_wallpaper();
        Image full, blur;
        if (cached_wallpaper(shown, m_options.cache_dir, full, blur))
            m_look.set_wallpaper(full, blur);
        warm_theme_pages();
    }

    if (!m_options.notice.empty())
        show_dialog(m_options.notice);
    // With nothing installed yet, or after an install, the Library comes first.
    if (m_games == 0 || m_options.open_library) {
        m_tab = 1;
        m_tab_t = 1.f;
    }
    if (!m_look.wallpaper_ready())
        request_wallpaper();
    if (m_options.open_store) {
        // After a theme's install: its page, now with what puts it on.
        StoreTheme theme;
        if (StoreTheme::from_line(m_options.store_theme, theme)) {
            open_shop(3);
            theme.installed = true;
            open_theme_detail(theme);
        } else {
            open_shop();
        }
    }
    const std::string sort = m_host.preference("library-sort");
    for (int i = 0; i < LIBRARY_SORTS; i++)
        if (sort == LIBRARY_SORT_KEYS[i])
            m_library_sort = i;
    const std::string store_sort = m_host.preference("store-sort");
    for (int i = 0; i < SORT_COUNT; i++)
        if (store_sort == SORT_KEYS[i])
            m_shop.sort = i;
    m_shop.unreleased = m_host.preference("store-unreleased") == "true";
    const std::string store_kind = m_host.preference("store-kind");
    for (int i = 1; i < KIND_COUNT; i++)
        if (store_kind == KIND_KEYS[i])
            m_shop.kind = i;
    rebuild_rows(); // the installed games, until the scan knows the rest
    m_host.scan_library();
    m_host.scan_store();
    m_host.scan_patches();
}

void Frontend::unload() {
    m_loader.reset();
    free_live();
    m_gfx.destroy_texture(m_store_wall);
    m_store_wall_asked.clear();
    m_store_wall_shown.clear();
    m_live_ahead.clear();
    for (Texture &icon : m_icons)
        m_gfx.destroy_texture(icon);
    for (Texture &icon : m_pending_icons)
        m_gfx.destroy_texture(icon);
    for (auto *list : { &m_store_icons, &m_store_icon_blur, &m_store_art, &m_store_art_blur })
        for (Texture &t : *list)
            m_gfx.destroy_texture(t);
    m_look.shutdown();
    m_gfx.destroy_texture(m_backdrop);
    m_gfx.destroy_texture(m_backdrop_old);
    m_gfx.destroy_texture(m_settings_glyph);
    m_gfx.destroy_texture(m_vista_icon);
    m_gfx.destroy_texture(m_xeno_icon);
    m_update_icons = false;
    m_gfx.destroy_texture(m_qr);
    m_qr_for.clear();
}

void Frontend::free_live() {
    m_gfx.destroy_texture(m_live.background);
    m_gfx.destroy_texture(m_live.gate);
    for (auto &frame : m_live.frames) {
        m_gfx.destroy_texture(frame.background);
        m_gfx.destroy_texture(frame.image);
    }
    m_live = {};
    m_live_app = -1;
    m_live_content = 0;
    m_live_focus = 0;
}

void Frontend::show_dialog(const std::string &text, const std::string &link, const std::string &shown, const std::string &title) {
    if (m_dialog.open)
        m_dialog.pending.push_back({ text, link, shown, title });
    else {
        m_dialog.text = text;
        m_dialog.link = link;
        m_dialog.shown = shown;
        m_dialog.title = title;
        m_dialog.open = true;
    }
}

// A web address's QR code: dark modules on white with the standard's quiet zone
// of four, 8 pixels a module (drawn smaller, so its edges stay sharp). Made once
// for the address that is up.
const Texture &Frontend::qr_texture(const std::string &link) {
    if (link == m_qr_for)
        return m_qr;
    m_gfx.destroy_texture(m_qr);
    m_qr_for = link;
    int size = 0;
    const std::vector<uint8_t> modules = qr_encode(link, size);
    if (modules.empty())
        return m_qr;
    constexpr int QUIET = 4, PX = 8;
    const int side = (size + 2 * QUIET) * PX;
    std::vector<uint8_t> rgba(static_cast<size_t>(side) * side * 4, 255);
    for (int y = 0; y < side; y++)
        for (int x = 0; x < side; x++) {
            const int mx = x / PX - QUIET, my = y / PX - QUIET;
            if (mx >= 0 && my >= 0 && mx < size && my < size && modules[my * size + mx]) {
                uint8_t *p = &rgba[(static_cast<size_t>(y) * side + x) * 4];
                p[0] = 0x12, p[1] = 0x16, p[2] = 0x1C;
            }
        }
    m_qr = m_gfx.create_texture(side, side, rgba.data());
    return m_qr;
}

// Text beside a web address's QR code (at the left), with the address in short
// under the text; the text is centred against the code. Returns the height taken
// (measures only, without draw). `lines` are wrapped to w - QR_SIDE - QR_GAP.
static constexpr float QR_SIDE = 176.f, QR_GAP = 34.f;
float Frontend::text_with_qr(float x, float top, float w, const std::vector<std::string> &lines, float text_size, float line_h, Color color,
    const std::string &link, const std::string &shown, bool draw) {
    const float link_size = 18.f, link_gap = 10.f;
    const float text_h = lines.size() * line_h + (shown.empty() ? 0.f : link_gap + line_h);
    const float h = std::max(QR_SIDE, text_h);
    if (!draw)
        return h;
    const Rect code{ x, top + (h - QR_SIDE) * 0.5f, QR_SIDE, QR_SIDE };
    if (const Texture &qr = qr_texture(link)) {
        m_gfx.rounded_rect(code, 14.f, WHITE);
        m_gfx.image(qr, code, 14.f, WHITE);
    }
    const float tx = x + QR_SIDE + QR_GAP;
    float y = top + (h - text_h) * 0.5f + line_h * 0.5f;
    for (const std::string &line : lines) {
        m_fonts.draw(line, tx, y + m_fonts.cap_height(text_size) * 0.5f, text_size, color, Align::left);
        y += line_h;
    }
    if (!shown.empty()) {
        y += link_gap;
        m_fonts.draw(shown, tx, y + m_fonts.cap_height(link_size) * 0.5f, link_size, m_look.accent().light, Align::left, true, w - QR_SIDE - QR_GAP);
    }
    return h;
}

Result Frontend::run() {
    if (!m_gfx.init())
        return { Action::exit, {} };
    m_fonts.init(m_gfx, m_options.regular_fonts, m_options.bold_fonts);
    m_lang.load(m_options.lang_dirs, m_host.system_language());
    m_fonts.set_language(&m_lang);
    g_language = &m_lang;
    m_look.init(m_gfx, m_fonts);
    m_look.set_theme(m_host.theme());
    set_grid(m_look.theme().square_icons, m_look.theme().icon_size);
    load();
    if (!m_options.cache_dir.empty())
        m_mixer.set_cache_file(m_options.cache_dir + "/sounds.bin");
    m_mixer.set_bundle_file(m_options.sounds_file);
    m_host.start_audio(m_mixer);
    // Songs of the player's own, where there are any, in place of the made
    // music; on the home screen, a Vita theme's music where one is chosen.
    set_home_songs(m_look.theme().music_file);
    if (std::vector<std::string> files = m_host.music_files(1); !files.empty())
        m_mixer.set_playlist(1, std::make_unique<Playlist>(std::move(files), [this](const std::string &path) { return m_host.open_music(path); }));
    m_mixer.set_music(m_look.theme().music);
    if (m_host.setup_wanted())
        open_setup();
    if (m_dialog.open && m_host.sounds_enabled())
        m_mixer.play(Sound::notice);
    double last = m_host.seconds();
    Input input;
    while (!m_done && m_host.poll(input)) {
        const double now = m_host.seconds();
        const float dt = static_cast<float>(std::clamp(now - last, 0.0, 0.1));
        last = now;
        update(dt, input);
        const double drawn_from = m_host.seconds();
        draw();
        const double presented_from = m_host.seconds();
        m_host.present();
        uint32_t draws = 0, quads = 0;
        m_gfx.take_counts(draws, quads);
        m_frame_count++;
        m_frame_update += drawn_from - now;
        m_frame_draw += presented_from - drawn_from;
        m_frame_present += m_host.seconds() - presented_from;
        m_frame_draws += draws;
        m_frame_quads += quads;
        log_slow_frames(now, drawn_from - now, presented_from - drawn_from, m_host.seconds() - presented_from, draws);
    }
    if (m_settings.open) // closed from the HOME menu
        close_settings();
    m_host.stop_audio();
    unload();
    m_fonts.shutdown();
    m_gfx.shutdown();
    return m_result;
}

// ---------------------------------------------------------------------------
// Sounds, from what changed in a frame

Frontend::UiState Frontend::ui_state() const {
    UiState state;
    state.mode = m_mode;
    state.focus = m_focus;
    state.page = focus_slot().page;
    state.live_focus = m_live_focus;
    state.settings_open = m_settings.open;
    state.patches_open = m_patches.open;
    state.patches_row = m_patches.row;
    state.picker_open = m_settings.picker.open;
    state.level = m_settings.level;
    state.row = m_settings.row;
    state.choice = m_settings.picker.choice;
    state.dialog_open = m_dialog.open;
    state.dialog_text = m_dialog.text;
    state.tab = m_tab;
    state.library_focus = m_library_focus;
    state.menu_open = m_menu.open;
    state.menu_choice = m_menu.choice;
    state.question_open = m_question.open;
    state.working = m_working.active;
    state.shop_open = m_shop.open;
    state.shop_page = m_shop.page;
    state.shop_focus = shop_focus_key();
    state.detail_open = m_shop_detail.open;
    state.detail_focus = m_shop_detail.focus;
    state.popover_open = m_popover.open;
    state.popover_choice = m_popover.choice;
    state.folder_open = m_folder_open;
    state.moving = m_moving.on;
    state.explorer_open = m_explorer.open;
    state.explorer_sub = static_cast<int>(m_explorer.sub);
    state.explorer_focus = m_explorer.sub == ExplorerSub::smb_form ? m_explorer.smb_focus
        : m_explorer.sub == ExplorerSub::scan_list                 ? m_explorer.scan_focus
        : m_explorer.pane == 0                                     ? (1000 + m_explorer.side_focus)
                                                                   : m_explorer.list_focus;
    return state;
}

void Frontend::play_sounds(const UiState &before, uint32_t pressed) {
    const bool chose = m_chose;
    m_chose = false;
    if (!m_host.sounds_enabled())
        return;
    const UiState now = ui_state();
    const auto play = [this](Sound sound, float gain = 1.f) { m_mixer.play(sound, gain); };
    if (now.dialog_open && (!before.dialog_open || now.dialog_text != before.dialog_text))
        play(Sound::notice);
    else if (before.dialog_open)
        return; // a dialog takes every press
    else if (now.question_open && !before.question_open)
        play(Sound::notice);
    else if (before.question_open && !now.question_open)
        play(chose ? Sound::select : Sound::back);
    else if (now.working != before.working)
        return;
    else if (now.menu_open != before.menu_open)
        play(now.menu_open ? Sound::open : chose ? Sound::select : Sound::back, 0.8f);
    else if (now.menu_open && now.menu_choice != before.menu_choice)
        play(Sound::move);
    else if (now.popover_open != before.popover_open)
        play(now.popover_open ? Sound::open : chose ? Sound::select : Sound::back, 0.8f);
    else if (now.popover_open) {
        if (now.popover_choice != before.popover_choice)
            play(Sound::move);
    } else if (now.explorer_open != before.explorer_open)
        play(now.explorer_open ? Sound::open : Sound::back);
    else if (now.explorer_open) {
        if (now.explorer_sub != before.explorer_sub)
            play(now.explorer_sub != 0 ? Sound::open : Sound::back, 0.8f);
        else if (now.explorer_focus != before.explorer_focus)
            play(Sound::move);
    } else if (now.patches_open != before.patches_open)
        play(now.patches_open ? Sound::open : Sound::back, 0.8f);
    else if (now.patches_open) {
        if (now.patches_row != before.patches_row)
            play(Sound::move);
        else if (pressed & (BUTTON_UP | BUTTON_DOWN))
            play(Sound::edge);
    } else if (now.shop_open != before.shop_open)
        play(now.shop_open ? Sound::open : Sound::back);
    else if (now.shop_open) {
        // The Store: its pages, cards and a port's page.
        if (now.detail_open != before.detail_open)
            play(now.detail_open ? Sound::open : Sound::back, 0.8f);
        else if (now.detail_open && now.detail_focus != before.detail_focus)
            play(Sound::move);
        else if (now.shop_page != before.shop_page)
            play(Sound::page);
        else if (now.shop_focus != before.shop_focus)
            play(Sound::move);
        else if (pressed & (BUTTON_UP | BUTTON_DOWN | BUTTON_LEFT | BUTTON_RIGHT))
            play(Sound::edge);
    } else if (now.tab != before.tab)
        play(Sound::page);
    else if (now.tab == 1 && now.mode == Mode::home && !now.settings_open && now.library_focus != before.library_focus)
        play(Sound::move);
    else if (now.tab == 1 && now.mode == Mode::home && !now.settings_open && (pressed & (BUTTON_UP | BUTTON_DOWN)))
        play(Sound::edge);
    else if (now.mode == Mode::launching && before.mode != Mode::launching)
        play(Sound::launch);
    else if (now.settings_open != before.settings_open)
        play(now.settings_open ? Sound::open : Sound::back);
    else if (now.settings_open && now.picker_open != before.picker_open)
        play(now.picker_open ? Sound::open : chose ? Sound::select : Sound::back, 0.75f);
    else if (now.settings_open && now.level != before.level)
        play(now.level > before.level ? Sound::open : Sound::back, 0.75f);
    else if (now.mode == Mode::opening && before.mode == Mode::home)
        play(Sound::open);
    else if (now.mode == Mode::closing && before.mode != Mode::closing)
        play(Sound::back);
    else if (now.moving != before.moving)
        play(now.moving ? Sound::open : Sound::select, 0.8f);
    else if (now.folder_open != before.folder_open)
        play(now.folder_open ? Sound::open : Sound::back, 0.8f);
    else if (now.page != before.page)
        play(Sound::page);
    else if (now.focus != before.focus || now.live_focus != before.live_focus || now.row != before.row
        || (now.picker_open && now.choice != before.choice))
        play(Sound::move);
    else if ((pressed & (BUTTON_UP | BUTTON_DOWN | BUTTON_LEFT | BUTTON_RIGHT))
        && (now.mode == Mode::home || now.mode == Mode::live || now.settings_open))
        play(Sound::edge);
}

// ---------------------------------------------------------------------------
// Input

void Frontend::read_buttons(const Input &input, uint32_t &pressed, uint32_t &repeated) {
    // Directions from the D-pad and the stick, repeating while held.
    uint32_t held = input.held;
    if (input.stick_y > 0.55f)
        held |= BUTTON_UP;
    if (input.stick_y < -0.55f)
        held |= BUTTON_DOWN;
    if (input.stick_x < -0.55f)
        held |= BUTTON_LEFT;
    if (input.stick_x > 0.55f)
        held |= BUTTON_RIGHT;
    pressed = held & ~m_held;
    repeated = pressed;
    const double now = m_host.seconds();
    for (int i = 0; i < 4; i++) {
        const uint32_t bit = 1u << i;
        if (pressed & bit)
            m_repeat_at[i] = now + 0.38;
        else if ((held & bit) && now >= m_repeat_at[i]) {
            repeated |= bit;
            m_repeat_at[i] = now + 0.085;
        }
    }
    m_held = held;
}

float Frontend::settings_max() const {
    return std::max(0.f, settings_rows() * ROW_H - (LIST_BOTTOM - LIST_Y));
}

float Frontend::picker_max() const {
    const int count = m_settings.level == 0 ? 2 : focused_choices();
    return std::max(0.f, count * PANEL_ROW_H - (PANEL_BOTTOM - 8.f - PANEL_LIST_Y));
}

float Frontend::library_max() const {
    return std::max(0.f, m_rows_h - (LIBRARY_LIST_BOTTOM - LIBRARY_LIST_Y));
}

// The list a finger on the screen moves now, if any.
Frontend::TouchList Frontend::touch_list() {
    if (m_menu.open || m_question.open || m_dialog.open || m_working.active)
        return {};
    if (m_patches.open) {
        const float max = patches_max();
        if (max <= 0.f)
            return {};
        return { &m_patches_fling, &m_patches.scroll, max };
    }
    if (m_settings.open) {
        if (m_settings.picker.open)
            return { &m_picker_fling, &m_settings.picker.scroll, picker_max() };
        const float max = settings_max();
        if (max <= 0.f)
            return {};
        return { &m_settings_fling, &m_settings.scroll, max };
    }
    if (m_popover.open)
        return {};
    if (m_explorer.open) {
        if (m_explorer.sub == ExplorerSub::browse) {
            const float max = explorer_list_max();
            if (max > 0.f)
                return { &m_explorer_list_fling, &m_explorer.list_scroll, max };
        } else if (m_explorer.sub == ExplorerSub::scan_list) {
            const float max = explorer_scan_max();
            if (max > 0.f)
                return { &m_explorer_list_fling, &m_explorer.scan_scroll, max };
        }
        return {};
    }
    if (m_shop.open) {
        if (m_shop_detail.open && m_shop_detail.history)
            return { &m_history_fling, &m_shop_detail.history_scroll, m_shop_detail.history_max };
        if (m_shop_detail.open || m_theme_detail.open || m_shop.drag != -1)
            return {};
        return { &m_shop_fling, &m_shop.scroll[m_shop.page], shop_max() };
    }
    if (m_mode == Mode::home && m_tab == 1 && !m_tab_drag)
        return { &m_library_fling, &m_library_scroll, library_max() };
    return {};
}

// A finger moving up or down a list scrolls it, as on the Vita: the list
// follows the finger, glides on after a flick and slows down, and gives a
// little past its ends. On the games the pages follow the finger.
void Frontend::drag_lists(const Input &input, bool began) {
    const TouchList list = touch_list();
    const double now = m_host.seconds();
    if (began) {
        m_caught = list.fling && list.fling->press(input.touch_y, now);
        return;
    }
    if (!input.touching) {
        if (m_touch_was)
            for (Fling *fling : { &m_library_fling, &m_settings_fling, &m_picker_fling, &m_shop_fling, &m_history_fling, &m_explorer_list_fling, &m_patches_fling })
                if (fling->held())
                    fling->release();
        return;
    }
    if (!m_dragging && !m_swiping) {
        const float moved_x = std::fabs(input.touch_x - m_touch_start_x), moved_y = std::fabs(input.touch_y - m_touch_start_y);
        if (moved_y > 14.f && moved_y >= moved_x)
            m_dragging = true;
        else if (moved_x > 14.f)
            m_swiping = true;
    }
    if (m_moving.app >= 0 || (m_moving.on && m_touched_icon >= 0))
        return; // the finger moves an icon (hold_icons)
    const float dy = input.touch_y - m_drag_y;
    m_drag_y = input.touch_y;
    // Sideways between the Games and the Library: the pages follow the finger.
    const bool tabs_free = m_mode == Mode::home && !m_shop.open && !m_explorer.open && !m_settings.open && !m_patches.open && !m_menu.open && !m_question.open && !m_dialog.open
        && !m_working.active && !m_popover.open && !m_icon_picker.open && !m_setup.open && !m_page_drag && !m_moving.on && !m_folder_open;
    if (m_swiping && tabs_free) {
        if (!m_tab_drag) {
            m_tab_drag = true;
            m_tab_drag_from = static_cast<float>(m_tab);
            m_tab_fling.press(input.touch_x, now);
            m_library_fling.stop();
        }
        float pos = 0.f;
        m_tab_fling.drag(pos, 0.f, input.touch_x, 0.f, now); // samples the finger
        float t = m_tab_drag_from - (input.touch_x - m_touch_start_x) / SCREEN_W;
        if (t < 0.f || t > 1.f) {
            // Past the first or last tab it gives a little, as a list's end does.
            const float edge = t < 0.f ? 0.f : 1.f, over = std::fabs(t - edge);
            t = edge + (t < 0.f ? -1.f : 1.f) * over / (1.f + over * 6.f) * 0.5f;
        }
        m_tab_t = t;
        m_tab_v = 0.f;
        return;
    }
    if (!m_dragging)
        return;
    if (list.fling) {
        if (!list.fling->held()) // the list changed under the finger
            list.fling->press(input.touch_y, now);
        list.fling->drag(*list.pos, list.max, input.touch_y, dy, now);
        return;
    }
    const bool on_pages = m_mode == Mode::home && m_tab == 0 && !m_settings.open && !m_patches.open && !m_menu.open && !m_question.open
        && !m_dialog.open && !m_working.active;
    if (on_pages) {
        if (!m_page_drag) {
            m_page_drag = true;
            m_page_fling.press(input.touch_y, now);
        }
        float pos = m_page_scroll * SCREEN_H;
        m_page_fling.drag(pos, std::max(0, pages() - 1) * SCREEN_H, input.touch_y, dy, now);
        m_page_scroll = pos / SCREEN_H;
    }
}

// While a finger moves a list (or it glides), the focus stays on a row that
// can be seen, so the list does not pull back to it.
void Frontend::keep_focus_in_lists() {
    if (m_library_fling.busy() && m_library_focus >= 0 && m_library_focus < static_cast<int>(m_rows.size())) {
        const float top = m_library_scroll, bottom = m_library_scroll + (LIBRARY_LIST_BOTTOM - LIBRARY_LIST_Y);
        if (library_row_y(m_library_focus) < top || library_row_y(m_library_focus) + library_row_h(m_library_focus) > bottom)
            for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
                if ((m_rows[i].kind == LibraryRow::pending || m_rows[i].kind == LibraryRow::installed) && library_row_y(i) >= top
                    && library_row_y(i) + library_row_h(i) <= bottom) {
                    m_library_focus = i;
                    break;
                }
    }
    const auto visible = [](float scroll, float view_h, float row_h, int count, int row) {
        if (count <= 0)
            return row;
        const int first = std::clamp(static_cast<int>(std::ceil(scroll / row_h)), 0, count - 1);
        const int last = std::clamp(static_cast<int>((scroll + view_h) / row_h) - 1, first, count - 1);
        return std::clamp(row, first, last);
    };
    if (m_patches.open && m_patches_fling.busy() && m_patches.app >= 0 && m_patches.app < static_cast<int>(m_apps.size())) {
        const std::vector<GamePatch> *list = patches_of(m_apps[m_patches.app].title_id);
        m_patches.row = visible(m_patches.scroll, LIST_BOTTOM - LIST_Y, ROW_H, list ? static_cast<int>(list->size()) : 0, m_patches.row);
    }
    if (!m_settings.open)
        return;
    if (m_settings_fling.busy() && !m_settings.picker.open)
        m_settings.row = visible(m_settings.scroll, LIST_BOTTOM - LIST_Y, ROW_H, settings_rows(), m_settings.row);
    if (m_picker_fling.busy() && m_settings.picker.open) {
        const int count = m_settings.level == 0 ? 2 : focused_choices();
        m_settings.picker.choice = visible(m_settings.picker.scroll, PANEL_BOTTOM - 8.f - PANEL_LIST_Y, PANEL_ROW_H, count, m_settings.picker.choice);
    }
}

bool Frontend::tapped(const Input &input) const {
    return !input.touching && m_touch_was && !m_dragging && !m_swiping && !m_caught
        && std::hypot(input.touch_x - m_touch_start_x, input.touch_y - m_touch_start_y) < 24.f
        && m_host.seconds() - m_touch_start_time < 0.6;
}

void Frontend::update(float dt, const Input &raw_input) {
    m_time += dt;
    m_look.update(dt);
    uint32_t pressed = 0, repeated = 0;
    read_buttons(raw_input, pressed, repeated);
    if (m_intro_on) {
        if (m_setup.t > 0.f)
            m_intro_on = false; // setup's own screens instead
        else if (pressed || raw_input.touching || (m_intro += dt) >= INTRO_END)
            m_intro = INTRO_END;
    }
    // The frame a finger lifts has no position of its own: it is where the
    // finger last was (taps and swipes are judged on release).
    Input input = raw_input;
    if (input.touching) {
        if (!m_touch_was) {
            m_touch_start_x = input.touch_x;
            m_touch_start_y = input.touch_y;
            m_touch_start_time = m_host.seconds();
            m_drag_y = input.touch_y;
            m_dragging = false;
            m_swiping = false;
            m_touched_icon = m_mode == Mode::home && m_tab == 0 ? icon_at(input.touch_x, input.touch_y) : -1;
            drag_lists(input, true);
        }
        m_touch_last_x = input.touch_x;
        m_touch_last_y = input.touch_y;
    } else if (m_touch_was) {
        input.touch_x = m_touch_last_x;
        input.touch_y = m_touch_last_y;
    }
    drag_lists(input, false);
    // A tap on a button's hint presses the button.
    if (tapped(input) && !m_support.open && !m_setup.open && !m_working.active) {
        static constexpr std::pair<char, uint32_t> BUTTONS[] = { { 'A', BUTTON_A }, { 'B', BUTTON_B }, { 'X', BUTTON_X }, { 'Y', BUTTON_Y },
            { 'L', BUTTON_L }, { 'R', BUTTON_R }, { '+', BUTTON_PLUS }, { '-', BUTTON_MINUS } };
        const char letter = m_look.button_at(input.touch_x, input.touch_y);
        for (const auto &[name, button] : BUTTONS)
            if (name == letter) {
                pressed |= button;
                repeated |= button;
                m_caught = true; // and nothing under it
            }
    }
    // Buttons take over from a gliding list.
    if (pressed) {
        m_shop_fling.stop();
        m_library_fling.stop();
        m_settings_fling.stop();
        m_picker_fling.stop();
        m_explorer_list_fling.stop();
        m_patches_fling.stop();
    }
    receive_images();
    receive_patches();
    receive_library();
    receive_store();
    receive_themes();
    if (!m_sounds_logged && m_mixer.ready()) {
        m_sounds_logged = true;
        char line[128];
        std::snprintf(line, sizeof(line), "Home screen: sounds ready (%s, %.2f s)", m_mixer.source(), m_mixer.prepare_seconds());
        m_host.log(line);
    }
    const UiState before = ui_state();

    bool job_ok = false;
    if (m_working.active && m_host.job_finished(job_ok))
        finish_job(job_ok);
    m_menu.t = m_menu.open ? std::min(1.f, m_menu.t + dt / 0.16f) : std::max(0.f, m_menu.t - dt / 0.12f);
    m_question.t = m_question.open ? std::min(1.f, m_question.t + dt / 0.18f) : std::max(0.f, m_question.t - dt / 0.15f);
    m_support.t = m_support.open ? std::min(1.f, m_support.t + dt / 0.22f) : std::max(0.f, m_support.t - dt / 0.16f);
    m_support.stage_t = std::min(1.f, m_support.stage_t + dt / 0.25f);
    // The Store has music of its own.
    m_mixer.set_store(m_shop.open);
    // Software Update: what the host found (its check runs at the start), and the
    // update while it downloads and installs.
    if (m_host.take_update(m_update))
        m_update_offer = true;
    if (m_update_job.active) {
        m_update_job.progress = m_host.update_progress(m_update_job.step);
        bool ok = false;
        if (m_host.update_finished(ok))
            finish_update(ok);
    }
    // The notices and the ask, once the home screen has settled after its start.
    const bool settled = m_library_known && m_time > 3.f && (!m_intro_on || m_intro >= INTRO_END) && !m_moving.on;
    if (m_lossless != LosslessStep::done && settled)
        offer_lossless();
    if (m_update_offer && settled)
        offer_update();
    if (!m_support.checked && settled && !m_update_offer)
        offer_support();
    m_working.t = m_working.active ? std::min(1.f, m_working.t + dt / 0.2f) : std::max(0.f, m_working.t - dt / 0.2f);
    // The tabs settle on a spring, from wherever a finger left them and as fast.
    if (!m_tab_drag) {
        const float k = 230.f, c = 2.f * std::sqrt(k);
        for (float left = dt; left > 0.f; left -= 1.f / 240.f) {
            const float h = std::min(left, 1.f / 240.f);
            m_tab_v += (k * (static_cast<float>(m_tab) - m_tab_t) - c * m_tab_v) * h;
            m_tab_t += m_tab_v * h;
        }
        if (std::fabs(m_tab_t - m_tab) < 0.001f && std::fabs(m_tab_v) < 0.01f) {
            m_tab_t = static_cast<float>(m_tab);
            m_tab_v = 0.f;
        }
    }

    m_dialog.t = m_dialog.open ? std::min(1.f, m_dialog.t + dt / 0.18f) : std::max(0.f, m_dialog.t - dt / 0.15f);
    m_settings.t = m_settings.open ? std::min(1.f, m_settings.t + dt / 0.28f) : std::max(0.f, m_settings.t - dt / 0.22f);
    m_patches.t = m_patches.open ? std::min(1.f, m_patches.t + dt / 0.28f) : std::max(0.f, m_patches.t - dt / 0.22f);
    auto &picker = m_settings.picker;
    picker.t = picker.open ? std::min(1.f, picker.t + dt / 0.2f) : std::max(0.f, picker.t - dt / 0.16f);

    m_icon_picker.t = m_icon_picker.open ? std::min(1.f, m_icon_picker.t + dt / 0.2f) : std::max(0.f, m_icon_picker.t - dt / 0.15f);
    update_explorer(dt);
    m_shop.t = m_shop.open ? std::min(1.f, m_shop.t + dt / 0.3f) : std::max(0.f, m_shop.t - dt / 0.24f);
    m_shop_detail.t = m_shop_detail.open ? std::min(1.f, m_shop_detail.t + dt / 0.28f) : std::max(0.f, m_shop_detail.t - dt / 0.2f);
    m_theme_detail.t = m_theme_detail.open ? std::min(1.f, m_theme_detail.t + dt / 0.28f) : std::max(0.f, m_theme_detail.t - dt / 0.2f);
    m_popover.t = m_popover.open ? std::min(1.f, m_popover.t + dt / 0.16f) : std::max(0.f, m_popover.t - dt / 0.12f);
    if (m_working.active && (m_working.action == ACT_STORE_GET || m_working.action == ACT_THEME_GET)) {
        std::string label;
        m_working.progress = m_host.job_progress(label);
    }
    if (m_working.active && m_working.action == ACT_PATCH) {
        std::string label;
        m_working.progress = m_host.job_progress(label);
    }
    if (!m_icon_picker.open && m_icon_picker.t <= 0.f && !m_icon_picker.pictures.empty())
        close_icon_picker();
    // From Settings, the screen fades out first and setup is made behind it;
    // its own coming in starts after, at no more than a 30th of a second a frame
    // (a long frame would skip it).
    if (m_setup.open && m_setup.cover < 1.f) {
        m_setup.cover = std::min(1.f, m_setup.cover + std::min(dt, 1.f / 30.f) / 0.28f);
        m_setup.t = 0.f;
    } else if (m_setup.open && m_setup.prepare_pending) {
        m_setup.prepare_pending = false;
        prepare_setup();
        m_setup.t = 0.f;
    } else {
        m_setup.t = m_setup.open ? std::min(1.f, m_setup.t + std::min(dt, 1.f / 30.f) / 0.35f) : std::max(0.f, m_setup.t - dt / 0.3f);
    }
    m_setup.slide = std::min(1.f, m_setup.slide + dt / 0.28f);
    if (m_setup.open) {
        m_setup.anim += dt;
        // The card starts with its music (made with the other sounds, which
        // can take a moment on the first start): held up to 3 seconds for it.
        if (m_setup.step == SETUP_VISTA && m_setup.intro_pending) {
            if (m_mixer.ready()) {
                m_mixer.play(Sound::intro);
                m_setup.intro_pending = false;
                m_setup.anim = 0.f;
            } else if ((m_setup.intro_wait += dt) < 3.f) {
                m_setup.anim = 0.f;
            } else {
                m_setup.intro_pending = false;
            }
        }
        if (!m_setup.music_started && (m_setup.step != SETUP_VISTA || m_setup.anim > 5.5f)) {
            m_setup.music_started = true;
            m_mixer.set_music(m_setup.theme.music);
        }
    }
    if (!m_setup.open && m_setup.t <= 0.f && m_setup.loaded)
        close_setup();
    if (m_setup.open && m_setup.downloading >= 0) {
        m_setup.progress = m_host.job_progress(m_setup.progress_label);
        bool ok = false;
        if (m_host.job_finished(ok)) {
            if (ok && m_setup.downloading == SETUP_SYSTEM)
                m_setup.firmware_fetched = true;
            look_at_system_software();
            m_setup.error = ok || m_setup.cancelled ? std::string() : m_host.job_message();
            m_setup.cancelled = false;
            m_setup.downloading = -1;
            m_setup.focus_id = SC_NEXT;
            if (m_host.sounds_enabled())
                m_mixer.play(ok ? Sound::select : Sound::notice);
        }
    }
    if (m_setup.open) {
        handle_setup(pressed, repeated, input);
    } else if (m_support.open) {
        handle_support(pressed, input);
    } else if (m_dialog.open) {
        handle_dialog(pressed, input);
    } else if (m_working.active) {
        if ((pressed & BUTTON_B) && working_stops()) {
            m_working.cancelled = true;
            m_host.cancel_job();
        }
    } else if (m_popover.open) {
        handle_popover(pressed, repeated, input);
    } else if (m_icon_picker.open) {
        handle_icon_picker(pressed, repeated, input);
    } else if (m_question.open) {
        handle_question(pressed, input);
    } else if (m_menu.open) {
        handle_menu(pressed, repeated, input);
    } else if (m_patches.open) {
        handle_patches(pressed, repeated, input);
    } else if (m_settings.open) {
        handle_settings(pressed, repeated, input);
    } else if (m_explorer.open) {
        handle_explorer(pressed, repeated, input);
    } else if (m_shop.open) {
        handle_shop(pressed, repeated, input);
    } else {
        switch (m_mode) {
        case Mode::home:
            if (m_tab_drag)
                break; // a finger has the tabs
            if (m_tab == 0)
                handle_home(pressed, repeated, input);
            else
                handle_library(pressed, repeated, input);
            break;
        case Mode::opening:
        case Mode::live:
            handle_live(pressed, repeated, input);
            break;
        case Mode::closing:
        case Mode::launching:
            break;
        }
    }
    if (m_tab_drag && !input.touching) {
        // Let go: on to the tab it was thrown toward, or the nearer one.
        m_tab_drag = false;
        m_tab_fling.release();
        const float speed = m_tab_fling.velocity() / SCREEN_W; // tabs a second
        m_tab_fling.stop();
        int tab = static_cast<int>(std::lround(std::clamp(m_tab_t, 0.f, 1.f)));
        if (std::fabs(speed) > 0.45f)
            tab = speed > 0.f ? std::min(1, static_cast<int>(std::floor(m_tab_drag_from + 0.01f)) + 1)
                              : std::max(0, static_cast<int>(std::ceil(m_tab_drag_from - 0.01f)) - 1);
        m_tab = std::clamp(tab, 0, 1);
        m_tab_v = std::clamp(speed, -6.f, 6.f);
        m_dragging = m_swiping = false;
    }
    m_touch_was = input.touching;
    if (!input.touching)
        m_page_drag = false;
    play_sounds(before, pressed);
    if (m_focus != m_header_app) {
        m_header_old = m_header_app;
        m_header_app = m_focus;
        m_header_mix = 0.f;
        m_header_time = 0.f;
    }
    m_header_time += dt;
    m_header_mix = approach(m_header_mix, 1.f, 12.f, dt);

    switch (m_mode) {
    case Mode::opening:
        m_live_t = std::min(1.f, m_live_t + dt / 0.42f);
        if (m_live_t >= 1.f && m_mode == Mode::opening)
            m_mode = Mode::live;
        break;
    case Mode::closing:
        m_live_t = std::max(0.f, m_live_t - dt / 0.32f);
        if (m_live_t <= 0.f) {
            m_mode = Mode::home;
            free_live();
        }
        break;
    case Mode::launching:
        m_mixer.set_music(false); // fades with the launch
        m_launch_t = std::min(1.f, m_launch_t + dt / 0.8f);
        if (m_launch_t >= 1.f) {
            m_result = { Action::launch, m_apps[m_live_app].title_id };
            m_done = true;
        }
        break;
    default:
        break;
    }

    // Bubbles grow into focus and back; the pages follow the focus.
    for (size_t i = 0; i < m_focus_amount.size(); i++)
        m_focus_amount[i] = approach(m_focus_amount[i], static_cast<int>(i) == (m_moving.on ? m_moving.selected : m_focus) ? 1.f : 0.f, 14.f, dt);
    if (!m_page_drag)
        m_page_scroll = approach(m_page_scroll, static_cast<float>(m_moving.app >= 0 ? m_moving.page : focus_slot().page), 11.f, dt);
    update_home(dt, input);
    if (m_live.loaded)
        m_live_content = approach(m_live_content, 1.f, 10.f, dt);

    // The focused bubble's LiveArea is read once the focus rests a moment, so it
    // is there when it opens.
    if (m_mode == Mode::home && m_tab == 0 && !m_setup.open && m_focus >= 0 && m_focus < app_count()) {
        if (m_live_rest_app != m_focus) {
            m_live_rest_app = m_focus;
            m_live_rest = 0.f;
        }
        m_live_rest += dt;
        const AppInfo &app = m_apps[m_focus];
        if (m_live_rest >= 0.25f && m_live_rest - dt < 0.25f && !app.app_dir.empty() && !app.store_app
            && std::none_of(m_live_ahead.begin(), m_live_ahead.end(), [&](const auto &kept) { return kept.first == app.app_dir; }))
            m_loader->request(m_focus, ImageLoader::Kind::livearea, app.app_dir);
    }

    // The backdrop follows the focus once it rests for a moment (when the
    // theme's wallpaper is the focused game's picture).
    if (m_look.theme().wallpaper != "game") {
        // nothing to follow
    } else if (m_backdrop_wanted != m_focus) {
        m_backdrop_wanted = m_focus;
        m_backdrop_wait = 0.f;
    }
    if (m_look.theme().wallpaper == "game" && m_backdrop_wanted != m_backdrop_app && m_backdrop_wanted >= 0) {
        m_backdrop_wait += dt;
        if (m_backdrop_wait >= 0.12f && m_backdrop_wait - dt < 0.12f && !m_apps[m_backdrop_wanted].app_dir.empty())
            m_loader->request(m_backdrop_wanted, ImageLoader::Kind::backdrop, m_apps[m_backdrop_wanted].app_dir);
    }
    m_backdrop_mix = approach(m_backdrop_mix, 1.f, 5.f, dt);
    // A Vita theme has a picture for each page: it changes as the pages move.
    if (m_look.theme().wallpaper != "game" && home_wallpaper() != m_wall_want)
        request_wallpaper();

    // Resting on a wallpaper in its list shows it (a moment later, so moving
    // through the list does not make every one).
    if (picker.open && on_wallpaper_row()) {
        if (picker.choice != m_preview_choice) {
            m_preview_choice = picker.choice;
            m_preview_wait = 0.f;
        } else if (m_preview_wait >= 0.f) {
            m_preview_wait += dt;
            if (m_preview_wait >= 0.18f) {
                m_preview_wait = -1.f;
                preview_theme(settings_theme(picker.choice));
            }
        }
    } else {
        m_preview_choice = -1;
    }

    // Lists a finger let go of glide on and slow down; the focus follows.
    m_library_fling.step(m_library_scroll, library_max(), dt);
    shop_update(dt, input);
    // Soft ticks as a finger moves a list past its rows.
    scroll_tick(0, m_library_scroll, LIBRARY_ROW_H, m_library_fling.busy() && m_tab == 1);
    scroll_tick(1, m_settings.scroll, ROW_H, m_settings.open && !picker.open && m_settings_fling.busy());
    scroll_tick(2, picker.scroll, PANEL_ROW_H, m_settings.open && picker.open && m_picker_fling.busy());
    if (m_settings.open) {
        m_settings_fling.step(m_settings.scroll, settings_max(), dt);
        if (picker.open)
            m_picker_fling.step(picker.scroll, picker_max(), dt);
    }
    if (m_explorer.open) {
        if (m_explorer.sub == ExplorerSub::browse)
            m_explorer_list_fling.step(m_explorer.list_scroll, explorer_list_max(), dt);
        else if (m_explorer.sub == ExplorerSub::scan_list)
            m_explorer_list_fling.step(m_explorer.scan_scroll, explorer_scan_max(), dt);
    }
    if (m_patches.open)
        m_patches_fling.step(m_patches.scroll, patches_max(), dt);
    keep_focus_in_lists();

    // The Library's focused row stays in view (not while a finger has it).
    if (!m_library_fling.busy() && m_library_focus >= 0 && m_library_focus < static_cast<int>(m_rows.size())) {
        const float view_h = LIBRARY_LIST_BOTTOM - LIBRARY_LIST_Y;
        const float top = library_row_y(m_library_focus) - (m_library_focus > 0 && m_rows[m_library_focus - 1].kind != LibraryRow::pending
                                                                   && m_rows[m_library_focus - 1].kind != LibraryRow::installed
                                                               ? LIBRARY_HEADER_H
                                                               : 0.f);
        const float bottom = library_row_y(m_library_focus) + library_row_h(m_library_focus);
        float target = m_library_scroll;
        if (top < target)
            target = top;
        if (bottom > target + view_h)
            target = bottom - view_h;
        target = std::clamp(target, 0.f, std::max(0.f, m_rows_h - view_h));
        m_library_scroll = approach(m_library_scroll, target, 16.f, dt);
    }

    // The selected row of the Settings app and of its choices stays in view.
    if (m_settings.open && !m_settings_fling.busy()) {
        const float view_h = LIST_BOTTOM - LIST_Y;
        const float row_y = m_settings.row * ROW_H;
        float target = m_settings.scroll;
        if (row_y < target)
            target = row_y;
        if (row_y + ROW_H > target + view_h)
            target = row_y + ROW_H - view_h;
        target = std::clamp(target, 0.f, settings_max());
        m_settings.scroll = approach(m_settings.scroll, target, 18.f, dt);
    }
    if (m_settings.open && picker.open && !m_picker_fling.busy()) {
        const float panel_h = PANEL_BOTTOM - 8.f - PANEL_LIST_Y;
        const float choice_y = picker.choice * PANEL_ROW_H;
        float panel_target = picker.scroll;
        if (choice_y < panel_target)
            panel_target = choice_y;
        if (choice_y + PANEL_ROW_H > panel_target + panel_h)
            panel_target = choice_y + PANEL_ROW_H - panel_h;
        panel_target = std::clamp(panel_target, 0.f, picker_max());
        picker.scroll = approach(picker.scroll, panel_target, 18.f, dt);
    }
}

void Frontend::receive_images() {
    ImageLoader::Result result;
    // Store pictures and icons come in bursts (all icons when the catalog is read):
    // so many pixels a frame (a picture and its blur, or a handful of icons) keep the
    // frame time even.
    constexpr size_t STORE_UPLOAD_PIXELS = 640 * 1024;
    size_t store_pixels = 0;
    while (store_pixels < STORE_UPLOAD_PIXELS && m_loader->take(result)) {
        if (result.kind == ImageLoader::Kind::wallpaper) {
            if (result.path != m_wall_want)
                continue; // a page moved past before its picture was made
            m_look.set_wallpaper(result.image, result.extra);
            if (!m_warmed) {
                m_warmed = true;
                for (const std::string &name : builtin_wallpapers())
                    m_loader->request(-1, ImageLoader::Kind::warm, name);
            }
            continue;
        }
        if (result.kind == ImageLoader::Kind::store_wall) {
            // The Store LiveArea's picture: the one made last time comes from the cache at
            // the start; the catalog's own replaces it only when it differs.
            if (result.image && !(result.cached && m_store_wall && result.path == m_store_wall_shown)) {
                m_gfx.destroy_texture(m_store_wall);
                m_store_wall = m_gfx.create_texture(result.image.width, result.image.height, result.image.rgba.data(), true, result.image.premultiplied);
                m_store_wall_shown = result.path;
                store_pixels += static_cast<size_t>(result.image.width) * result.image.height;
                char line[160];
                std::snprintf(line, sizeof(line), "Home screen: the Store's LiveArea picture %s in %.0f ms", result.cached ? "read back" : "made",
                    result.seconds * 1000.f);
                m_host.log(line);
            }
            continue;
        }
        if (result.kind == ImageLoader::Kind::store_art || result.kind == ImageLoader::Kind::store_icon) {
            // A Store port's picture or icon, with the blurred copy the loader made
            // (behind its words, or standing in for a picture it has none of).
            const bool art = result.kind == ImageLoader::Kind::store_art;
            std::vector<Texture> &sharp = art ? m_store_art : m_store_icons;
            std::vector<Texture> &soft = art ? m_store_art_blur : m_store_icon_blur;
            const int port = result.app;
            if (port >= 0 && port < static_cast<int>(sharp.size()) && result.image) {
                m_gfx.destroy_texture(sharp[port]);
                m_gfx.destroy_texture(soft[port]);
                sharp[port] = m_gfx.create_texture(result.image.width, result.image.height, result.image.rgba.data(), true, result.image.premultiplied);
                if (result.extra)
                    soft[port] = m_gfx.create_texture(result.extra.width, result.extra.height, result.extra.rgba.data(), false, result.extra.premultiplied);
                store_pixels += static_cast<size_t>(result.image.width) * result.image.height + static_cast<size_t>(result.extra.width) * result.extra.height;
                if (art)
                    keep_newest_art(m_store_art, m_store_art_blur, m_store_art_asked, m_store_art_drawn);
            }
            continue;
        }
        if (result.kind == ImageLoader::Kind::theme_art) {
            // A Store theme's picture: its card's (by its place in the list, while the
            // list is the one it was asked for), or the open page's own.
            if (!result.image)
                continue;
            const int i = result.app;
            const auto make = [&](Texture &sharp, Texture &soft) {
                m_gfx.destroy_texture(sharp);
                m_gfx.destroy_texture(soft);
                sharp = m_gfx.create_texture(result.image.width, result.image.height, result.image.rgba.data(), true, result.image.premultiplied);
                if (result.extra)
                    soft = m_gfx.create_texture(result.extra.width, result.extra.height, result.extra.rgba.data(), false, result.extra.premultiplied);
            };
            if (i >= 0 && i < static_cast<int>(m_theme_art_asked.size()) && m_theme_art_asked[i] == result.path) {
                make(m_theme_art[i], m_theme_art_blur[i]);
                keep_newest_art(m_theme_art, m_theme_art_blur, m_theme_art_asked, m_theme_art_drawn);
            }
            else if (i == -2 && result.path == m_theme_detail.art_path)
                make(m_theme_detail.art, m_theme_detail.blur);
            store_pixels += static_cast<size_t>(result.image.width) * result.image.height + static_cast<size_t>(result.extra.width) * result.extra.height;
            continue;
        }
        if (result.kind == ImageLoader::Kind::picture) {
            // A waiting install's icon: its scan and its row.
            const int gen = result.app / 1000 - 1, index = result.app % 1000;
            if (gen == m_library_gen && index >= 0 && index < static_cast<int>(m_pending_icons.size()) && result.image)
                m_pending_icons[index] = m_gfx.create_texture(result.image.width, result.image.height, result.image.rgba.data(), true);
            continue;
        }
        if (result.kind == ImageLoader::Kind::backdrop) {
            if (result.app != m_backdrop_wanted)
                continue;
            m_backdrop_app = result.app;
            m_gfx.destroy_texture(m_backdrop_old);
            m_backdrop_old = m_backdrop;
            m_backdrop = {};
            if (result.image)
                m_backdrop = m_gfx.create_texture(result.image.width, result.image.height, result.image.rgba.data());
            m_backdrop_mix = 0.f;
        } else if (result.kind == ImageLoader::Kind::livearea) {
            if (m_live_app >= 0 && m_live_app < app_count() && !m_live.loaded && result.path == m_apps[m_live_app].app_dir) {
                show_live(result.livearea);
                char line[200];
                std::snprintf(line, sizeof(line), "Home screen: the LiveArea of %s came %.0f ms after it opened (%.0f ms in the loader)",
                    m_apps[m_live_app].title_id.c_str(), (m_host.seconds() - m_live_asked_at) * 1000.0, result.seconds * 1000.f);
                m_host.log(line);
            }
            if (result.livearea.loaded)
                keep_live(result.path, std::move(result.livearea));
        }
    }
}

int Frontend::nearest_in_row(int page, int row, float x) const {
    int best = -1;
    float best_distance = 1e9f;
    const int count = static_cast<int>(icons().size());
    for (int i = page * per_page(grid()); i < std::min((page + 1) * per_page(grid()), count); i++) {
        const Slot slot = slot_of(i, count, grid());
        if (slot.row != row)
            continue;
        const float distance = std::fabs(slot.x - x);
        if (distance < best_distance) {
            best_distance = distance;
            best = i;
        }
    }
    return best;
}

void Frontend::focus_place(int place) {
    if (place >= 0 && place < static_cast<int>(icons().size()))
        m_focus = icons()[place];
}

void Frontend::open_app() {
    const AppInfo &app = m_apps[m_focus];
    if (app.folder) {
        if (!m_folder_open)
            open_folder(m_focus);
        return;
    }
    if (app.store_app) {
        // The Store's LiveArea: no firmware app (or pictures) behind it, so it is
        // drawn from the ports' own art (draw_store_live); Open starts the Store.
        free_live();
        m_live_app = m_focus;
        m_live.loaded = true;
        m_mode = Mode::opening;
        return;
    }
    // Without the firmware there is no Settings LiveArea: the app opens at once.
    if (app.settings_app && app.app_dir.empty()) {
        open_settings(-1);
        return;
    }
    free_live();
    m_live_app = m_focus;
    const auto ahead = std::find_if(m_live_ahead.begin(), m_live_ahead.end(), [&](const auto &kept) { return kept.first == app.app_dir; });
    if (ahead != m_live_ahead.end()) {
        show_live(ahead->second);
    } else {
        m_loader->request(m_live_app, ImageLoader::Kind::livearea, app.app_dir);
        m_live_asked_at = m_host.seconds();
    }
    m_mode = Mode::opening;
}

// What a frame showed, for the slow-frame log.
std::string Frontend::screen_now() const {
    if (m_setup.open)
        return "setup";
    if (m_shop.open || m_shop.t > 0.f) {
        static const char *const PAGES[] = { "Discover", "All ports", "Installed", "Themes" };
        if (m_shop_detail.history)
            return "Store, a port's version history";
        if (m_shop_detail.open)
            return "Store, a port's page";
        if (m_theme_detail.open)
            return "Store, a theme's page";
        if (m_shop.t < 1.f)
            return "Store opening or closing";
        if (std::fabs(m_shop.page_t - m_shop.page) > 0.001f)
            return std::string("Store, turning to ") + PAGES[std::clamp(m_shop.page, 0, 3)];
        return std::string("Store, ") + PAGES[std::clamp(m_shop.page, 0, 3)];
    }
    if (m_settings.open || m_settings.t > 0.f)
        return "Settings";
    if (m_patches.open || m_patches.t > 0.f)
        return "a game's Patches";
    if (m_mode != Mode::home)
        return "a LiveArea";
    if (m_tab_t > 0.001f && m_tab_t < 0.999f)
        return m_tab == 1 ? "tabs moving to the Library" : "tabs moving to the games";
    return m_tab == 1 ? "the Library" : "the games";
}

void Frontend::log_slow_frames(double now, double update, double draw, double present, uint32_t draws) {
    SlowFrames &s = m_slow;
    if (s.window_start < 0.0)
        s.window_start = now;
    const double total = update + draw + present;
    s.frames++;
    s.slow += total > 0.020;
    if (total > s.worst) {
        s.worst = total;
        s.update = update;
        s.draw = draw;
        s.present = present;
        s.draws = draws;
        s.where = screen_now();
    }
    if (now - s.window_start < 5.0)
        return;
    const int restarts = m_fonts.take_restarts();
    if (s.slow > 0 || restarts > 0) {
        char line[320];
        std::snprintf(line, sizeof(line),
            "Home screen: %d of %d frames over 20 ms in %.1f s; slowest %.1f ms (update %.1f, draw %.1f, present %.1f ms, %u draw calls) "
            "on %s; font atlas started over %d times",
            s.slow, s.frames, now - s.window_start, s.worst * 1000.0, s.update * 1000.0, s.draw * 1000.0, s.present * 1000.0, s.draws,
            s.where.c_str(), restarts);
        m_host.log(line);
    }
    s = {};
    s.window_start = now;
}

void Frontend::show_live(const LiveArea &area) {
    const auto upload = [this](const Image &image) {
        return image ? m_gfx.create_texture(image.width, image.height, image.rgba.data(), true) : Texture{};
    };
    m_live.background = upload(area.background);
    m_live.gate = upload(area.gate);
    if (area.loaded)
        m_live.gate_rect = area.gate_rect;
    for (const LiveAreaFrame &frame : area.frames) {
        LiveTextures::Frame out;
        out.background = upload(frame.background.picture);
        out.background_rect = frame.background.rect;
        out.image = upload(frame.image.picture);
        out.image_rect = frame.image.rect;
        out.lines = frame.lines;
        out.text_rect = frame.text_rect;
        out.text_color = frame.text_color;
        out.text_size = frame.text_size;
        out.line_height = frame.line_height;
        out.bold = frame.bold;
        out.text_align = frame.text_align;
        m_live.frames.push_back(std::move(out));
    }
    m_live.loaded = true;
}

// A LiveArea read: kept for its next opening. The Settings app's stays; of the
// others, the last few.
// LiveAreas are read in the home screen's language: those kept are read again.
void Frontend::live_language_changed() {
    if (m_loader)
        m_loader->set_language(m_lang.current());
    m_live_ahead.clear();
}

void Frontend::keep_live(const std::string &app_dir, LiveArea &&area) {
    std::erase_if(m_live_ahead, [&](const auto &kept) { return kept.first == app_dir; });
    m_live_ahead.emplace_back(app_dir, std::move(area));
    const auto settings_dir = [this](const std::string &dir) {
        return std::any_of(m_apps.begin(), m_apps.end(), [&](const AppInfo &a) { return a.settings_app && a.app_dir == dir; });
    };
    while (m_live_ahead.size() > 4) {
        const auto oldest = std::find_if(m_live_ahead.begin(), m_live_ahead.end(), [&](const auto &kept) { return !settings_dir(kept.first); });
        if (oldest == m_live_ahead.end())
            break;
        m_live_ahead.erase(oldest);
    }
}

// The gate: a game starts, the Settings app opens.
void Frontend::start_live_app() {
    if (m_apps[m_live_app].store_app) {
        open_shop();
        return;
    }
    if (m_apps[m_live_app].settings_app) {
        open_settings(-1);
        return;
    }
    if (ask_for_kernel() || ask_to_decrypt(m_apps[m_live_app].title_id, m_apps[m_live_app].title)
        || ask_for_files(m_apps[m_live_app].title_id))
        return;
    m_mode = Mode::launching;
    m_live_t = 1.f;
}

void Frontend::handle_home(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (m_moving.on && (pressed & (BUTTON_A | BUTTON_B | BUTTON_PLUS))) {
        stop_moving();
        return;
    }
    if (hold_icons(input))
        return;
    if (m_moving.on) {
        pressed = repeated = 0;
        if (tapped(input)) {
            tap_while_moving(input);
            return;
        }
    }
    if (pressed & BUTTON_PLUS) {
        ask_to_close();
        return;
    }
    if (m_folder_open && (pressed & BUTTON_B)) {
        close_folder();
        return;
    }
    if (m_folder_open && (pressed & BUTTON_Y)) {
        rename_folder(m_folder);
        return;
    }
    if (!m_folder_open && (pressed & (BUTTON_Y | BUTTON_R))) {
        m_tab = 1;
        return;
    }
    if (pressed & BUTTON_MINUS) {
        open_settings(-1);
        return;
    }
    if ((pressed & BUTTON_X) && !m_apps[m_focus].settings_app && !m_apps[m_focus].store_app) {
        const Slot slot = focus_slot();
        const float d = g_grid.size * 1.13f;
        open_app_menu(m_focus, Rect::centered(slot.x, slot.y + (slot.page - m_page_scroll) * SCREEN_H, d, d));
        return;
    }

    const int count = static_cast<int>(icons().size());
    const int place = place_of(m_focus);
    const Slot here = focus_slot();
    if (repeated & BUTTON_LEFT)
        focus_place(place - 1);
    if (repeated & BUTTON_RIGHT)
        focus_place(place + 1);
    if (repeated & (BUTTON_UP | BUTTON_DOWN)) {
        const bool up = repeated & BUTTON_UP;
        int page = here.page, row = here.row + (up ? -1 : 1);
        if (row < 0) {
            page--;
            row = ROWS - 1;
        } else if (row >= ROWS) {
            page++;
            row = 0;
        }
        if (page >= 0 && page < pages()) {
            int target = nearest_in_row(page, row, here.x);
            // The last page may stop short of the row below.
            if (target < 0 && !up)
                target = count - 1;
            if (target >= 0)
                focus_place(target);
        }
    }
    if (pressed & BUTTON_A) {
        open_app();
        return;
    }

    if (!m_folder_open && tapped(input) && tab_at(input.touch_x, input.touch_y) >= 0) {
        m_tab = tab_at(input.touch_x, input.touch_y);
        return;
    }
    // Touch: a tap opens a bubble; the pages follow a finger up and down and
    // settle on the nearest (a flick turns to the next); sideways is the Library.
    if (!input.touching && m_touch_was) {
        if (m_page_drag) {
            m_page_drag = false;
            m_page_fling.release();
            const float speed = m_page_fling.velocity() / SCREEN_H; // pages a second
            m_page_fling.stop();
            int page = static_cast<int>(std::lround(m_page_scroll));
            if (std::fabs(speed) > 0.8f)
                page = here.page + (speed > 0.f ? 1 : -1);
            page = std::clamp(page, 0, std::max(0, pages() - 1));
            if (page != here.page) {
                const int target = nearest_in_row(page, 0, SCREEN_W * 0.5f);
                focus_place(target >= 0 ? target : count - 1);
            }
        } else if (tapped(input)) {
            if (const int app = icon_at(input.touch_x, input.touch_y); app >= 0) {
                m_focus = app;
                open_app();
            } else if (m_folder_open) {
                close_folder(); // its corner, or anywhere beside its icons
            }
        }
    }
}

bool Frontend::has_settings_button() const {
    return m_live_app >= 0 && is_game(m_live_app);
}

// The game's settings sit where the Vita puts a LiveArea's buttons: above the
// gate, centred on it.
Rect Frontend::settings_button() const {
    const Rect &gate = m_live.gate_rect;
    return vita_rect({ gate.x + (gate.w - 70.f) * 0.5f, 39.f, 70.f, 70.f });
}

// The Settings app's LiveArea, bottom left (where the firmware's User's Guide was):
// problems with Vista go to its Discord.
Rect Frontend::help_card() const {
    const Rect panel = vita_rect(LIVEAREA_BACKGROUND_RECT);
    return { panel.x + 30.f, panel.y + panel.h - 30.f - 108.f, 420.f, 108.f };
}

void Frontend::open_issues() {
    // Its QR code, as Ko-fi's card shows Ko-fi's.
    m_support.open = true;
    m_support.asking = false;
    m_support.discord = true;
    m_support.stage_t = 1.f;
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::select);
}

// Ko-fi's card, bottom right: the help card's mirror.
Rect Frontend::support_card() const {
    const Rect panel = vita_rect(LIVEAREA_BACKGROUND_RECT);
    return { panel.x + panel.w - 30.f - 420.f, panel.y + panel.h - 30.f - 108.f, 420.f, 108.f };
}

#define VISTA_SIGNATURE "  \u2014 aks796"

void Frontend::open_support() {
    m_support.open = true;
    m_support.asking = false;
    m_support.discord = false;
    m_support.stage_t = 1.f;
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::select);
}

void Frontend::offer_lossless() {
    if (m_lossless == LosslessStep::told) {
        if (m_dialog.open)
            return;
        m_lossless = LosslessStep::done;
        if (!m_host.share_lossless()) {
            m_host.set_preference("lossless-notice", "failed"); // not at every start
            show_dialog("Lossless.dll could not be moved. Vista still uses it where it is.");
        }
        return;
    }
    if (m_setup.open || m_question.open || m_menu.open || m_dialog.open || m_working.active || m_settings.open || m_patches.open || m_shop.open
        || m_popover.open || m_icon_picker.open || m_support.open || m_mode != Mode::home)
        return; // later, when the screen is free
    m_lossless = LosslessStep::done;
    const LosslessFile file = m_host.lossless_file();
    const std::string notice = m_host.preference("lossless-notice");
    if (file == LosslessFile::own && notice != "failed") {
        m_lossless = LosslessStep::told; // it moves once the notice is closed
        show_dialog("Vista will now move Lossless.dll to SD card \u203A config/lsfg, the shared folder for homebrew that uses frame generation.");
    } else if (file == LosslessFile::both && notice != "kept") {
        m_host.set_preference("lossless-notice", "kept");
        m_menu.target.clear();
        m_menu.name.clear();
        ask("Delete the extra Lossless.dll?",
            "SD card \u203A config/lsfg, the shared folder for homebrew that uses frame generation, already has Lossless.dll. Delete the copy in switch/vista/lsfg?",
            "Delete", ACT_DELETE_LOSSLESS, true);
    } else
        return;
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::notice);
}

// Once, when the games played on Vista add up to five hours: whether it was
// worth it, on the home screen and never in a game. Asked or not, never again.
void Frontend::offer_support() {
    if (m_setup.open || m_question.open || m_menu.open || m_dialog.open || m_working.active || m_settings.open || m_patches.open || m_shop.open
        || m_popover.open || m_icon_picker.open || m_mode != Mode::home)
        return; // later, when the screen is free
    m_support.checked = true;
    if (!m_host.preference("support-asked").empty())
        return;
    int64_t played = 0;
    for (const auto &[title_id, seconds] : m_library.played)
        played += seconds;
    if (played < 5 * 3600)
        return;
    m_host.set_preference("support-asked", "1");
    m_support.open = true;
    m_support.asking = true;
    m_support.discord = false;
    m_support.stage_t = 1.f;
    m_support.hours = static_cast<int>(played / 3600);
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::notice);
}

void Frontend::handle_support(uint32_t pressed, const Input &input) {
    if (m_support.t < 0.5f)
        return;
    bool yes = (pressed & BUTTON_A) != 0;
    bool no = (pressed & BUTTON_B) != 0;
    if (tapped(input)) {
        yes = inside(m_support.yes_rect, input.touch_x, input.touch_y);
        no = !m_support.asking ? !yes : inside(m_support.no_rect, input.touch_x, input.touch_y);
    }
    const bool sound = m_host.sounds_enabled();
    if (m_support.asking && yes) {
        // Support: the way to Ko-fi, on a phone.
        m_support.asking = false;
        m_support.stage_t = 0.f;
        if (sound)
            m_mixer.play(Sound::select);
    } else if (yes || no) {
        m_support.open = false;
        if (sound)
            m_mixer.play(Sound::back);
    }
}

// The ask (a cup, the hours played, and that it is the only time, signed), or the QR
// code of the Ko-fi page with its address: the Switch has no browser to open it.
void Frontend::draw_support() {
    SupportAsk &sp = m_support;
    const float t = ease_out(sp.t), in = ease_out(sp.stage_t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.5f * t }, { 0, 0, 0, 0.5f * t });
    // In its maker's own words, signed; the card as tall as they are. The code's
    // card grows out of it.
    const float w = 760.f;
    const std::string text = m_lang("You've spent {} hours in Vista so far, and that honestly makes my day. Vista took a lot of work, and it will always be free. If it's been worth it to you, buying me a coffee on Ko-fi really helps me keep going. Supporters get a special role on the Discord too.",
        std::to_string(sp.hours));
    const std::vector<std::string> lines = wrap(text, 19.f, w - 120.f);
    const float ask_h = 210.f + lines.size() * 28.f + 12.f + 48.f + 84.f;
    // The QR code at its own size (a whole number of pixels a module, sharp).
    Texture &qr_texture = sp.discord ? sp.discord_qr : sp.qr;
    const std::string &qr_path = sp.discord ? m_options.discord_qr : m_options.support_qr;
    if (!sp.asking && !qr_texture && !qr_path.empty())
        if (const Image image = load_image(qr_path))
            qr_texture = m_gfx.create_texture(image.width, image.height, image.rgba.data(), false);
    const float qr = qr_texture ? static_cast<float>(qr_texture.width) : 216.f;
    const float h = sp.asking ? ask_h : lerp(ask_h, 296.f + qr, ease_out(sp.stage_t));
    const Rect card = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f - 6.f, w, h);
    m_gfx.set_transform({ lerp(0.94f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
    m_look.glass(card, 28.f, 1.f, 0.62f);
    const Accent &acc = accent();
    const float shift = (1.f - in) * 40.f;
    const Color soft{ 1, 1, 1, 0.8f * in };
    if (sp.asking) {
        // The cup with its heart, on the accent.
        const float bx = card.cx(), by = card.y + 78.f;
        m_gfx.rounded_rect(Rect::centered(bx, by + 4.f, 84.f, 84.f), 42.f, { 0, 0, 0, 0.28f }, 10.f);
        m_gfx.rounded_rect(Rect::centered(bx, by, 84.f, 84.f), 42.f, acc.light, acc.deep);
        m_gfx.rounded_rect(Rect::centered(bx, by - 18.f, 64.f, 28.f), 14.f, { 1, 1, 1, 0.28f }, { 1, 1, 1, 0.f });
        m_gfx.rounded_rect({ bx - 23.f, by - 15.f, 36.f, 33.f }, 8.f, WHITE);
        m_gfx.rounded_outline(Rect::centered(bx + 16.f, by, 18.f, 17.f), 8.5f, 4.f, WHITE);
        const Color red = Color::hex(0xff5e5b);
        m_gfx.rounded_rect(Rect::centered(bx - 9.5f, by - 1.f, 10.f, 10.f), 5.f, red);
        m_gfx.rounded_rect(Rect::centered(bx - 2.5f, by - 1.f, 10.f, 10.f), 5.f, red);
        m_gfx.segment(bx - 13.f, by + 1.5f, bx - 6.f, by + 9.5f, 4.6f, red);
        m_gfx.segment(bx + 1.f, by + 1.5f, bx - 6.f, by + 9.5f, 4.6f, red);
        float y = card.y + 168.f;
        m_fonts.draw("Thanks for playing!", card.cx(), y, 28.f, WHITE, Align::center, true, w - 80.f);
        y += 42.f;
        for (const std::string &line : lines) {
            m_fonts.draw(line, card.cx(), y + m_fonts.cap_height(19.f) * 0.5f, 19.f, { 1, 1, 1, 0.82f }, Align::center);
            y += 28.f;
        }
        m_fonts.draw(std::string(m_lang("I won't ask again, promise.")) + VISTA_SIGNATURE, card.cx(), y + 12.f, 16.f, { 1, 1, 1, 0.6f }, Align::center,
            false, w - 80.f);
    } else {
        // The QR code on white, the address and a word under it.
        const float pad = 18.f;
        const Rect white = Rect::centered(card.cx() + shift, card.y + 40.f + (qr + pad * 2.f) * 0.5f, qr + pad * 2.f, qr + pad * 2.f);
        m_gfx.rounded_rect(white, 22.f, WHITE.with_alpha(in));
        if (qr_texture)
            m_gfx.image(qr_texture, Rect::centered(white.cx(), white.cy(), qr, qr), 0.f, WHITE.with_alpha(in));
        float y = white.y + white.h + 44.f;
        m_fonts.draw("Scan it with your phone", card.cx() + shift, y, 24.f, WHITE.with_alpha(in), Align::center, true, w - 80.f);
        y += 30.f;
        m_fonts.draw(m_lang("Or go to {} on a computer.", std::string(sp.discord ? VISTA_DISCORD : VISTA_KOFI)), card.cx() + shift, y, 17.f, soft,
            Align::center, false, w - 80.f);
        y += 26.f;
        m_fonts.draw(sp.discord ? "Come say hi, and tell us how your games run." : "Thank you, it really means a lot.", card.cx() + shift, y, 16.f,
            acc.light.with_alpha(in), Align::center, false, w - 80.f);
    }
    // Its buttons: a coffee or no thanks on the ask, Done under the code.
    const float pill_h = 50.f, gap = 22.f, pill_y = card.y + card.h - 34.f - pill_h;
    if (sp.asking) {
        const float yes_w = m_fonts.measure("Buy me a coffee", 19.f, true) + 96.f, no_w = m_fonts.measure("No thanks", 19.f) + 96.f;
        const float x0 = card.cx() - (yes_w + gap + no_w) * 0.5f;
        sp.yes_rect = { x0, pill_y, yes_w, pill_h };
        sp.no_rect = { x0 + yes_w + gap, pill_y, no_w, pill_h };
        m_look.pill(sp.yes_rect, "Buy me a coffee", 'A', true, false, 1.f);
        m_look.pill(sp.no_rect, "No thanks", 'B', false, false, 1.f);
    } else {
        const float done_w = m_fonts.measure("Done", 19.f, true) + 96.f;
        sp.yes_rect = { card.cx() - done_w * 0.5f, pill_y, done_w, pill_h };
        sp.no_rect = {};
        m_look.pill(sp.yes_rect, "Done", 'A', true, false, in);
    }
    m_gfx.reset_transform();
}

void Frontend::draw_support_card(const Rect &card, float content, bool focused, const std::string &text) {
    draw_link_card(card, content, focused, "Support Vista", text, VISTA_KOFI, true);
}

// A pressable card with a sign on a disc of the accent (Ko-fi's cup, or the
// help card's "!"), a title, words wrapped under it and an address.
void Frontend::draw_link_card(const Rect &card, float content, bool focused, const std::string &title, const std::string &text,
    const char *address, bool cup, const Texture *icon) {
    m_gfx.rounded_rect(Rect::centered(card.cx(), card.cy() + 6.f, card.w - 6.f, card.h - 6.f), 18.f, { 0, 0, 0, 0.4f * content }, 18.f);
    m_gfx.rounded_rect(card, 18.f, Color::hex(0x24303f, 0.9f * content), Color::hex(0x121821, 0.92f * content));
    m_gfx.rounded_rect({ card.x + 6.f, card.y + 4.f, card.w - 12.f, card.h * 0.42f }, 14.f, { 1, 1, 1, 0.12f * content }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(card, 18.f, focused ? 2.f : 1.2f, focused ? accent().light.with_alpha(content) : Color{ 1, 1, 1, 0.3f * content });
    const float bx = card.x + 52.f, by = card.cy();
    const Color white = WHITE.with_alpha(content);
    if (icon && *icon) {
        // A service's own icon, round, in the disc's place.
        m_gfx.image(*icon, Rect::centered(bx, by, 56.f, 56.f), 28.f, white);
    } else {
        m_gfx.rounded_rect(Rect::centered(bx, by, 56.f, 56.f), 28.f, accent().color.with_alpha(content), accent().deep.with_alpha(content));
        m_gfx.rounded_rect(Rect::centered(bx, by - 12.f, 44.f, 18.f), 9.f, { 1, 1, 1, 0.25f * content }, { 1, 1, 1, 0.f });
    }
    if (!cup && !(icon && *icon))
        m_fonts.draw("!", bx, by + m_fonts.cap_height(32.f, true) * 0.5f, 32.f, white, Align::center, true);
    // The cup and its handle, and a heart on it.
    if (cup) {
    m_gfx.rounded_rect({ bx - 16.f, by - 10.f, 25.f, 23.f }, 6.f, white);
    m_gfx.rounded_outline(Rect::centered(bx + 11.f, by, 13.f, 12.f), 6.f, 3.f, white);
    const Color red = Color::hex(0xff5e5b, content);
    m_gfx.rounded_rect(Rect::centered(bx - 6.5f, by - 0.5f, 7.f, 7.f), 3.5f, red);
    m_gfx.rounded_rect(Rect::centered(bx - 1.5f, by - 0.5f, 7.f, 7.f), 3.5f, red);
    m_gfx.segment(bx - 9.f, by + 1.f, bx - 4.f, by + 6.5f, 3.2f, red);
    m_gfx.segment(bx + 1.f, by + 1.f, bx - 4.f, by + 6.5f, 3.2f, red);
    }
    const float text_x = card.x + 96.f, text_w = card.w - 112.f;
    const std::vector<std::string> lines = wrap(text, 16.f, text_w);
    const float body = static_cast<float>(lines.size()) * 22.f;
    float y = card.cy() - (28.f + body + 22.f) * 0.5f + 20.f;
    m_fonts.draw(title, text_x, y, 22.f, WHITE.with_alpha(content), Align::left, true, text_w);
    y += 26.f;
    for (const std::string &line : lines) {
        m_fonts.draw(line, text_x, y, 16.f, { 1, 1, 1, 0.72f * content }, Align::left, false, text_w);
        y += 22.f;
    }
    m_fonts.draw(address, text_x, y + 2.f, 15.f, accent().light.with_alpha(content), Align::left, false, text_w);
}

void Frontend::handle_live(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (pressed & BUTTON_B) {
        m_mode = Mode::closing;
        return;
    }
    if (has_settings_button()) {
        if (repeated & BUTTON_UP)
            m_live_focus = 1;
        if (repeated & BUTTON_DOWN)
            m_live_focus = 0;
        if (pressed & BUTTON_X) {
            open_settings(m_live_app);
            return;
        }
    }
    const bool settings_app = m_apps[m_live_app].settings_app;
    if (settings_app) {
        // The gate above, the help card bottom left, Ko-fi's bottom right.
        if (m_live_focus >= 2) {
            if (repeated & BUTTON_UP)
                m_live_focus = 0;
            else if (repeated & BUTTON_LEFT)
                m_live_focus = 2;
            else if (repeated & BUTTON_RIGHT)
                m_live_focus = 3;
        } else if (repeated & (BUTTON_DOWN | BUTTON_LEFT)) {
            m_live_focus = 2;
        } else if (repeated & BUTTON_RIGHT) {
            m_live_focus = 3;
        }
    }
    if (pressed & BUTTON_A) {
        if (m_live_focus == 1 && has_settings_button())
            open_settings(m_live_app);
        else if (m_live_focus == 2 && settings_app)
            open_issues();
        else if (m_live_focus == 3 && settings_app)
            open_support();
        else
            start_live_app();
        return;
    }
    if (tapped(input)) {
        const Rect gate = vita_rect(m_live.gate_rect);
        const float tx = input.touch_x, ty = input.touch_y;
        if (settings_app && inside(help_card(), tx, ty)) {
            m_live_focus = 2;
            open_issues();
        } else if (settings_app && inside(support_card(), tx, ty)) {
            m_live_focus = 3;
            open_support();
        } else if (inside(gate, tx, ty)) {
            m_live_focus = 0;
            start_live_app();
        } else if (has_settings_button() && inside(settings_button(), tx, ty)) {
            m_live_focus = 1;
            open_settings(m_live_app);
        } else if (tx < VITA_X + LIVEAREA_BACKGROUND_RECT.x * VITA) {
            m_mode = Mode::closing;
        }
    }
}

void Frontend::handle_dialog(uint32_t pressed, const Input &input) {
    if ((pressed & (BUTTON_A | BUTTON_B)) || tapped(input)) {
        if (!m_dialog.pending.empty()) {
            m_dialog.text = m_dialog.pending.front().text;
            m_dialog.link = m_dialog.pending.front().link;
            m_dialog.shown = m_dialog.pending.front().shown;
            m_dialog.title = m_dialog.pending.front().title;
            m_dialog.pending.erase(m_dialog.pending.begin());
            m_dialog.t = 0.f;
        } else {
            m_dialog.open = false;
        }
    }
}

// ---------------------------------------------------------------------------
// Settings. A game follows the global settings until it is given its own
// (Vita3K's per-game configuration): by changing any of its values, or with
// "Settings to use" at the top of its list.

void Frontend::open_settings(int app) {
    SettingsView view;
    view.app = app;
    const std::string title_id = app >= 0 ? m_apps[app].title_id : std::string();
    if (!m_host.load_settings(title_id, view.scope) || view.scope.pages.empty()) {
        show_dialog("Settings are not available.");
        return;
    }
    view.open = true;
    view.t = m_settings.t;
    m_settings = std::move(view);
}

void Frontend::close_settings() {
    if (m_settings.dirty) {
        m_host.save_settings(m_settings.scope);
        if (m_settings.app >= 0)
            m_apps[m_settings.app].own_settings = m_settings.scope.own;
        else
            apply_theme();
    }
    m_settings.dirty = false;
    m_settings.open = false;
    m_settings.picker.open = false;
    m_lang.load(m_options.lang_dirs, m_host.system_language()); // its Language may have changed
    live_language_changed();
}

// Level 0 lists the top-level pages (a game's list starts with "Settings to use"),
// level 1 one page's settings, level 2 a subpage opened from a page.
std::vector<int> Frontend::top_settings_pages() const {
    std::vector<int> top;
    for (size_t i = 0; i < m_settings.scope.pages.size(); i++)
        if (!m_settings.scope.pages[i].subpage)
            top.push_back(static_cast<int>(i));
    return top;
}

int Frontend::find_settings_page(const std::string &title) const {
    for (size_t i = 0; i < m_settings.scope.pages.size(); i++)
        if (m_settings.scope.pages[i].title == title)
            return static_cast<int>(i);
    return -1;
}

int Frontend::settings_rows() const {
    if (m_settings.level == 0)
        return static_cast<int>(top_settings_pages().size()) + (m_settings.app >= 0 ? 1 : 0);
    return static_cast<int>(shown_settings().size());
}

// A setting that is only off or on: a switch, flipped by A (no list). Some store
// "disabled" (Surface sync, Motion controls: "On" is false), so the switch shows the
// choice named On. Two choices of other names are a list, so their names show.
bool is_switch(const Setting &setting) {
    if (setting.choices.size() != 2)
        return false;
    const std::string &a = setting.choices[0].label, &b = setting.choices[1].label;
    return (a == "Off" && b == "On") || (a == "On" && b == "Off");
}

bool switch_on(const Setting &setting) {
    return setting.locked.empty() && setting.choices[std::clamp<size_t>(setting.value, 0, 1)].label == "On";
}

bool has_value(const Setting &setting, const std::string &value) {
    return setting.value >= 0 && setting.value < static_cast<int>(setting.choices.size()) && setting.choices[setting.value].value == value;
}

std::vector<int> Frontend::shown_settings() const {
    std::vector<int> shown;
    if (m_settings.page < 0 || m_settings.page >= static_cast<int>(m_settings.scope.pages.size()))
        return shown;
    const std::vector<Setting> &settings = m_settings.scope.pages[m_settings.page].settings;
    auto is_visible = [&](auto &&self, size_t index, int depth) -> bool {
        if (depth > 8)
            return false;
        const Setting &cur = settings[index];
        if (cur.shown_with.empty())
            return true;
        const auto with = std::find_if(settings.begin(), settings.end(), [&](const Setting &s) { return s.key == cur.shown_with; });
        if (with == settings.end())
            return true;
        if (!self(self, static_cast<size_t>(with - settings.begin()), depth + 1))
            return false;
        return cur.shown_with_value.empty() ? switch_on(*with) : has_value(*with, cur.shown_with_value);
    };
    for (size_t i = 0; i < settings.size(); i++) {
        if (is_visible(is_visible, i, 0))
            shown.push_back(static_cast<int>(i));
    }
    return shown;
}

const Setting *Frontend::focused_setting() const {
    const std::vector<int> shown = shown_settings();
    if (m_settings.level < 1 || m_settings.row < 0 || m_settings.row >= static_cast<int>(shown.size()))
        return nullptr;
    return &m_settings.scope.pages[m_settings.page].settings[shown[m_settings.row]];
}

int Frontend::focused_choices() const {
    const Setting *setting = focused_setting();
    return setting ? static_cast<int>(setting->choices.size()) : 0;
}

void Frontend::open_picker() {
    auto &picker = m_settings.picker;
    if (m_settings.level == 0) {
        if (m_settings.app >= 0 && m_settings.row == 0) {
            picker.open = true;
            picker.choice = m_settings.scope.own ? 1 : 0;
            picker.scroll = 0;
        } else {
            // A page opens in place of the list.
            const std::vector<int> top = top_settings_pages();
            const int idx = m_settings.row - (m_settings.app >= 0 ? 1 : 0);
            if (idx < 0 || idx >= static_cast<int>(top.size()))
                return;
            m_settings.page = top[idx];
            m_settings.saved_row = m_settings.row;
            m_settings.level = 1;
            m_settings.row = 0;
            m_settings.scroll = 0;
            if (on_update_page()) {
                // Software Update asks GitHub again (unless it has just answered).
                m_update_scroll = 0.f;
                m_host.check_update();
            }
        }
        return;
    }
    Setting *const focused = focused_setting();
    if (!focused)
        return;
    Setting &setting = *focused;
    if (!setting.subpage.empty()) {
        const int target = find_settings_page(setting.subpage);
        if (target >= 0) {
            m_settings.parent_page = m_settings.page;
            m_settings.parent_row = m_settings.row;
            m_settings.parent_scroll = m_settings.scroll;
            m_settings.page = target;
            m_settings.level = 2;
            m_settings.row = 0;
            m_settings.scroll = 0;
            m_settings_fling.stop();
        }
        return;
    }
    if (setting.action) {
        if (setting.key == "switch-setup") {
            close_settings();
            open_setup(true);
        } else if (setting.key == "switch-bring-over") {
            // Setup's list of what Vita3K-nx has, on its own.
            const BringOver nx = m_host.find_vita3k_nx();
            if (!nx.any())
                show_dialog("Vita3K-nx has nothing that Vista does not have already.");
            else
                open_bring_over(nx);
        } else if (setting.key == "switch-get-themes") {
            // The Store's Themes.
            close_settings();
            open_shop(3);
        } else if (setting.key == "switch-default-settings") {
            m_menu.target.clear();
            m_menu.name.clear();
            ask("Restore the default settings?",
                "Every setting goes back to how Vista comes. Your games and saved data, the language, the date and time, the theme and your online ID stay as they are.",
                "Restore", ACT_DEFAULT_SETTINGS, true);
        }
        return;
    }
    if (setting.text) {
        // Typed on the console's keyboard.
        std::string text = setting.choices.empty() ? std::string() : setting.choices[0].value;
        if (m_host.edit_text(setting.label, text, setting.max_length) && !text.empty()
            && (setting.choices.empty() || text != setting.choices[0].value)) {
            setting.choices = { { setting.secret ? secret_label(text) : text, text } };
            setting.value = 0;
            m_settings.dirty = true;
            m_chose = true;
        }
        return;
    }
    if (setting.choices.empty())
        return;
    picker.open = true;
    picker.choice = setting.value;
    picker.scroll = std::max(0.f, picker.choice * PANEL_ROW_H - (PANEL_BOTTOM - 8.f - PANEL_LIST_Y) * 0.5f);
}

void Frontend::reset_to_global() {
    const std::string title_id = m_apps[m_settings.app].title_id;
    m_host.reset_settings(title_id);
    m_apps[m_settings.app].own_settings = false;
    SettingsScope fresh;
    if (m_host.load_settings(title_id, fresh) && !fresh.pages.empty())
        m_settings.scope = std::move(fresh);
    m_settings.dirty = false;
}

void Frontend::choose(int choice) {
    auto &picker = m_settings.picker;
    picker.open = false;
    m_chose = true;
    if (m_settings.level == 0) {
        // "Settings to use": the global ones, or this game's own (from the global ones).
        if (choice == 0 && m_settings.scope.own)
            reset_to_global();
        else if (choice == 1 && !m_settings.scope.own) {
            m_settings.scope.own = true;
            m_settings.dirty = true;
        }
        return;
    }
    Setting *const focused = focused_setting();
    if (!focused)
        return;
    Setting &setting = *focused;
    if (choice == setting.value)
        return;
    setting.value = choice;
    m_settings.dirty = true;
    if (m_settings.app >= 0)
        m_settings.scope.own = true;
    if (setting.key == "switch-home-vita-theme")
        choose_vita_theme(setting.choices[choice].value);
    // The theme changes on the screen at once (it is saved when Settings closes).
    if (m_settings.app < 0 && setting.key.starts_with("switch-home-"))
        preview_theme(settings_theme());
}

void Frontend::handle_settings(uint32_t pressed, uint32_t repeated, const Input &input) {
    auto &picker = m_settings.picker;
    if (picker.open) {
        const int count = m_settings.level == 0 ? 2
                                                : focused_choices();
        if (repeated & BUTTON_UP)
            picker.choice = std::max(0, picker.choice - 1);
        if (repeated & BUTTON_DOWN)
            picker.choice = std::min(count - 1, picker.choice + 1);
        if (pressed & BUTTON_A)
            choose(picker.choice);
        else if ((pressed & BUTTON_X) && on_installed_theme()) {
            const SettingChoice &theme = focused_setting()->choices[picker.choice];
            m_menu.target = theme.value;
            m_menu.name = theme.label;
            ask(m_lang("Delete {}?", theme.label), "The theme's pictures and music are removed from the SD card.", "Delete", ACT_DELETE_THEME, true);
        } else if (pressed & BUTTON_B) {
            picker.open = false;
            if (on_wallpaper_row())
                preview_theme(settings_theme()); // back to the chosen one
        } else if (tapped(input)) {
            if (input.touch_x < PANEL_X || input.touch_y < PANEL_Y || input.touch_y > PANEL_BOTTOM) {
                picker.open = false;
                if (on_wallpaper_row())
                    preview_theme(settings_theme());
            } else {
                const int choice = static_cast<int>((input.touch_y - PANEL_LIST_Y + picker.scroll) / PANEL_ROW_H);
                if (choice >= 0 && choice < count)
                    choose(choice);
            }
        }
        return;
    }

    if (on_update_page()) {
        handle_update_page(pressed, repeated, input);
        return;
    }
    const int rows = settings_rows();
    if (repeated & BUTTON_UP)
        m_settings.row = std::max(0, m_settings.row - 1);
    if (repeated & BUTTON_DOWN)
        m_settings.row = std::min(rows - 1, m_settings.row + 1);
    // An off/on setting flips where it is; the others open their choices.
    const auto activate = [this] {
        if (const Setting *const setting = focused_setting()) {
            if (!setting->locked.empty()) {
                show_dialog(setting->locked);
                return;
            }
            if (setting->status)
                return;
            if (is_switch(*setting)) {
                choose(setting->value == 1 ? 0 : 1);
                if (m_host.sounds_enabled())
                    m_mixer.play(Sound::select, 0.8f);
                return;
            }
        }
        open_picker();
    };
    if (pressed & BUTTON_A) {
        activate();
    } else if (pressed & BUTTON_B) {
        if (m_settings.level == 2) {
            m_settings.level = 1;
            m_settings.page = m_settings.parent_page;
            m_settings.row = m_settings.parent_row;
            m_settings.scroll = m_settings.parent_scroll;
            m_settings_fling.stop();
        } else if (m_settings.level == 1) {
            m_settings.level = 0;
            m_settings.row = m_settings.saved_row;
            m_settings.scroll = 0;
            m_settings_fling.stop();
        } else {
            close_settings();
        }
    } else if (tapped(input) && input.touch_y >= LIST_Y && input.touch_y < LIST_BOTTOM
        && input.touch_x >= CARD_X && input.touch_x < CARD_X + CARD_W) {
        const int row = static_cast<int>((input.touch_y - LIST_Y + m_settings.scroll) / ROW_H);
        if (row >= 0 && row < rows) {
            m_settings.row = row;
            activate();
        }
    }
}

// ---------------------------------------------------------------------------
// Patches

void Frontend::receive_patches() {
    GamePatches patches;
    if (!m_host.take_patches(patches))
        return;
    m_game_patches = std::move(patches);
    if (m_patches.open) {
        const std::vector<GamePatch> *list = patches_of(m_apps[m_patches.app].title_id);
        m_patches.row = list ? std::clamp(m_patches.row, 0, static_cast<int>(list->size()) - 1) : 0;
    }
}

const std::vector<GamePatch> *Frontend::patches_of(const std::string &title_id) const {
    const auto it = m_game_patches.games.find(title_id);
    return it == m_game_patches.games.end() || it->second.empty() ? nullptr : &it->second;
}

void Frontend::open_patches(int app) {
    if (!patches_of(m_apps[app].title_id))
        return;
    m_patches.open = true;
    m_patches.app = app;
    m_patches.row = 0;
    m_patches.scroll = 0.f;
    m_patches_fling = {};
    m_host.scan_patches(); // what is on the card now
}

float Frontend::patches_max() const {
    const std::vector<GamePatch> *list = m_patches.app >= 0 ? patches_of(m_apps[m_patches.app].title_id) : nullptr;
    return std::max(0.f, (list ? static_cast<float>(list->size()) : 0.f) * ROW_H - (LIST_BOTTOM - LIST_Y));
}

// A on a patch: on or off (a download first for plugins and files); X: its update.
void Frontend::switch_patch(bool update) {
    const std::string title_id = m_apps[m_patches.app].title_id;
    const std::vector<GamePatch> *list = patches_of(title_id);
    if (!list || m_patches.row >= static_cast<int>(list->size()))
        return;
    const GamePatch &patch = (*list)[m_patches.row];
    if (!patch.on && !patch.needs_update.empty()) {
        show_dialog(m_lang("Needs the game's update {}.", patch.needs_update));
        return;
    }
    if (!patch.on && !patch.blocked.empty()) {
        show_dialog(m_lang("Remove {} first.", patch.blocked));
        return;
    }
    const bool on = update || !patch.on;
    if (!m_host.start_job(on ? Job::patch_on : Job::patch_off, title_id + "\n" + patch.id)) {
        show_dialog("That could not be done. The details are in vista.log.");
        return;
    }
    const bool download = patch.kind == "plugin" || patch.kind == "files";
    m_patches.job_name = patch.name;
    m_patches.job_on = on;
    m_working.active = true;
    m_working.action = ACT_PATCH;
    m_working.target = title_id + "\n" + patch.id;
    m_working.progress = -1.f;
    m_working.label = update ? m_lang("Updating {}", patch.name)
        : on                 ? (download ? m_lang("Installing {}", patch.name) : m_lang("Turning on {}", patch.name))
                             : (download ? m_lang("Removing {}", patch.name) : m_lang("Turning off {}", patch.name));
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::select, 0.8f);
}

void Frontend::handle_patches(uint32_t pressed, uint32_t repeated, const Input &input) {
    const std::vector<GamePatch> *list = patches_of(m_apps[m_patches.app].title_id);
    const int rows = list ? static_cast<int>(list->size()) : 0;
    if (pressed & BUTTON_B) {
        m_patches.open = false;
        return;
    }
    if (rows == 0)
        return;
    if (repeated & BUTTON_UP)
        m_patches.row = std::max(0, m_patches.row - 1);
    if (repeated & BUTTON_DOWN)
        m_patches.row = std::min(rows - 1, m_patches.row + 1);
    const GamePatch &patch = (*list)[std::clamp(m_patches.row, 0, rows - 1)];
    if (pressed & BUTTON_A) {
        switch_patch(false);
    } else if ((pressed & BUTTON_X) && patch.update) {
        switch_patch(true);
    } else if (pressed & BUTTON_Y) {
        // What it does (who made it is on its row), and its page as a QR code
        const std::string text = patch.summary.empty() ? patch.author : patch.summary;
        const bool page = !patch.source.empty() && patch.source.find('.') != std::string::npos;
        show_dialog(text, page ? "https://" + patch.source : std::string(), page ? patch.source : std::string(), patch.name);
    } else if (tapped(input) && input.touch_y >= LIST_Y && input.touch_y < LIST_BOTTOM && input.touch_x >= CARD_X && input.touch_x < CARD_X + CARD_W) {
        const int row = static_cast<int>((input.touch_y - LIST_Y + m_patches.scroll) / ROW_H);
        if (row >= 0 && row < rows) {
            m_patches.row = row;
            switch_patch(false);
        }
    }
    // The focused row stays in view
    const float top = m_patches.row * ROW_H, view = LIST_BOTTOM - LIST_Y;
    if (!m_patches_fling.busy()) {
        if (top < m_patches.scroll)
            m_patches.scroll = top;
        else if (top + ROW_H > m_patches.scroll + view)
            m_patches.scroll = top + ROW_H - view;
    }
}

void Frontend::draw_patches() {
    // As a game's Settings: over its blurred picture, a glass card of rows.
    const float t = ease_out(m_patches.t);
    if (m_patches.app < 0 || m_patches.app >= static_cast<int>(m_apps.size()))
        return;
    draw_background(t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.15f * t }, { 0, 0, 0, 0.3f * t });
    m_gfx.set_transform({ lerp(0.97f, 1.f, t), SCREEN_W * 0.5f, SCREEN_H * 0.5f, 0, 0, t });
    const AppInfo &app = m_apps[m_patches.app];
    draw_bubble(m_icons[m_patches.app], CARD_X + 30.f, 92.f, 58.f, 0.f, 1.f);
    m_fonts.draw(app.title, CARD_X + 76.f, 80.f, 17.f, TEXT_DIM, Align::left, false, CARD_W - 120.f);
    m_fonts.draw("Patches", CARD_X + 76.f, 112.f, 28.f, WHITE, Align::left, true, CARD_W - 120.f);

    static const std::vector<GamePatch> none;
    const std::vector<GamePatch> *found = patches_of(app.title_id);
    const std::vector<GamePatch> &list = found ? *found : none;
    const int rows = static_cast<int>(list.size());
    const float card_bottom = std::min(CARD_BOTTOM, LIST_Y + std::max(1, rows) * ROW_H + 8.f);
    draw_glass({ CARD_X, CARD_Y, CARD_W, card_bottom - CARD_Y }, 20.f, 1.f);
    const Rect view{ CARD_X, LIST_Y, CARD_W, LIST_BOTTOM - LIST_Y };
    m_gfx.set_clip(&view);
    for (int i = 0; i < rows; i++) {
        const GamePatch &patch = list[i];
        const float y = LIST_Y + i * ROW_H - m_patches.scroll;
        if (y + ROW_H < view.y || y > view.y + view.h)
            continue;
        const float mid = y + ROW_H * 0.5f;
        const bool selected = i == m_patches.row;
        const bool locked = !patch.on && !(patch.blocked.empty() && patch.needs_update.empty());
        if (selected)
            draw_row_highlight({ CARD_X + 10.f, y + 3.f, CARD_W - 20.f, ROW_H - 6.f }, 1.f);
        else if (i > 0)
            m_gfx.rect({ CARD_X + 28.f, y, CARD_W - 56.f, 1.f }, SEPARATOR, SEPARATOR);
        // Its name, and who made it under it
        std::string by = patch.author;
        if (!patch.version.empty())
            by += (by.empty() ? "" : "  ") + std::string("v") + patch.version;
        const Color ink = locked ? Color{ 1, 1, 1, 0.35f } : selected ? WHITE : Color{ 1, 1, 1, 0.88f };
        m_fonts.draw(patch.name, CARD_X + 44.f, by.empty() ? mid + m_fonts.cap_height(21.f) * 0.5f : mid - 3.f, 21.f, ink, Align::left, false,
            CARD_W * 0.55f);
        if (!by.empty())
            m_fonts.draw(by, CARD_X + 44.f, mid + 19.f, 15.f, locked ? Color{ 1, 1, 1, 0.3f } : TEXT_DIM, Align::left, false, CARD_W * 0.55f);
        // On or off: a switch, lit with the accent when on
        const float right = CARD_X + CARD_W - 36.f;
        const Rect track{ right - 54.f, mid - 15.f, 54.f, 30.f };
        const float there = locked ? 0.4f : 1.f;
        m_gfx.rounded_rect(track, 15.f, patch.on ? accent().color : Color{ 1, 1, 1, 0.2f * there },
            patch.on ? accent().deep : Color{ 1, 1, 1, 0.14f * there });
        const Rect knob = Rect::centered(patch.on ? track.x + track.w - 15.f : track.x + 15.f, track.cy(), 24.f, 24.f);
        m_gfx.rounded_rect({ knob.x, knob.y + 2.f, knob.w, knob.h }, 12.f, { 0, 0, 0, 0.3f * there }, 4.f);
        m_gfx.rounded_rect(knob, 12.f, WHITE.with_alpha(there), Color{ 0.88f, 0.9f, 0.94f, there });
        const char *tag = patch.update ? "Update available" : patch.recommended ? "Recommended" : nullptr;
        if (tag)
            m_fonts.draw(tag, track.x - 18.f, mid + m_fonts.cap_height(17.f) * 0.5f, 17.f, accent().light, Align::right, false, CARD_W * 0.3f);
    }
    m_gfx.set_clip(nullptr);
    const float content = rows * ROW_H;
    if (content > view.h) {
        const float bar_h = std::max(40.f, view.h * view.h / content);
        const float bar_y = view.y + (view.h - bar_h) * clamp01(m_patches.scroll / (content - view.h));
        m_gfx.rounded_rect({ CARD_X + CARD_W - 12.f, bar_y, 4.f, bar_h }, 2.f, { 1, 1, 1, 0.22f });
    }
    m_gfx.reset_transform();
}

// ---------------------------------------------------------------------------
// Theme

void Frontend::request_wallpaper() {
    if (m_look.theme().wallpaper == "game")
        return;
    m_wall_want = home_wallpaper();
    m_loader->request(-1, ImageLoader::Kind::wallpaper, m_wall_want);
}

const std::string &Frontend::home_wallpaper() const {
    const Theme &theme = m_look.theme();
    if (!theme.vita_look())
        return theme.wallpaper;
    // As many pictures as the theme has, then from its first again.
    const long page = std::max(0L, std::lround(home_scroll()));
    return theme.page_wallpapers[static_cast<size_t>(page) % theme.page_wallpapers.size()];
}

#include "fe_home.inc"

void Frontend::warm_theme_pages() {
    if (!m_look.theme().vita_look())
        return;
    for (const std::string &picture : m_look.theme().page_wallpapers)
        if (picture != m_wall_want)
            m_loader->request(-1, ImageLoader::Kind::warm, picture);
}

Color Frontend::home_ink() const {
    const Theme &theme = m_look.theme();
    if (!theme.vita_look() || theme.page_text_colors.empty())
        return WHITE;
    const auto at = [&theme](int page) {
        const int rgb = theme.page_text_colors[static_cast<size_t>(page) % theme.page_text_colors.size()];
        return rgb < 0 ? WHITE : Color::hex(static_cast<uint32_t>(rgb));
    };
    // Between two pages, between their colours.
    const float scroll = std::max(0.f, home_scroll());
    const int lo = static_cast<int>(std::floor(scroll));
    const float f = scroll - static_cast<float>(lo);
    const Color a = at(lo), b = at(lo + 1);
    return { lerp(a.r, b.r, f), lerp(a.g, b.g, f), lerp(a.b, b.b, f), 1.f };
}

void Frontend::load_settings_icon() {
    const std::string &themed = m_look.theme().vita_look() ? m_look.theme().settings_icon : std::string();
    for (size_t i = 0; i < m_apps.size() && i < m_icons.size(); i++) {
        if (!m_apps[i].settings_app)
            continue;
        Image icon = themed.empty() ? Image{} : load_image(themed);
        if (!icon && !themed.empty())
            m_host.log("Home screen: the theme's Settings icon could not be read: " + themed + ": " + image_error());
        const bool own = !icon;
        const std::string path = m_apps[i].app_dir.empty() ? std::string() : m_apps[i].app_dir + "/sce_sys/icon0.png";
        if (own && !path.empty())
            icon = load_image(path);
        m_gfx.destroy_texture(m_icons[i]);
        m_icons[i] = {};
        // The firmware's toolbox is lifted out for the square tile; a theme's icon is
        // its own picture, and the tile shows the square inside its circle.
        m_gfx.destroy_texture(m_settings_glyph);
        m_settings_glyph = {};
        if (icon && own)
            make_settings_glyph(icon);
        if (icon)
            m_icons[i] = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
        else if (!path.empty())
            m_host.log("Home screen: no icon for " + m_apps[i].title_id + " (" + m_apps[i].title + "): " + path + ": " + image_error());
    }
}

// After the settings change: the accent at once, a new wallpaper when it is made.
void Frontend::apply_theme() {
    preview_theme(m_host.theme());
}

Theme Frontend::settings_theme(int wallpaper_choice) const {
    Theme theme = m_look.theme();
    for (const SettingsPage &page : m_settings.scope.pages)
        for (const Setting &setting : page.settings) {
            if (setting.choices.empty())
                continue;
            const int chosen = std::clamp(setting.value, 0, static_cast<int>(setting.choices.size()) - 1);
            const std::string &value = setting.choices[chosen].value;
            if (setting.key == "switch-home-wallpaper") {
                const int shown = wallpaper_choice >= 0 && wallpaper_choice < static_cast<int>(setting.choices.size()) ? wallpaper_choice : chosen;
                theme.wallpaper = setting.choices[shown].value;
            } else if (setting.key == "switch-home-accent") {
                theme.accent = value;
            } else if (setting.key == "switch-home-bubbles") {
                theme.moving_bubbles = value == "true";
            } else if (setting.key == "switch-home-music") {
                // On, off, Vista's own music ("vista") or one song (a theme's or the player's).
                theme.music = value != "false";
                theme.music_file = value == "true" || value == "false" ? std::string() : value;
            } else if (setting.key == "switch-home-icons") {
                theme.square_icons = value == "squares";
            } else if (setting.key == "switch-home-icon-size") {
                theme.icon_size = value == "small" ? 0 : value == "large" ? 2 : 1;
            } else if (setting.key == "switch-home-icon-style") {
                theme.flat_icons = value == "flat";
            }
        }
    if (theme.wallpaper != m_look.theme().wallpaper)
        m_host.vita_theme_look(theme); // a Vita theme's pages, colours and icon, or none
    return theme;
}

// The Vita theme row's value is "<its first picture>\n<its music>" (either can be
// empty), and "" for none: the Wallpaper and Music rows take them, so the theme
// shows at once and is saved as they are. None puts back what a theme had taken.
void Frontend::choose_vita_theme(const std::string &value) {
    const size_t split = value.find('\n');
    const std::string picture = value.substr(0, split), song = split == std::string::npos ? std::string() : value.substr(split + 1);
    const auto from_a_theme = [](const std::string &path) {
        return path.find("/ux0/theme/") != std::string::npos || path.find("/ux0/customtheme/") != std::string::npos;
    };
    // The accent nearest the theme's colours too (the player can change it after).
    Theme look;
    look.wallpaper = picture;
    if (!picture.empty())
        m_host.vita_theme_look(look);
    for (SettingsPage &page : m_settings.scope.pages)
        for (Setting &setting : page.settings) {
            if (setting.key == "switch-home-accent" && !look.vita_accent.empty()) {
                for (size_t i = 0; i < setting.choices.size(); i++)
                    if (setting.choices[i].value == look.vita_accent)
                        setting.value = static_cast<int>(i);
                continue;
            }
            const bool wallpaper = setting.key == "switch-home-wallpaper", music = setting.key == "switch-home-music";
            if ((!wallpaper && !music) || setting.choices.empty())
                continue;
            const std::string &now = setting.choices[std::clamp(setting.value, 0, static_cast<int>(setting.choices.size()) - 1)].value;
            std::string want = wallpaper ? picture : song;
            if (value.empty())
                want = !from_a_theme(now) ? now : wallpaper ? "aero" : "true";
            else if (want.empty())
                continue; // the theme has none: what is there stays
            for (size_t i = 0; i < setting.choices.size(); i++)
                if (setting.choices[i].value == want)
                    setting.value = static_cast<int>(i);
        }
}

bool Frontend::on_installed_theme() const {
    const Setting *const setting = focused_setting();
    if (!m_settings.open || !m_settings.picker.open || m_settings.app >= 0 || !setting)
        return false;
    return setting->key == "switch-home-vita-theme" && m_settings.picker.choice >= 0
        && m_settings.picker.choice < static_cast<int>(setting->choices.size()) && !setting->choices[m_settings.picker.choice].value.empty();
}

void Frontend::drop_deleted_theme(const std::string &value) {
    const auto gone = [](const std::string &path) {
        if (path.find("/ux0/theme/") == std::string::npos && path.find("/ux0/customtheme/") == std::string::npos)
            return false;
        if (FILE *f = std::fopen(path.c_str(), "rb")) {
            std::fclose(f);
            return false;
        }
        return true;
    };
    for (SettingsPage &page : m_settings.scope.pages)
        for (Setting &setting : page.settings) {
            const bool theme_row = setting.key == "switch-home-vita-theme", wallpaper = setting.key == "switch-home-wallpaper",
                       music = setting.key == "switch-home-music";
            if ((!theme_row && !wallpaper && !music) || setting.choices.empty())
                continue;
            const std::string chosen = setting.choices[std::clamp(setting.value, 0, static_cast<int>(setting.choices.size()) - 1)].value;
            std::erase_if(setting.choices, [&](const SettingChoice &c) { return theme_row ? c.value == value : gone(c.value); });
            std::string want = chosen;
            if (std::none_of(setting.choices.begin(), setting.choices.end(), [&](const SettingChoice &c) { return c.value == chosen; })) {
                want = theme_row ? std::string() : wallpaper ? std::string("aero") : std::string("true");
                m_settings.dirty = true;
            }
            setting.value = 0;
            for (size_t i = 0; i < setting.choices.size(); i++)
                if (setting.choices[i].value == want)
                    setting.value = static_cast<int>(i);
        }
    auto &picker = m_settings.picker;
    if (picker.open)
        picker.choice = std::clamp(picker.choice, 0, std::max(0, focused_choices() - 1));
    preview_theme(settings_theme());
}

bool Frontend::on_wallpaper_row() const {
    const Setting *const setting = focused_setting();
    return m_settings.open && m_settings.app < 0 && setting && setting->key == "switch-home-wallpaper";
}

// The home screen's songs: the one chosen (a Vita theme's music or one of the
// player's), else the player's own (music/home), else none, and the home screen's
// own music plays; "vista" is that music even with songs in music/home.
void Frontend::set_home_songs(const std::string &theme_song) {
    std::vector<std::string> files = theme_song == "vista" ? std::vector<std::string>{}
        : theme_song.empty()                               ? m_host.music_files(0)
                                                           : std::vector<std::string>{ theme_song };
    m_mixer.set_playlist(0, files.empty() ? nullptr : std::make_unique<Playlist>(std::move(files), [this](const std::string &path) { return m_host.open_music(path); }));
}

void Frontend::preview_theme(const Theme &theme) {
    if (theme.music_file != m_look.theme().music_file)
        set_home_songs(theme.music_file);
    m_mixer.set_music(theme.music && m_mode != Mode::launching);
    if (theme.square_icons != m_look.theme().square_icons || theme.icon_size != m_look.theme().icon_size) {
        set_grid(theme.square_icons, theme.icon_size);
        m_page_scroll = static_cast<float>(focus_slot().page);
        if (m_folder_open)
            m_other_scroll = static_cast<float>(slot_of(place_in(m_home, m_folder), static_cast<int>(m_home.size()), g_grid).page);
        for (Spot &spot : m_spots)
            spot.placed = false;
    }
    const bool new_wallpaper = theme.wallpaper != m_look.theme().wallpaper;
    const auto settings_icon = [](const Theme &t) { return t.vita_look() ? t.settings_icon : std::string(); };
    const bool new_icon = settings_icon(theme) != settings_icon(m_look.theme());
    m_look.set_theme(theme);
    if (new_icon)
        load_settings_icon();
    if (new_wallpaper) {
        if (theme.wallpaper == "game") {
            m_backdrop_app = -1;
            m_backdrop_wanted = -1;
        }
        request_wallpaper();
        warm_theme_pages();
    }
}

// ---------------------------------------------------------------------------
// The Library

std::string Frontend::size_text(uint64_t bytes) const {
    char text[32];
    const double gb = static_cast<double>(bytes) / (1024.0 * 1024.0 * 1024.0);
    if (gb >= 1.0)
        std::snprintf(text, sizeof(text), "%.1f GB", gb);
    else
        std::snprintf(text, sizeof(text), "%.0f MB", std::max(1.0, static_cast<double>(bytes) / (1024.0 * 1024.0)));
    return text;
}

int Frontend::app_index(const std::string &title_id) const {
    for (int i = 0; i < app_count(); i++)
        if (!m_apps[i].settings_app && !m_apps[i].store_app && m_apps[i].title_id == title_id)
            return i;
    return -1;
}

void Frontend::receive_library() {
    Library library;
    if (!m_host.take_library(library))
        return;
    // A new list of waiting files: their icons start again.
    const bool same_pending = m_library_known && library.pending.size() == m_library.pending.size()
        && std::equal(library.pending.begin(), library.pending.end(), m_library.pending.begin(),
            [](const LibraryItem &a, const LibraryItem &b) { return a.path == b.path && a.icon == b.icon; });
    m_library = std::move(library);
    m_library_known = true;
    offer_downloads();
    if (!same_pending) {
        m_library_gen++;
        for (Texture &icon : m_pending_icons)
            m_gfx.destroy_texture(icon);
        m_pending_icons.assign(m_library.pending.size(), Texture{});
        for (size_t i = 0; i < m_library.pending.size() && i < 999; i++) {
            const LibraryItem &item = m_library.pending[i];
            const int app = item.title_id.empty() ? -1 : app_index(item.title_id);
            if (app >= 0 && m_icons[app])
                continue; // an update or add-on: its game's icon
            if (!item.icon.empty())
                m_loader->request((m_library_gen + 1) * 1000 + static_cast<int>(i), ImageLoader::Kind::picture, item.icon);
        }
    }
    rebuild_rows();
}

// Something the emulator wants from the internet is offered once, on its own
// (later it waits in the Library).
void Frontend::offer_downloads() {
    if (m_setup.open || m_question.open || m_menu.open || m_dialog.open || m_working.active || m_settings.open || m_patches.open || m_mode != Mode::home)
        return;
    std::string seen = m_host.preference("offers-seen");
    for (const LibraryItem &item : m_library.pending) {
        if (!item.download || seen.find(item.path + ";") != std::string::npos)
            continue;
        seen += item.path + ";";
        m_host.set_preference("offers-seen", seen);
        m_menu.target = item.path;
        m_menu.name = item.title;
        // English writes the thing in lower case mid-sentence; other languages keep their own case.
        const std::string what(m_lang(item.title));
        const bool english = Language::code(m_lang.current()) == nullptr;
        ask(m_lang("Download the {}?", english ? lowercase(what) : what),
            m_lang("Homebrew made with vitaGL needs Sony's shader compiler. It comes from the PIB Configuration Tool's release on "
                   "GitHub ({}). You can also get it later from the Library.",
                size_text(item.size)),
            "Download", ACT_INSTALL, false);
        return;
    }
}

void Frontend::rebuild_rows() {
    // Keep the focus on the same thing where it can.
    LibraryRow focused{ LibraryRow::pending_header, -1 };
    if (m_library_focus >= 0 && m_library_focus < static_cast<int>(m_rows.size()))
        focused = m_rows[m_library_focus];
    std::string focused_id = focused.kind == LibraryRow::installed && focused.index >= 0 && focused.index < app_count()
        ? m_apps[focused.index].title_id
        : std::string();

    m_rows.clear();
    m_rows.push_back({ LibraryRow::pending_header, -1 });
    if (m_library.pending.empty())
        m_rows.push_back({ LibraryRow::pending_empty, -1 });
    for (size_t i = 0; i < m_library.pending.size(); i++)
        m_rows.push_back({ LibraryRow::pending, static_cast<int>(i) });
    m_rows.push_back({ LibraryRow::installed_header, -1 });
    std::vector<int> installed;
    for (int i = 0; i < app_count(); i++)
        if (is_game(i))
            installed.push_back(i);
    std::stable_sort(installed.begin(), installed.end(), [this](int a, int b) { return lowercase(m_apps[a].title) < lowercase(m_apps[b].title); });
    // By name, or the biggest, most played, last played or
    // newest first; any not known go last, by name.
    const auto value_of = [this](int app) -> int64_t {
        const std::string &id = m_apps[app].title_id;
        const auto find = [&](const std::map<std::string, int64_t> &m) {
            const auto it = m.find(id);
            return it == m.end() ? int64_t{ -1 } : it->second;
        };
        switch (m_library_sort) {
        case LIBRARY_BY_SIZE: {
            const auto it = m_library.sizes.find(id);
            return it == m_library.sizes.end() ? -1 : static_cast<int64_t>(it->second);
        }
        case LIBRARY_BY_PLAYED: return find(m_library.played);
        case LIBRARY_BY_RECENT: return find(m_library.last_played);
        case LIBRARY_BY_ADDED: return find(m_library.added);
        default: return 0;
        }
    };
    if (m_library_sort != LIBRARY_BY_NAME)
        std::stable_sort(installed.begin(), installed.end(), [&](int a, int b) { return value_of(a) > value_of(b); });
    for (int app : installed)
        m_rows.push_back({ LibraryRow::installed, app });

    m_row_y.clear();
    float y = 0.f;
    for (int i = 0; i < static_cast<int>(m_rows.size()); i++) {
        m_row_y.push_back(y);
        y += library_row_h(i);
    }
    m_rows_h = y;

    const bool keep_explorer_focus = m_library_focus == -2 && m_host.explorer_available();
    m_library_focus = keep_explorer_focus ? -2 : -1;
    if (!keep_explorer_focus) {
        for (int i = 0; i < static_cast<int>(m_rows.size()); i++) {
            const LibraryRow &row = m_rows[i];
            const bool same = (row.kind == LibraryRow::installed && !focused_id.empty() && m_apps[row.index].title_id == focused_id)
                || (row.kind == LibraryRow::pending && focused.kind == LibraryRow::pending && row.index == focused.index);
            if (same)
                m_library_focus = i;
        }
        if (m_library_focus < 0)
            for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
                if (m_rows[i].kind == LibraryRow::pending || m_rows[i].kind == LibraryRow::installed) {
                    m_library_focus = i;
                    break;
                }
        if (m_library_focus < 0 && m_host.explorer_available())
            m_library_focus = -2;
    }
}

float Frontend::library_row_h(int row) const {
    switch (m_rows[row].kind) {
    case LibraryRow::pending_header:
    case LibraryRow::installed_header:
        return LIBRARY_HEADER_H;
    case LibraryRow::pending_empty:
        return LIBRARY_EMPTY_H;
    default:
        return LIBRARY_ROW_H;
    }
}

Rect Frontend::library_row_rect(int row) const {
    return { LIBRARY.x + 14.f, LIBRARY_LIST_Y + library_row_y(row) - m_library_scroll, LIBRARY.w - 28.f, library_row_h(row) };
}

// Where the order's list opens: the panel's top right, the same wherever the list is
// scrolled (its label scrolls with the list, and the list followed it up the screen).
Rect Frontend::library_sort_anchor() {
    const float w = m_fonts.measure(LIBRARY_SORT_LABELS[m_library_sort], 15.f) + 62.f;
    return { LIBRARY.x + LIBRARY.w - 30.f - w, LIBRARY.y + 52.f, w, 30.f };
}

Rect Frontend::library_sort_rect() {
    for (int i = 0; i < static_cast<int>(m_rows.size()); i++)
        if (m_rows[i].kind == LibraryRow::installed_header) {
            const Rect r = library_row_rect(i);
            const float w = m_fonts.measure(LIBRARY_SORT_LABELS[m_library_sort], 15.f) + 62.f;
            return { r.x + r.w - 16.f - w, r.y + 9.f, w, 30.f };
        }
    return {};
}

void Frontend::focus_library_row(int row) {
    if (row >= 0 && row < static_cast<int>(m_rows.size())
        && (m_rows[row].kind == LibraryRow::pending || m_rows[row].kind == LibraryRow::installed))
        m_library_focus = row;
}

void Frontend::handle_library(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (pressed & BUTTON_PLUS) {
        ask_to_close();
        return;
    }
    if (pressed & (BUTTON_B | BUTTON_L)) {
        m_tab = 0;
        return;
    }
    if (pressed & BUTTON_MINUS) {
        open_settings(-1);
        return;
    }
    if ((pressed & BUTTON_Y) && waiting_files() > 0) {
        // (Y also opens the Library: pressed twice, it would install at once)
        uint64_t bytes = 0;
        for (const LibraryItem &item : m_library.pending)
            bytes += item.download ? 0 : item.size;
        m_menu.target.clear();
        m_menu.name.clear();
        ask("Install everything", std::to_string(waiting_files()) + "  ·  " + size_text(bytes), "Install", ACT_INSTALL_ALL, false);
        return;
    }
    const int count = static_cast<int>(m_rows.size());
    if (repeated & (BUTTON_UP | BUTTON_DOWN)) {
        const int step = (repeated & BUTTON_UP) ? -1 : 1;
        if (m_library_focus == -2) {
            if (step > 0) {
                for (int i = 0; i < count; i++)
                    if (m_rows[i].kind == LibraryRow::pending || m_rows[i].kind == LibraryRow::installed) {
                        m_library_focus = i;
                        break;
                    }
            }
        } else {
            bool moved = false;
            for (int i = m_library_focus + step; i >= 0 && i < count; i += step)
                if (m_rows[i].kind == LibraryRow::pending || m_rows[i].kind == LibraryRow::installed) {
                    m_library_focus = i;
                    moved = true;
                    break;
                }
            if (!moved && step < 0 && m_host.explorer_available())
                m_library_focus = -2;
        }
    }
    const auto open_row_menu = [this](int row) {
        const LibraryRow &r = m_rows[row];
        const Rect rect = library_row_rect(row);
        if (r.kind == LibraryRow::pending)
            open_pending_menu(r.index, rect);
        else if (r.kind == LibraryRow::installed)
            open_app_menu(r.index, rect);
    };
    if (pressed & BUTTON_X) {
        // How the installed games are ordered: a small list under its label.
        std::vector<std::string> items(LIBRARY_SORT_NAMES, LIBRARY_SORT_NAMES + LIBRARY_SORTS);
        open_popover(1, "Sort by", items, m_library_sort, library_sort_anchor());
        return;
    }
    if (pressed & BUTTON_A) {
        if (m_library_focus == -2 && m_host.explorer_available()) {
            open_explorer();
            return;
        }
        if (m_library_focus >= 0) {
            open_row_menu(m_library_focus);
            return;
        }
    }
    if (tapped(input)) {
        if (tab_at(input.touch_x, input.touch_y) >= 0) {
            m_tab = tab_at(input.touch_x, input.touch_y);
            return;
        }
        if (m_host.explorer_available() && inside(library_explorer_rect(), input.touch_x, input.touch_y)) {
            m_library_focus = -2;
            open_explorer();
            return;
        }
        if (inside(library_sort_rect(), input.touch_x, input.touch_y)) {
            std::vector<std::string> items(LIBRARY_SORT_NAMES, LIBRARY_SORT_NAMES + LIBRARY_SORTS);
            open_popover(1, "Sort by", items, m_library_sort, library_sort_anchor());
            return;
        }
        for (int i = 0; i < count; i++) {
            const Rect rect = library_row_rect(i);
            if (input.touch_y >= LIBRARY_LIST_Y && input.touch_y < LIBRARY_LIST_BOTTOM && inside(rect, input.touch_x, input.touch_y)) {
                focus_library_row(i);
                if (m_library_focus == i)
                    open_row_menu(i);
                break;
            }
        }
    }
}

void Frontend::open_app_menu(int app, const Rect &anchor) {
    Menu menu;
    menu.open = true;
    menu.t = 0.f;
    menu.anchor = anchor;
    menu.target = m_apps[app].title_id;
    menu.name = m_apps[app].title;
    if (m_apps[app].folder) {
        menu.items = { { "Rename", ACT_RENAME_FOLDER }, { "Remove folder", ACT_REMOVE_FOLDER } };
        m_menu = std::move(menu);
        return;
    }
    menu.items = { { "Start", ACT_START }, { "Settings", ACT_SETTINGS }, { "Delete game", ACT_DELETE_GAME, true },
        { "Delete saved data", ACT_DELETE_SAVES, true } };
    // A HOME menu shortcut is an installed title: only when Settings allow them.
    menu.items.insert(menu.items.begin() + 2, { { "Rename", ACT_RENAME_GAME }, { "Choose icon", ACT_ICON } });
    if (m_host.shortcuts_available())
        menu.items.insert(menu.items.begin() + 2, { "Add to HOME Menu", ACT_SHORTCUT });
    if (patches_of(m_apps[app].title_id))
        menu.items.insert(menu.items.begin() + 2, { "Patches", ACT_PATCHES });
    m_menu = std::move(menu);
}

void Frontend::open_pending_menu(int index, const Rect &anchor) {
    const LibraryItem &item = m_library.pending[index];
    Menu menu;
    menu.open = true;
    menu.t = 0.f;
    menu.anchor = anchor;
    menu.target = item.path;
    menu.name = item.title;
    if (item.download) {
        menu.items = { { "Download", ACT_INSTALL } };
    } else {
        menu.items = { { "Install", ACT_INSTALL } };
        if (waiting_files() > 1)
            menu.items.push_back({ "Install everything", ACT_INSTALL_ALL });
        if (item.can_delete)
            menu.items.push_back({ "Delete file", ACT_DELETE_FILE, true });
    }
    m_menu = std::move(menu);
}

void Frontend::handle_menu(uint32_t pressed, uint32_t repeated, const Input &input) {
    const int count = static_cast<int>(m_menu.items.size());
    if (repeated & BUTTON_UP)
        m_menu.choice = std::max(0, m_menu.choice - 1);
    if (repeated & BUTTON_DOWN)
        m_menu.choice = std::min(count - 1, m_menu.choice + 1);
    if (pressed & BUTTON_B) {
        m_menu.open = false;
        return;
    }
    if (pressed & BUTTON_A) {
        m_menu.open = false;
        m_chose = true;
        act(m_menu.items[m_menu.choice].action);
        return;
    }
    if (tapped(input)) {
        m_menu.open = false;
        for (int i = 0; i < count; i++) {
            const Rect row{ m_menu.panel.x, m_menu.panel.y + 10.f + i * MENU_ROW_H, MENU_W, MENU_ROW_H };
            if (inside(row, input.touch_x, input.touch_y)) {
                m_chose = true;
                act(m_menu.items[i].action);
                break;
            }
        }
    }
}

// + on the home screen: Vista closes once that is confirmed.
void Frontend::ask_to_close() {
    m_menu.target.clear();
    m_menu.name.clear();
    ask("Close Vista?",
        m_host.started_over_game() ? "You can open it again from the Homebrew Menu: hold R while starting a game."
                                   : "You can open it again from its icon on the HOME Menu.",
        "Close", ACT_CLOSE, false);
}

void Frontend::ask(const std::string &title, const std::string &text, const std::string &yes, int action, bool danger) {
    Question question;
    question.open = true;
    question.title = title;
    question.text = text;
    question.yes = yes;
    question.danger = danger;
    question.action = action;
    question.target = m_menu.target;
    question.name = m_menu.name;
    m_question = std::move(question);
}

// Xenosphere (Atmosphère with the Vita's memory layout): its download page takes the
// line System Settings shows ("22.5.0|AMS 1.11.2|E") and opens at the build for it.
#define XENOSPHERE_SITE "https://aks796.github.io/xenosphere/"
#define XENOSPHERE_SHORT "aks796.github.io/xenosphere"

static std::string url_part(const std::string &text) {
    static const char HEX[] = "0123456789ABCDEF";
    std::string out;
    for (const unsigned char c : text) {
        if (std::isalnum(c) || c == '.' || c == '-' || c == '_')
            out += static_cast<char>(c);
        else {
            out += '%';
            out += HEX[c >> 4];
            out += HEX[c & 15];
        }
    }
    return out;
}

static std::string xenosphere_page(const std::string &line, const std::string &atmosphere) {
    if (!line.empty())
        return XENOSPHERE_SITE "?line=" + url_part(line);
    if (!atmosphere.empty())
        return XENOSPHERE_SITE "?ams=" + url_part(atmosphere);
    return XENOSPHERE_SITE;
}

std::string Frontend::xenosphere_text(const std::string &atmosphere) {
    if (atmosphere.empty())
        return std::string(m_lang("Games need Xenosphere: Atmosph\u00E8re with the Vita's memory layout added. Get the Xenosphere for your Atmosph\u00E8re version from its download page, copy what's in its atmosphere folder into the SD card's atmosphere folder, and restart the Switch. Never replace or delete the SD card's atmosphere folder itself."));
    return m_lang("Games need Xenosphere: Atmosph\u00E8re with the Vita's memory layout added. This Switch runs Atmosph\u00E8re {} without it. Get the Xenosphere for {} from its download page, copy what's in its atmosphere folder into the SD card's atmosphere folder, and restart the Switch. Never replace or delete the SD card's atmosphere folder itself.",
        atmosphere, atmosphere);
}

void Frontend::open_xenosphere_page(bool in_setup) {
    const std::string page = xenosphere_page(m_host.system_line(), m_host.atmosphere_version());
    if (m_host.open_web_page(page))
        return;
    const std::string where = m_lang("Open {} on a computer or phone.", std::string(XENOSPHERE_SHORT));
    if (in_setup)
        m_setup.error = where;
    else
        show_dialog(where, page);
}

// Xenosphere is downloaded on a phone or computer (the Switch's browser can't save
// it to the SD card): its page for this Switch's Atmosphère, as a QR code.
void Frontend::show_xenosphere_code() {
    const std::string atmosphere = m_host.atmosphere_version();
    show_dialog("Scan the code with a phone to open its download page, or open the address on a computer. Copy what's in the "
                "download's atmosphere folder into the SD card's atmosphere folder, then restart the Switch. Never replace or "
                "delete the SD card's atmosphere folder itself: your settings and mods are in it.",
        xenosphere_page(m_host.system_line(), atmosphere), XENOSPHERE_SHORT,
        atmosphere.empty() ? std::string("Xenosphere") : std::string(m_lang("Xenosphere for Atmosph\u00E8re {}", atmosphere)));
}

bool Frontend::ask_to_decrypt(const std::string &title_id, const std::string &name) {
    std::string folder;
    const int state = m_host.app_encryption(title_id, folder);
    if (state == 0)
        return false;
    if (state == 2) {
        show_dialog(m_lang("{} is still encrypted: it was copied into ux0:app as it was dumped, without its work.bin. Put the dump with its sce_sys/package/work.bin in the install folder on the SD card and install it from the Library.", name));
        return true;
    }
    m_menu.target = folder;
    m_menu.name = name;
    ask(m_lang("{} is still encrypted", name),
        "It was copied into ux0:app as it was dumped, so it can't start yet. Vista can decrypt it where it is, with its own work.bin. It takes a few minutes and needs about as much free space as the game.",
        "Decrypt it", ACT_DECRYPT, false);
    return true;
}

bool Frontend::ask_for_kernel() {
    if (m_host.vita_layout())
        return false;
    ask("Xenosphere needed", xenosphere_text(m_host.atmosphere_version()), "Get Xenosphere", ACT_KERNEL_PAGE, false);
    m_question.icon = 2;
    return true;
}

void Frontend::act(int action) {
    const std::string &target = m_menu.target;
    const std::string &name = m_menu.name;
    switch (action) {
    case ACT_KERNEL_PAGE:
        show_xenosphere_code();
        break;
    case ACT_DELETE_LOSSLESS:
        if (!m_host.delete_own_lossless())
            show_dialog("Lossless.dll could not be deleted.");
        break;
    case ACT_VIEW_UPDATE:
        open_update_page();
        break;
    case ACT_RESTART:
        // Vista starts again into what Software Update installed.
        if (m_settings.open)
            close_settings();
        m_result = { Action::restart };
        m_done = true;
        break;
    case ACT_START:
        // Without Xenosphere, or with the game's files missing, a question comes up instead;
        // otherwise the game starts, as Start Anyway does.
        if (ask_for_kernel() || ask_to_decrypt(target, name) || ask_for_files(target))
            break;
        [[fallthrough]];
    case ACT_START_ANYWAY:
        if (m_mode == Mode::live && m_live_app >= 0 && m_apps[m_live_app].title_id == target) {
            m_mode = Mode::launching; // from its LiveArea, as Start does
            m_live_t = 1.f;
            break;
        }
        m_result = { Action::launch, target };
        m_done = true;
        break;
    case ACT_SETTINGS:
        if (const int app = app_index(target); app >= 0)
            open_settings(app);
        break;
    case ACT_PATCHES:
        if (const int app = app_index(target); app >= 0)
            open_patches(app);
        break;
    case ACT_DELETE_GAME:
        ask(m_lang("Delete {}?", name), "The game, its updates and its add-ons are removed from the SD card. Its saved data stays.",
            "Delete", ACT_DELETE_GAME, true);
        break;
    case ACT_DELETE_SAVES:
        ask(m_lang("Delete {}'s saved data?", name), "Its progress is removed from the SD card for good.", "Delete", ACT_DELETE_SAVES, true);
        break;
    case ACT_DELETE_FILE: {
        const auto it = std::find_if(m_library.pending.begin(), m_library.pending.end(), [&](const LibraryItem &i) { return i.path == target; });
        const bool folder = it != m_library.pending.end() && it->folder;
        ask(m_lang("Delete {}?", name),
            folder ? "The game's folder is removed from the install folder, with everything in it." : "The file is removed from the install folder.",
            "Delete", ACT_DELETE_FILE, true);
        break;
    }
    case ACT_INSTALL: {
        const auto it = std::find_if(m_library.pending.begin(), m_library.pending.end(), [&](const LibraryItem &i) { return i.path == target; });
        if (it != m_library.pending.end() && it->blocked) {
            show_dialog(m_lang("{0} cannot be installed yet. {1}", it->title, std::string(m_lang(it->note))));
            break;
        }
        m_result = { Action::install, {}, target };
        m_done = true;
        break;
    }
    case ACT_INSTALL_ALL:
        m_result = { Action::install, {}, {} };
        m_done = true;
        break;
    case ACT_ICON: {
        // Icons come from SteamGridDB, with the player's own key.
        std::string key = m_host.preference("steamgriddb-key");
        if (key.empty() && m_host.edit_text("SteamGridDB API key", key, 64) && !key.empty())
            m_host.set_preference("steamgriddb-key", key);
        if (key.empty()) {
            show_dialog("Icons come from SteamGridDB, which needs a free API key: sign in at steamgriddb.com, then open "
                        "Preferences, API and Generate. It goes here, or under Settings > Network.",
                "https://www.steamgriddb.com/profile/preferences/api");
            break;
        }
        if (!m_host.start_job(Job::find_icons, target)) {
            show_dialog("SteamGridDB could not be asked. The details are in vista.log.");
            break;
        }
        m_working.active = true;
        m_working.action = ACT_ICON;
        m_working.target = target;
        m_working.label = m_lang("Finding icons for {}", name);
        break;
    }
    case ACT_SHORTCUT:
        // Built on the host's thread while the spinner turns.
        if (!m_host.start_job(Job::add_shortcut, target)) {
            show_dialog("The shortcut could not be made. The details are in vista.log.");
            break;
        }
        m_working.active = true;
        m_working.action = ACT_SHORTCUT;
        m_working.target = target;
        m_working.label = m_lang("Adding {} to the HOME Menu", name);
        break;
    case ACT_RENAME_FOLDER:
        rename_folder(app_index(target));
        break;
    case ACT_RENAME_GAME:
        rename_game(app_index(target));
        break;
    case ACT_REMOVE_FOLDER:
        remove_folder(app_index(target));
        save_home();
        break;
    case ACT_EXP_INSTALL:
    case ACT_EXP_INSTALL_FOLDER:
        m_result = { Action::install, {}, target };
        m_done = true;
        break;
    case ACT_EXP_INSTALL_CURRENT_FOLDER:
        m_result = { Action::install, {}, m_explorer.current_path };
        m_done = true;
        break;
    case ACT_EXP_INSTALL_ZRIF: {
        std::string zrif;
        if (m_host.edit_text(std::string(m_lang("zRIF license key")), zrif, 256) && !zrif.empty()) {
            m_result = { Action::install, {}, target };
            m_result.install_zrif = zrif;
            m_done = true;
        }
        break;
    }
    case ACT_EXP_OPEN_DIR:
        explorer_navigate(target);
        break;
    case ACT_EXP_TOGGLE_SCAN: {
        const bool ok = m_host.explorer_toggle_scan(target);
        if (ok) {
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            m_host.explorer_browse(m_explorer.current_path);
            explorer_toast(std::string(m_lang("Updated Library scan folders.")));
        }
        break;
    }
    case ACT_EXP_SMB_CONNECT:
        m_explorer.pending_smb_id = target;
        m_host.explorer_smb_connect(target);
        explorer_toast(m_lang("Connecting to {}...", name));
        break;
    case ACT_EXP_SMB_DISCONNECT: {
        std::string err;
        if (m_host.explorer_smb_disconnect(target, err)) {
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            explorer_toast(m_lang("Disconnected {}.", name));
        } else {
            show_dialog(err.empty() ? std::string(m_lang("Could not disconnect SMB share.")) : err);
        }
        break;
    }
    case ACT_EXP_SMB_EDIT:
        for (const ExplorerSmb &s : m_explorer.state.smb) {
            if (s.id == target) {
                open_explorer_smb_form(&s);
                break;
            }
        }
        break;
    case ACT_EXP_SMB_DELETE:
        ask(m_lang("Delete {}?", name), "The saved SMB share and any scan folders pointing to it will be removed.",
            "Delete", ACT_EXP_SMB_DELETE_CONFIRM, true);
        break;
    case ACT_EXP_SMB_DELETE_CONFIRM:
        if (m_host.explorer_smb_delete(target)) {
            m_explorer.sub = ExplorerSub::browse;
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            explorer_toast(std::string(m_lang("Deleted SMB share.")));
        }
        break;
    case ACT_EXP_USB_EJECT: {
        std::string err;
        if (m_host.explorer_eject_usb(target, err)) {
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            explorer_toast(m_lang("Safely ejected {}. You may unplug it.", name));
        } else {
            show_dialog(err.empty() ? std::string(m_lang("Could not safely eject the USB drive.")) : err);
        }
        if (m_explorer.listing.busy) // ejecting stopped it
            m_host.explorer_browse(m_explorer.current_path);
        break;
    }
    default:
        break;
    }
}

void Frontend::handle_question(uint32_t pressed, const Input &input) {
    if (m_question.t < 0.5f)
        return;
    bool yes = (pressed & BUTTON_A) != 0;
    bool no = (pressed & BUTTON_B) != 0;
    if (tapped(input)) {
        yes = inside(m_question.yes_rect, input.touch_x, input.touch_y);
        no = inside(m_question.no_rect, input.touch_x, input.touch_y);
    }
    if (no) {
        m_question.open = false;
        return;
    }
    if (!yes)
        return;
    m_question.open = false;
    m_chose = true;
    if (m_question.action == ACT_CLOSE) {
        m_result = { Action::exit, {} };
        m_done = true;
        return;
    }
    if (m_question.action == ACT_START_ANYWAY) {
        m_menu.target = m_question.target;
        act(ACT_START_ANYWAY);
        return;
    }
    if (m_question.action == ACT_DECRYPT) {
        // The installer decrypts a dump folder that is already in ux0:app in place.
        m_result = { Action::install, {}, m_question.target };
        m_done = true;
        return;
    }
    if (m_question.action == ACT_DEFAULT_SETTINGS) {
        if (m_settings.open && m_host.default_settings(m_settings.scope)) {
            m_settings.dirty = true; // saved when Settings closes, as any change
            show_dialog("The default settings are back.");
        } else {
            show_dialog("The default settings could not be restored.");
        }
        return;
    }
    if (m_question.action == ACT_INSTALL) {
        // An offer to download (not work for the host's thread).
        m_menu.target = m_question.target;
        m_menu.name = m_question.name;
        act(ACT_INSTALL);
        return;
    }
    if (m_question.action != ACT_DELETE_GAME && m_question.action != ACT_DELETE_SAVES && m_question.action != ACT_DELETE_THEME
        && m_question.action != ACT_DELETE_FILE) {
        // Everything else (the Xenosphere page, Software Update, Restart) is an action, never a delete.
        m_menu.target = m_question.target;
        m_menu.name = m_question.name;
        act(m_question.action);
        return;
    }
    const Job job = m_question.action == ACT_DELETE_GAME ? Job::delete_game
        : m_question.action == ACT_DELETE_SAVES          ? Job::delete_saves
        : m_question.action == ACT_DELETE_THEME          ? Job::delete_theme
                                                         : Job::delete_file;
    if (!m_host.start_job(job, m_question.target)) {
        show_dialog("That could not be done. The details are in vista.log.");
        return;
    }
    m_working.active = true;
    m_working.action = m_question.action;
    m_working.target = m_question.target;
    m_working.label = m_question.action == ACT_DELETE_SAVES ? m_lang("Deleting {}'s saved data", m_question.name)
                                                             : m_lang("Deleting {}", m_question.name);
}

void Frontend::finish_job(bool ok) {
    m_working.active = false;
    const bool cancelled = std::exchange(m_working.cancelled, false);
    if (cancelled && !ok)
        return;
    if (m_working.action == ACT_PATCH) {
        // The page shows the patch on or off once the host's list says so (receive_patches)
        if (!ok) {
            const std::string why = m_host.job_message();
            show_dialog(std::string(m_patches.job_on ? m_lang("{} could not be installed.", m_patches.job_name)
                                                     : m_lang("{} could not be removed.", m_patches.job_name))
                + " " + std::string(why.empty() ? m_lang("The details are in vista.log.") : m_lang(why)));
        }
        return;
    }
    if (m_working.action == ACT_STORE_GET || m_working.action == ACT_THEME_GET) {
        const std::string path = m_host.job_output();
        if (ok && !path.empty()) {
            m_result = { Action::install, {}, path, true };
            // A theme: its page again after the install, to put it on.
            if (m_working.action == ACT_THEME_GET)
                m_result.store_theme = m_working.target;
            m_done = true;
        } else {
            const std::string why = m_host.job_message();
            show_dialog(std::string(m_lang("The download did not finish.")) + " "
                + std::string(why.empty() ? m_lang("The details are in vista.log.") : m_lang(why)));
        }
        return;
    }
    if (m_working.action == ACT_ICON || m_working.action == ACT_SET_ICON) {
        const std::string id = m_working.target.substr(0, m_working.target.find('\n'));
        const int app = app_index(id);
        const std::string name = app >= 0 ? m_apps[app].title : id;
        std::vector<IconChoice> choices;
        if (m_working.action == ACT_ICON && ok && m_host.take_icon_choices(choices)) {
            open_icon_picker(id, std::move(choices));
        } else if (m_working.action == ACT_SET_ICON) {
            reload_icon(id);
            if (!m_host.job_message().empty())
                show_dialog(m_host.job_message());
        } else {
            const std::string why = m_host.job_message();
            show_dialog(m_lang("No icons were found for {}.", name) + " " + std::string(why.empty() ? m_lang("The details are in vista.log.") : m_lang(why)));
        }
        return;
    }
    if (m_working.action == ACT_RENAME_GAME) {
        const size_t split = m_working.target.find('\n');
        const std::string name = m_working.target.substr(split + 1);
        if (const int app = app_index(m_working.target.substr(0, split)); ok && app >= 0) {
            m_apps[app].title = name.empty() ? m_apps[app].own_title : name;
            rebuild_rows();
        }
        if (const std::string why = m_host.job_message(); !why.empty())
            show_dialog(why);
        return;
    }
    if (m_working.action == ACT_SHORTCUT) {
        const int app = app_index(m_working.target);
        const std::string name = app >= 0 ? m_apps[app].title : m_working.target;
        if (ok) {
            show_dialog(m_lang("{} is on the HOME Menu now. Its icon starts the game, and closing the game goes back to the HOME Menu.", name));
        } else {
            const std::string why = m_host.job_message();
            show_dialog(m_lang("{} could not be added to the HOME Menu.", name) + " " + std::string(why.empty() ? m_lang("The details are in vista.log.") : m_lang(why)));
        }
        return;
    }
    if (m_working.action == ACT_DELETE_THEME) {
        // What could go has gone either way: the lists show what is left.
        drop_deleted_theme(m_working.target);
        if (!ok)
            show_dialog("Not everything could be deleted. The details are in vista.log.");
        return;
    }
    if (!ok) {
        show_dialog("Not everything could be deleted. The details are in vista.log.");
    } else if (m_working.action == ACT_DELETE_GAME) {
        remove_app(m_working.target);
        m_host.scan_store(); // its port isn't installed any more
    }
    m_host.scan_library();
}

void Frontend::remove_app(const std::string &title_id) {
    const int app = app_index(title_id);
    if (app < 0)
        return;
    // Off its page or folder; the focus goes to the icon that takes its place.
    const int folder = folder_of(app);
    std::vector<int> &list = folder >= 0 ? m_apps[folder].inside : m_home;
    const size_t place = static_cast<size_t>(place_in(list, app));
    list.erase(list.begin() + place);
    if (m_focus == app)
        m_focus = list.empty() ? folder : list[std::min(place, list.size() - 1)];
    // The apps after it move up one place in the list.
    const auto moved = [app](int &index) { index -= index > app ? 1 : 0; };
    std::for_each(m_home.begin(), m_home.end(), moved);
    for (AppInfo &info : m_apps)
        std::for_each(info.inside.begin(), info.inside.end(), moved);
    moved(m_focus);
    moved(m_folder);
    m_touched_icon = m_moving.sinking = m_moving.selected = -1;
    m_moving.over = Over::nothing;
    m_gfx.destroy_texture(m_icons[app]);
    m_icons.erase(m_icons.begin() + app);
    m_focus_amount.erase(m_focus_amount.begin() + app);
    m_spots.erase(m_spots.begin() + app);
    m_apps.erase(m_apps.begin() + app);
    m_games--;
    m_header_app = m_header_old = m_focus;
    m_header_mix = 1.f;
    m_backdrop_app = m_backdrop_wanted = -1;
    rebuild_rows();
}

// ---------------------------------------------------------------------------
// Drawing

void Frontend::text_shadowed(const std::string &text, float x, float y, float size, Color color, Align align, bool bold, float max_width) {
    m_fonts.draw(text, x, y + 2.f, size, SHADOW.with_alpha(color.a), align, bold, max_width);
    m_fonts.draw(text, x, y, size, color, align, bold, max_width);
}

// Lines of text that fit width. Each word is measured once (a line's width is its
// words' and spaces'), and a text wrapped before is not wrapped again: the Store
// draws the same descriptions and notes every frame.
std::vector<std::string> Frontend::wrap(const std::string &english, float size, float width) {
    const std::string text(m_lang(english)); // the language's words (fe_lang.h)
    std::string key;
    key.reserve(text.size() + 24);
    key.append(text).push_back('\x1f');
    key.append(std::to_string(static_cast<int>(size * 100.f))).push_back(':');
    key.append(std::to_string(static_cast<int>(width * 10.f)));
    if (const auto known = m_wrapped.find(key); known != m_wrapped.end())
        return known->second;

    std::vector<std::string> lines = m_fonts.wrap(text, size, width);
    if (m_wrapped.size() > 2048)
        m_wrapped.clear();
    m_wrapped.emplace(std::move(key), lines);
    return lines;
}

void Frontend::draw_glow_ring(const Rect &rect, float radius, float alpha) {
    // Focus: a soft blue glow behind and a light ring that breathes.
    const float p = pulse();
    m_gfx.rounded_rect(Rect::centered(rect.cx(), rect.cy(), rect.w + 8.f, rect.h + 8.f), radius + 4.f,
        accent().color.with_alpha((0.3f + 0.25f * p) * alpha), 24.f);
    m_gfx.rounded_outline(rect, radius, 3.f, { 1, 1, 1, (0.7f + 0.3f * p) * alpha });
}

void Frontend::draw_row_highlight(const Rect &rect, float alpha) {
    m_gfx.rounded_rect(rect, 12.f, { 1, 1, 1, 0.1f * alpha });
    m_gfx.rounded_rect({ rect.x + 6.f, rect.y + 12.f, 4.f, rect.h - 24.f }, 2.f, accent().color.with_alpha(alpha));
}

void Frontend::draw_glass(const Rect &rect, float radius, float alpha) {
    m_look.glass(rect, radius, alpha, 0.5f);
}
void Frontend::draw_sliders_icon(float cx, float cy, float size, Color color) {
    const float w = size, gap = size * 0.34f, line = std::max(2.f, size * 0.09f), knob = size * 0.3f;
    const float knobs[3] = { 0.28f, 0.7f, 0.45f };
    for (int i = 0; i < 3; i++) {
        const float y = cy + (i - 1) * gap;
        m_gfx.rounded_rect(Rect::centered(cx, y, w, line), line * 0.5f, color.with_alpha(0.75f));
        m_gfx.rounded_rect(Rect::centered(cx - w * 0.5f + w * knobs[i], y, knob, knob), knob * 0.5f, color);
    }
}

void Frontend::draw_check(float cx, float cy, float size, Color color) {
    const float w = std::max(2.5f, size * 0.14f);
    m_gfx.segment(cx - size * 0.38f, cy + size * 0.02f, cx - size * 0.1f, cy + size * 0.3f, w, color);
    m_gfx.segment(cx - size * 0.1f, cy + size * 0.3f, cx + size * 0.4f, cy - size * 0.3f, w, color);
}

void Frontend::draw_chevron(float cx, float cy, float size, int direction, Color color) {
    const float w = std::max(2.f, size * 0.16f), h = size * 0.5f, d = size * 0.28f;
    if (direction == 0) {
        m_gfx.segment(cx - d, cy - h, cx + d, cy, w, color);
        m_gfx.segment(cx + d, cy, cx - d, cy + h, w, color);
    } else {
        const float s = direction == 1 ? -1.f : 1.f;
        m_gfx.segment(cx - h, cy - d * s, cx, cy + d * s, w, color);
        m_gfx.segment(cx, cy + d * s, cx + h, cy - d * s, w, color);
    }
}

void Frontend::draw() {
    int width = 0, height = 0;
    m_host.drawable_size(width, height);
    m_gfx.begin(width, height);
    m_look.clear_buttons();
    draw_background();
    if (m_intro_on && m_intro < 0.65f) // the wallpaper comes out of black
        m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 1.f - ease_out(m_intro / 0.65f) }, { 0, 0, 0, 1.f - ease_out(m_intro / 0.65f) });
    const float live = ease_out(m_live_t);
    if (m_setup.t >= 1.f || (m_setup.open && m_setup.cover >= 1.f)) {
        // Setup alone over the wallpaper (from Settings, it comes in over the bare wallpaper).
        if (!m_setup.prepare_pending)
            draw_setup();
    } else if (m_mode != Mode::launching || m_launch_t < 0.75f) {
        // The tabs are side by side: the Library comes in from the right as
        // the games go left, following a finger or a spring. The Store opens
        // over them, zooming out of its bubble.
        const float tab = m_tab_t;
        const float shop = ease_out(m_shop.t);
        if (shop < 1.f) {
            if (live < 1.f && tab < 1.f)
                draw_home(live);
            if (live < 1.f && tab > 0.f && m_mode == Mode::home && intro_at(0.2f, 0.5f) > 0.f)
                draw_library(ease_out(intro_at(0.2f, 0.5f)), (1.f - tab) * SCREEN_W + (1.f - ease_out(intro_at(0.2f, 0.5f))) * 40.f);
            if (m_mode != Mode::home)
                draw_live(live);
        }
        if (m_shop.t > 0.f)
            draw_shop();
        if (m_explorer.t > 0.f)
            draw_explorer();
        if (m_settings.t > 0.f)
            draw_settings();
        if (m_patches.t > 0.f)
            draw_patches();
        draw_status(m_mode == Mode::home ? 0.f : live);
        draw_bottom(m_mode == Mode::home ? 0.f : live);
        if (m_menu.t > 0.f)
            draw_menu();
        if (m_question.t > 0.f)
            draw_question();
        if (m_icon_picker.t > 0.f)
            draw_icon_picker();
        if (m_popover.t > 0.f)
            draw_popover();
        if (m_working.t > 0.f)
            draw_working();
        if (m_dialog.t > 0.f)
            draw_dialog();
        if (m_support.t > 0.f)
            draw_support();
        if (m_setup.t > 0.f)
            draw_setup();
        // From Settings: the screen fading into the wallpaper before setup comes.
        if (m_setup.open && m_setup.cover < 1.f)
            draw_background(ease_in_out(m_setup.cover));
    }
    if (m_mode == Mode::launching)
        draw_launch();
    m_gfx.end();
}
void Frontend::draw_background(float alpha) {
    m_look.set_game_picture(&m_backdrop, &m_backdrop_old, m_backdrop_mix);
    m_look.wallpaper(alpha);
}
void Frontend::draw_status(float live_amount) {
    // Left: the open LiveArea's game, or the tabs on the home screen.
    if (live_amount > 0.f && m_live_app >= 0 && m_settings.t < 1.f && m_patches.t < 1.f && m_shop.t < 1.f) {
        const AppInfo &app = m_apps[m_live_app];
        const float a = live_amount * (1.f - m_settings.t) * (1.f - m_patches.t) * (1.f - ease_out(m_shop.t));
        const float w = m_fonts.draw(app.title, 50.f, 31.f, 20.f, WHITE.with_alpha(a), Align::left, true, 640.f);
        if (!app.settings_app && !app.store_app) {
            std::string detail = app.title_id;
            if (!app.version.empty())
                detail += "   " + app.version;
            m_fonts.draw(detail, 50.f + w + 16.f, 31.f, 16.f, { 1, 1, 1, 0.55f * a });
        }
    }
    const float tabs = (1.f - live_amount) * (1.f - ease_out(m_settings.t)) * (1.f - ease_out(m_patches.t)) * (1.f - ease_out(m_shop.t)) * (1.f - ease_out(m_explorer.t) * 0.65f) * (1.f - ease_out(m_folder_t));
    if (tabs > 0.f && intro_at(0.1f, 0.45f) > 0.f)
        m_look.tabs({ "Games", "Library" }, std::clamp(m_tab_t, 0.f, 1.f), tabs * ease_out(intro_at(0.1f, 0.45f)), {}, -1.f, 40.f, true);
    // Right: the time and the battery.
    if (intro_at(0.18f, 0.45f) > 0.f)
        m_look.status(m_host.status(), ease_out(intro_at(0.18f, 0.45f)));
}
void Frontend::draw_hint_bar() {
}
void Frontend::draw_hints(const std::vector<std::pair<char, const char *>> &hints, float alpha) {
    std::vector<std::pair<char, std::string>> list;
    for (const auto &[letter, label] : hints)
        list.push_back({ letter, label });
    m_look.hints(list, alpha);
}
void Frontend::draw_bottom(float live_amount) {
    if (m_working.active) {
        if (working_stops())
            draw_hints({ { 'B', "Cancel" } }, 1.f);
        return;
    }
    if (m_question.open || m_icon_picker.t > 0.f)
        return; // its buttons say it
    if (m_menu.open || m_popover.open) {
        draw_hints({ { 'A', "Select" }, { 'B', "Back" } }, 1.f);
        return;
    }
    if (m_dialog.open) {
        draw_hints({ { 'A', "OK" } }, 1.f);
        return;
    }
    if (m_patches.open) {
        const std::vector<GamePatch> *list = m_patches.app >= 0 ? patches_of(m_apps[m_patches.app].title_id) : nullptr;
        const bool update = list && m_patches.row < static_cast<int>(list->size()) && (*list)[m_patches.row].update;
        if (update)
            draw_hints({ { 'A', "Select" }, { 'X', "Update" }, { 'Y', "Information" }, { 'B', "Back" } }, ease_out(m_patches.t));
        else
            draw_hints({ { 'A', "Select" }, { 'Y', "Information" }, { 'B', "Back" } }, ease_out(m_patches.t));
        return;
    }
    const float settings = ease_out(m_settings.t);
    if (settings > 0.f) {
        if (on_installed_theme())
            draw_hints({ { 'A', "OK" }, { 'X', "Delete" }, { 'B', "Back" } }, settings);
        else if (m_settings.picker.open)
            draw_hints({ { 'A', "OK" }, { 'B', "Back" } }, settings);
        else if (on_update_page())
            draw_hints(update_hints(), settings);
        else
            draw_hints({ { 'A', "Select" }, { 'B', "Back" } }, settings);
    }
    const float rest = 1.f - settings;
    if (rest <= 0.f)
        return;
    if (m_mode == Mode::home || live_amount < 1.f) {
        const float a = (1.f - live_amount) * rest * ease_out(intro_at(0.6f, 0.45f));
        if (m_explorer.open || m_explorer.t > 0.f) {
            const float ea = ease_out(m_explorer.t) * rest;
            if (m_explorer.sub == ExplorerSub::smb_form) {
                draw_hints({ { 'A', "Edit" }, { 'Y', "Test & Save" }, { 'B', "Cancel" } }, ea);
            } else if (m_explorer.sub == ExplorerSub::scan_list) {
                const bool can_remove = m_explorer.scan_focus >= 0
                    && m_explorer.scan_focus < static_cast<int>(m_explorer.state.scan_folders.size())
                    && !m_explorer.state.scan_folders[m_explorer.scan_focus].builtin;
                if (can_remove)
                    draw_hints({ { 'A', "Open" }, { 'X', "Remove" }, { 'B', "Back" } }, ea);
                else
                    draw_hints({ { 'A', "Open" }, { 'B', "Back" } }, ea);
            } else if (m_explorer.pane == 0) {
                const bool on_usb = m_explorer.side_focus >= 0 && m_explorer.side_focus < static_cast<int>(m_explorer.sidebar.size())
                    && m_explorer.sidebar[m_explorer.side_focus].kind == ExplorerSidebar::usb;
                const bool on_smb = m_explorer.side_focus >= 0 && m_explorer.side_focus < static_cast<int>(m_explorer.sidebar.size())
                    && m_explorer.sidebar[m_explorer.side_focus].kind == ExplorerSidebar::smb;
                if (on_usb)
                    draw_hints({ { 'A', "Browse" }, { 'X', "Eject" }, { 'B', "Close" } }, ea);
                else if (on_smb)
                    draw_hints({ { 'A', "Browse" }, { 'X', "Options" }, { 'B', "Close" } }, ea);
                else
                    draw_hints({ { 'A', "Open" }, { 'B', "Close" } }, ea);
            } else {
                const char *back_hint = explorer_at_root(m_explorer.current_path) ? "Sources" : "Up";
                if (m_explorer.listing.can_scan) {
                    const char *scan_hint = m_explorer.listing.is_custom_scan ? "Remove from scan list" : "Add to scan list";
                    draw_hints({ { 'A', "Open / Install" }, { 'Y', scan_hint }, { 'X', "Options" }, { 'B', back_hint } }, ea);
                } else {
                    draw_hints({ { 'A', "Open / Install" }, { 'X', "Options" }, { 'B', back_hint } }, ea);
                }
            }
        } else if (m_shop.open || m_shop.t > 0.f || m_popover.open) {
            // the Store and the sort list draw their own
        } else if (m_moving.on) {
            draw_hints({ { 'A', "Done" } }, a);
        } else if (m_folder_open) {
            if (is_game(m_focus))
                draw_hints({ { 'A', "Open" }, { 'X', "Options" }, { 'Y', "Rename" }, { 'B', "Back" } }, a);
            else if (m_focus == m_folder)
                draw_hints({ { 'Y', "Rename" }, { 'B', "Back" } }, a);
            else
                draw_hints({ { 'A', "Open" }, { 'Y', "Rename" }, { 'B', "Back" } }, a);
        } else if (m_tab == 0) {
            if (m_apps[m_focus].settings_app || m_apps[m_focus].store_app)
                draw_hints({ { 'A', "Open" }, { '+', "Exit" } }, a);
            else
                draw_hints({ { 'A', "Open" }, { 'X', "Options" }, { '+', "Exit" } }, a);
        } else if (waiting_files() > 0) {
            draw_hints({ { 'A', m_library_focus == -2 ? "Open" : "Options" }, { 'X', "Sort" }, { 'Y', "Install all" }, { 'B', "Games" } }, a);
        } else {
            draw_hints({ { 'A', m_library_focus == -2 ? "Open" : "Options" }, { 'X', "Sort" }, { 'B', "Games" } }, a);
        }
    }
    // The LiveArea's, unless the Store opened from it covers it (the Store draws its own).
    const float live_hints = live_amount * rest * (1.f - ease_out(m_shop.t));
    if (live_hints > 0.f) {
        const bool system_app = m_live_app >= 0 && (m_apps[m_live_app].settings_app || m_apps[m_live_app].store_app);
        const char *action = m_live_focus == 1 && has_settings_button() ? "Settings" : system_app ? "Open" : "Start";
        draw_hints({ { 'A', action }, { 'B', "Back" } }, live_hints);
    }
}
void Frontend::draw_bubble(const Texture &icon, float cx, float cy, float d, float focus, float alpha, bool settings_app, bool store_app) {
    if (store_app) {
        // The Store's bag and the Settings app's sliders sit under the same glass as the games.
        m_look.bubble_base({}, cx, cy, d, focus, alpha);
        draw_store_icon(cx, cy, d, alpha, false);
        m_look.bubble_glass(cx, cy, d, focus, alpha);
        return;
    }
    if (icon || !settings_app) {
        m_look.bubble(icon, cx, cy, d, focus, alpha);
        return;
    }
    // The Settings app without the firmware's own bubble: green, with sliders.
    m_look.bubble_base({}, cx, cy, d, focus, alpha);
    m_gfx.rounded_rect(Rect::centered(cx, cy, d, d), d * 0.5f, Color::hex(0x3cb21c, alpha), Color::hex(0x1f6e0c, alpha));
    draw_sliders_icon(cx, cy, d * 0.42f, WHITE.with_alpha(alpha));
    m_look.bubble_glass(cx, cy, d, focus, alpha);
}

// The firmware Settings icon's toolbox alone, for the square tile: its cream inside the
// circle (the pixels light in every channel; the circle's green is dark in blue, the
// corners outside it are white) kept, the rest made clear, cropped to it; and the
// circle's green around it, for the tile.
void Frontend::make_settings_glyph(const Image &icon) {
    m_gfx.destroy_texture(m_settings_glyph);
    m_settings_glyph = {};
    Image glyph = icon;
    const auto light_at = [&glyph](int x, int y) {
        const uint8_t *p = &glyph.rgba[(static_cast<size_t>(y) * glyph.width + x) * 4];
        const float undo = glyph.premultiplied && p[3] ? 255.f / p[3] : 1.f;
        return p[3] < 32 || std::min({ p[0], p[1], p[2] }) * undo > 90.f; // lighter than the circle's green, its soft edge too
    };
    // The icon's corners outside the circle (white, or clear): the light pixels joined to
    // its edge. The toolbox has the circle's green all round it, so it is not reached.
    std::vector<uint8_t> outside(static_cast<size_t>(glyph.width) * glyph.height, 0);
    std::vector<std::pair<int, int>> todo;
    for (int i = 0; i < glyph.width; i++)
        todo.insert(todo.end(), { { i, 0 }, { i, glyph.height - 1 } });
    for (int i = 0; i < glyph.height; i++)
        todo.insert(todo.end(), { { 0, i }, { glyph.width - 1, i } });
    while (!todo.empty()) {
        const auto [x, y] = todo.back();
        todo.pop_back();
        if (x < 0 || y < 0 || x >= glyph.width || y >= glyph.height)
            continue;
        uint8_t &seen = outside[static_cast<size_t>(y) * glyph.width + x];
        if (seen || !light_at(x, y))
            continue;
        seen = 1;
        todo.insert(todo.end(), { { x + 1, y }, { x - 1, y }, { x, y + 1 }, { x, y - 1 } });
    }
    int x0 = glyph.width, y0 = glyph.height, x1 = -1, y1 = -1;
    float green[3] = {};
    int greens = 0, creams = 0;
    for (int y = 0; y < glyph.height; y++)
        for (int x = 0; x < glyph.width; x++) {
            uint8_t *p = &glyph.rgba[(static_cast<size_t>(y) * glyph.width + x) * 4];
            const float undo = glyph.premultiplied && p[3] ? 255.f / p[3] : 1.f;
            const float r = p[0] * undo, g = p[1] * undo, b = p[2] * undo;
            const float dx = (x + 0.5f) / glyph.width - 0.5f, dy = (y + 0.5f) / glyph.height - 0.5f;
            const float keep = outside[static_cast<size_t>(y) * glyph.width + x] ? 0.f : std::clamp((std::min({ r, g, b }) - 90.f) / 80.f, 0.f, 1.f);
            if (keep == 0.f && p[3] > 230 && dx * dx + dy * dy < 0.40f * 0.40f) {
                green[0] += r, green[1] += g, green[2] += b;
                greens++;
            }
            p[3] = static_cast<uint8_t>(p[3] * keep + 0.5f);
            if (glyph.premultiplied)
                for (int c = 0; c < 3; c++)
                    p[c] = static_cast<uint8_t>(p[c] * keep + 0.5f);
            if (p[3] > 128) {
                x0 = std::min(x0, x), y0 = std::min(y0, y);
                x1 = std::max(x1, x), y1 = std::max(y1, y);
                creams++;
            }
        }
    // A toolbox-sized light shape on green (the firmware's toolbox reaches almost across
    // its circle): otherwise the icon is not the firmware's usual one and the tile shows
    // the icon itself.
    const int area = glyph.width * glyph.height;
    if (greens < 64 || creams < area / 20 || creams > area * 3 / 5 || x1 - x0 < glyph.width / 4 || y1 - y0 < glyph.height / 6) {
        m_host.log("Home screen: the Settings icon has no toolbox to lift out (" + std::to_string(creams) + " light and " + std::to_string(greens)
            + " green pixels of " + std::to_string(area) + "); its tile shows the icon");
        return;
    }
    m_settings_green = { green[0] / greens / 255.f, green[1] / greens / 255.f, green[2] / greens / 255.f, 1.f };
    x0 = std::max(0, x0 - 2), y0 = std::max(0, y0 - 2), x1 = std::min(glyph.width - 1, x1 + 2), y1 = std::min(glyph.height - 1, y1 + 2);
    const int w = x1 - x0 + 1, h = y1 - y0 + 1;
    std::vector<uint8_t> cropped(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; y++)
        std::memcpy(&cropped[static_cast<size_t>(y) * w * 4], &glyph.rgba[(static_cast<size_t>(y0 + y) * glyph.width + x0) * 4], static_cast<size_t>(w) * 4);
    m_settings_glyph = m_gfx.create_texture(w, h, cropped.data(), true, glyph.premultiplied);
    m_host.log("Home screen: the Settings tile's toolbox, " + std::to_string(w) + "x" + std::to_string(h) + " of the firmware icon's "
        + std::to_string(glyph.width) + "x" + std::to_string(glyph.height));
}

// A square tile: the icon in a glass frame over a soft shadow, lifting and
// lighting up with the focus.
void Frontend::draw_tile(const Texture &icon, float cx, float cy, float side, float focus, float alpha, bool settings_app, bool store_app) {
    const Rect r = Rect::centered(cx, cy, side, side);
    const float radius = side * 0.22f;
    m_gfx.rounded_rect(Rect::centered(cx, cy + 8.f + 5.f * focus, side - 4.f, side - 4.f), radius, { 0, 0, 0, (0.34f + 0.14f * focus) * alpha },
        16.f);
    if (focus > 0.01f)
        m_look.focus_glow(r, radius, focus * alpha); // behind the icon, not over it
    m_look.glass(r, radius, alpha, 0.28f);
    const Rect inner{ r.x + 7.f, r.y + 7.f, r.w - 14.f, r.h - 14.f };
    const float inner_radius = radius - 5.f;
    if (store_app) {
        draw_store_icon(cx, cy, inner.w, alpha, true);
    } else if (settings_app && m_settings_glyph) {
        // The firmware's own toolbox, lifted off its green circle, on a tile of that
        // green: about half the tile wide, as the Store's bag is on its blue.
        const Color &g = m_settings_green;
        m_gfx.rounded_rect(inner, inner_radius,
            Color(std::min(g.r * 1.18f + 0.04f, 1.f), std::min(g.g * 1.18f + 0.04f, 1.f), std::min(g.b * 1.18f + 0.04f, 1.f), alpha),
            Color(g.r * 0.62f, g.g * 0.62f, g.b * 0.62f, alpha));
        const float w = inner.w * 0.58f;
        const float h = w * static_cast<float>(m_settings_glyph.height) / static_cast<float>(m_settings_glyph.width);
        m_gfx.image(m_settings_glyph, Rect::centered(cx, cy + inner.h * 0.02f, w, h), 0.f, WHITE.with_alpha(alpha));
    } else if (settings_app && icon) {
        // An icon whose toolbox could not be lifted out: the square inside its circle.
        const float inset = 0.1464f; // (1 - 1/sqrt 2) / 2
        const Rect source{ icon.width * inset, icon.height * inset, icon.width * (1.f - 2.f * inset), icon.height * (1.f - 2.f * inset) };
        m_gfx.image(icon, inner, inner_radius, WHITE.with_alpha(alpha), &source);
    } else if (settings_app) {
        // Without the firmware there is no icon of its own: green, with sliders.
        m_gfx.rounded_rect(inner, inner_radius, Color::hex(0x3cb21c, alpha), Color::hex(0x1f6e0c, alpha));
        draw_sliders_icon(cx, cy, side * 0.42f, WHITE.with_alpha(alpha));
    } else if (icon) {
        m_look.frost(inner, inner_radius, alpha); // an icon's clear parts show glass
        m_gfx.image(icon, inner, inner_radius, WHITE.with_alpha(alpha));
    }
    // The glossy shine across its top, inset as the bubbles' is (the Store's icon
    // draws its own); flat icons have none.
    if (!m_look.theme().flat_icons && !store_app)
        m_gfx.rounded_rect({ inner.x + inner.w * 0.12f, inner.y + inner.h * 0.04f, inner.w * 0.76f, inner.h * 0.42f }, inner_radius * 0.8f,
            { 1, 1, 1, 0.34f * alpha }, { 1, 1, 1, 0.f });
    m_gfx.rounded_outline(r, radius, 1.4f + 1.4f * focus, { 1, 1, 1, (0.4f + 0.5f * focus) * alpha });
    if (focus > 0.01f)
        m_look.focus_outline(r, radius, focus * alpha);
}

void Frontend::draw_spinner(float cx, float cy, float radius, float alpha) {
    constexpr int DOTS = 24;
    const float head = std::fmod(m_time / 1.4f, 1.f);
    for (int i = 0; i < DOTS; i++) {
        const float f = static_cast<float>(i) / DOTS;
        float behind = head - f;
        if (behind < 0.f)
            behind += 1.f;
        const float glow = std::pow(1.f - behind, 3.f);
        if (glow < 0.03f)
            continue;
        const float angle = f * 6.2831853f - 1.5707963f;
        const float size = lerp(2.5f, 6.f, glow);
        m_gfx.rounded_rect(Rect::centered(cx + std::cos(angle) * radius, cy + std::sin(angle) * radius, size, size), size * 0.5f,
            accent().light.with_alpha(glow * alpha));
    }
}
void Frontend::draw_home(float live_amount) {
    // Opening a LiveArea or a folder zooms into its bubble.
    const float tab = m_tab_t, folder = ease_out(m_folder_t);
    if (folder < 1.f) {
        const Spot into = icon_spot(m_folder >= 0 ? m_folder : m_focus);
        m_gfx.set_transform({ 1.f + 0.45f * std::max(live_amount, folder), into.x, into.y, -tab * SCREEN_W, 0,
            (1.f - live_amount) * (1.f - folder) * (1.f - 0.4f * clamp01(tab)) });
        draw_icons(m_home, g_grid, home_scroll(), true);
        m_gfx.reset_transform();
    }
    if (m_folder >= 0)
        draw_folder(live_amount);
    if (m_moving.t > 0.f)
        draw_new_folder();
    draw_header((1.f - live_amount) * (1.f - clamp01(std::fabs(tab) * 1.6f)) * ease_out(intro_at(0.35f, 0.45f)));
    draw_held_icon();
}

void Frontend::draw_header(float alpha) {
    if (alpha <= 0.f)
        return;
    const float mix = ease_out(m_header_mix);
    // In a Vita theme's colour for the words on this page; dark words have a light
    // shadow under them.
    const Color ink = home_ink();
    const bool dark_ink = 0.2126f * ink.r + 0.7152f * ink.g + 0.0722f * ink.b < 0.45f;
    const auto text_shadowed = [&](const std::string &text, float x, float y, float size, Color color, Align align, bool bold = false, float max_width = 0) {
        if (!dark_ink)
            return this->text_shadowed(text, x, y, size, color, align, bold, max_width);
        m_fonts.draw(text, x, y + 1.5f, size, { 1, 1, 1, 0.45f * color.a }, align, bold, max_width);
        m_fonts.draw(text, x, y, size, color, align, bold, max_width);
    };
    const auto name = [&](int app, float a, float dy) {
        if (app < 0 || app >= app_count() || a <= 0.01f)
            return;
        const AppInfo &info = m_apps[app];
        if (info.folder && m_folder_open)
            return; // its name is at the top
        text_shadowed(info.title, HEADER_X, HEADER_Y + dy, 30.f, ink.with_alpha(a), Align::left, true, 820.f);
        if (info.store_app) {
            const int updates = store_updates();
            const std::string line = updates > 0 ? m_lang(updates == 1 ? "{} update" : "{} updates", std::to_string(updates)) + "  \u00B7  "
                    + std::string(m_lang("Vita ports from GitHub"))
                                                 : std::string("Vita ports from GitHub");
            text_shadowed(line, HEADER_X, HEADER_Y + 28.f + dy, 17.f, ink.with_alpha(0.58f * a), Align::left);
            return;
        }
        if (info.settings_app)
            return;
        if (info.folder) {
            std::string names;
            for (const int inside : info.inside)
                names += (names.empty() ? "" : ", ") + std::string(m_lang(m_apps[inside].title));
            // More than the line holds goes by, again and again, after a moment to read its start.
            const float room = SCREEN_W - HEADER_X * 2.f, lap = m_fonts.measure(names, 17.f) + 70.f;
            const bool scrolls = lap - 70.f > room;
            const float speed = 60.f, rest = 1.5f;
            const float from = scrolls ? HEADER_X - std::max(0.f, std::fmod(m_header_time, rest + lap / speed) - rest) * speed : HEADER_X;
            const Rect line{ HEADER_X, HEADER_Y + 8.f, room, 32.f };
            m_gfx.set_clip(scrolls ? &line : nullptr);
            for (float x = from; x < HEADER_X + (scrolls ? room : 1.f); x += lap)
                text_shadowed(names, x, HEADER_Y + 28.f + dy, 17.f, ink.with_alpha(0.58f * a), Align::left);
            m_gfx.set_clip(nullptr);
            return;
        }
        std::string detail = info.title_id;
        if (!info.version.empty())
            detail += "   " + info.version;
        text_shadowed(detail, HEADER_X, HEADER_Y + 28.f + dy, 17.f, ink.with_alpha(0.58f * a), Align::left);
        const float status_x = HEADER_X + m_fonts.measure(detail, 17.f) + 18.f;
        draw_status_line(info.title_id, status_x, HEADER_Y + 28.f + dy, 17.f, a, true, HEADER_X + 820.f - status_x);
    };
    if (m_moving.t > 0.f) {
        const float a = alpha * m_moving.t;
        text_shadowed("Move icons", HEADER_X, HEADER_Y, 30.f, ink.with_alpha(a), Align::left, true, 820.f);
        text_shadowed("Drag an icon to a new place or onto a folder. Tap an empty spot when you're done.", HEADER_X, HEADER_Y + 28.f, 17.f,
            ink.with_alpha(0.7f * a), Align::left, false, SCREEN_W - HEADER_X * 2.f);
        alpha *= 1.f - m_moving.t;
    }
    name(m_header_old, alpha * (1.f - mix), -5.f * mix);
    name(m_header_app, alpha * mix, 5.f * (1.f - mix));
}

float Frontend::draw_compat(const std::string &title_id, float x, float baseline, float size, float alpha, bool shadow) {
    const auto it = m_library.compat.find(title_id);
    if (it == m_library.compat.end() || alpha <= 0.f)
        return 0.f;
    const Color color = compat_color(it->second).with_alpha(alpha);
    const float d = size * 0.55f;
    const float cy = baseline - m_fonts.cap_height(size) * 0.5f;
    if (shadow)
        m_gfx.rounded_rect(Rect::centered(x + d * 0.5f, cy + 2.f, d, d), d * 0.5f, SHADOW.with_alpha(alpha));
    m_gfx.rounded_rect(Rect::centered(x + d * 0.5f, cy, d, d), d * 0.5f, color);
    const std::string label = compat_label(it->second);
    if (shadow)
        m_fonts.draw(label, x + d + 7.f, baseline + 2.f, size, SHADOW.with_alpha(alpha), Align::left, true);
    return d + 7.f + m_fonts.draw(label, x + d + 7.f, baseline, size, color, Align::left, true);
}

// "● Playable", and "● Needs game files" after it for a Store port whose
// own files are not on the card yet; their width.
float Frontend::draw_status_line(const std::string &title_id, float x, float baseline, float size, float alpha, bool shadow, float max_w) {
    float w = draw_compat(title_id, x, baseline, size, alpha, shadow);
    // Vista's list's note for it, after its status, in the room there is.
    const auto note = m_library.compat_note.find(title_id);
    if (port_needing_files(title_id) < 0 || alpha <= 0.f) {
        if (note == m_library.compat_note.end() || alpha <= 0.f)
            return w;
        const float gap = w > 0.f ? 12.f : 0.f;
        const float room = max_w > 0.f ? max_w - w - gap : 0.f;
        if (max_w > 0.f && room < 60.f)
            return w;
        if (shadow)
            m_fonts.draw(note->second, x + w + gap, baseline + 2.f, size, SHADOW.with_alpha(alpha), Align::left, false, room);
        return w + gap + m_fonts.draw(note->second, x + w + gap, baseline, size, { 1, 1, 1, 0.56f * alpha }, Align::left, false, room);
    }
    if (w > 0.f)
        w += 14.f;
    const Color amber = Color::hex(0xffb347, alpha);
    const float d = size * 0.55f, cy = baseline - m_fonts.cap_height(size) * 0.5f;
    if (shadow)
        m_gfx.rounded_rect(Rect::centered(x + w + d * 0.5f, cy + 2.f, d, d), d * 0.5f, SHADOW.with_alpha(alpha));
    m_gfx.rounded_rect(Rect::centered(x + w + d * 0.5f, cy, d, d), d * 0.5f, amber);
    if (shadow)
        m_fonts.draw("Needs game files", x + w + d + 7.f, baseline + 2.f, size, SHADOW.with_alpha(alpha), Align::left, true);
    return w + d + 7.f + m_fonts.draw("Needs game files", x + w + d + 7.f, baseline, size, amber, Align::left, true);
}

void Frontend::draw_live(float live_amount) {
    if (m_live_app < 0)
        return;
    const Spot focus = icon_spot(m_live_app);
    const Rect panel = vita_rect(LIVEAREA_BACKGROUND_RECT);
    const float s = lerp(0.62f, 1.f, live_amount);
    const float dx = (focus.x - panel.cx()) * (1.f - live_amount) * 0.6f, dy = (focus.y - panel.cy()) * (1.f - live_amount) * 0.6f;
    m_gfx.set_transform({ s, panel.cx(), panel.cy(), dx, dy, live_amount });

    const float content = m_live_content;
    m_gfx.rounded_rect(panel, 16.f, { 0, 0, 0, 0.55f }, 34.f);
    m_gfx.rounded_rect(panel, 16.f, Color::hex(0x2b3747), Color::hex(0x141a23));
    if (m_live.background)
        m_gfx.image(m_live.background, panel, 16.f, { 1, 1, 1, content });
    if (m_apps[m_live_app].store_app)
        draw_store_live(panel, content);
    m_gfx.rounded_outline(panel, 16.f, 1.2f, { 1, 1, 1, 0.12f });

    const bool settings_live = m_apps[m_live_app].settings_app;
    for (const auto &frame : m_live.frames) {
        if (settings_live)
            break; // its own help card instead (the firmware's User's Guide has nothing to open here)
        if (frame.background)
            m_gfx.image(frame.background, vita_rect(frame.background_rect), 0, { 1, 1, 1, content });
        if (frame.image)
            m_gfx.image(frame.image, vita_rect(frame.image_rect), 0, { 1, 1, 1, content });
        if (!frame.lines.empty()) {
            const Rect block = vita_rect(frame.text_rect);
            const float size = frame.text_size * VITA;
            const float line = frame.line_height * VITA;
            const Align align = frame.text_align < 0 ? Align::left : frame.text_align > 0 ? Align::right : Align::center;
            const float x = frame.text_align < 0 ? block.x : frame.text_align > 0 ? block.x + block.w : block.cx();
            for (size_t i = 0; i < frame.lines.size(); i++) {
                const float baseline = block.y + line * (static_cast<float>(i) + 0.5f) + m_fonts.cap_height(size, frame.bold) * 0.5f;
                m_fonts.draw(frame.lines[i], x, baseline, size, frame.text_color.with_alpha(content), align, frame.bold, block.w);
            }
        }
    }

    // The game's bubble on the left edge.
    draw_bubble(m_icons[m_live_app], VITA_X + 37.f, 150.f, 66.f, 0.f, 1.f, m_apps[m_live_app].settings_app, m_apps[m_live_app].store_app);

    if (settings_live && m_mode != Mode::launching) {
        // Problems with Vista go to its Discord: a glass card, pressable.
        // (its words wrap as Ko-fi's do: one card's layout for both).
        const Rect card = help_card();
        const bool focused = m_live_focus == 2;
        if (focused)
            draw_glow_ring(card, 18.f, live_amount);
        if (!m_discord_icon_tried) {
            m_discord_icon_tried = true;
            if (const Image image = load_image(m_options.discord_icon))
                m_discord_icon = m_gfx.create_texture(image.width, image.height, image.rgba.data(), true);
        }
        draw_link_card(card, content, focused, "Report a problem", "Something not working? Tell us on Discord.", VISTA_DISCORD, false,
            &m_discord_icon);
        const bool support_focused = m_live_focus == 3;
        if (support_focused)
            draw_glow_ring(support_card(), 18.f, live_amount);
        draw_support_card(support_card(), content, support_focused, "Supporters get a special role on the Discord.");
    }

    const bool launching = m_mode == Mode::launching;
    // The game's settings, where the Vita puts a LiveArea's buttons: above the gate.
    if (has_settings_button()) {
        const Rect button = settings_button();
        const bool own = m_apps[m_live_app].own_settings;
        if (m_live_focus == 1 && !launching)
            draw_glow_ring(button, button.w * 0.5f, live_amount);
        m_gfx.rounded_rect(Rect::centered(button.cx(), button.cy() + 4.f, button.w * 0.92f, button.h * 0.92f), button.w * 0.46f, { 0, 0, 0, 0.45f }, 12.f);
        m_gfx.rounded_rect(button, button.w * 0.5f, Color::hex(0x2a3544, 0.95f), Color::hex(0x141a23, 0.95f));
        m_gfx.rounded_rect(Rect::centered(button.cx(), button.y + button.h * 0.26f, button.w * 0.7f, button.h * 0.3f), button.h * 0.15f,
            { 1, 1, 1, 0.16f }, { 1, 1, 1, 0.f });
        m_gfx.rounded_outline(button, button.w * 0.5f, 1.5f, own ? accent().color : Color{ 1, 1, 1, 0.4f });
        draw_sliders_icon(button.cx(), button.cy(), button.w * 0.42f, own ? accent().light : WHITE);
    }

    // The gate, which starts the game.
    if (!launching) {
        const Rect gate = vita_rect(m_live.gate_rect);
        const bool focused = m_live_focus == 0;
        const float p = pulse();
        m_gfx.rounded_rect(gate, 14.f, { 0, 0, 0, 0.5f }, 24.f);
        if (focused)
            m_gfx.rounded_rect(Rect::centered(gate.cx(), gate.cy(), gate.w + 8.f, gate.h + 8.f), 18.f, accent().color.with_alpha(0.25f + 0.25f * p), 22.f);
        if (m_apps[m_live_app].settings_app) {
            // The Settings app's gate: its toolbox and name on its own green, as the Store's.
            const Color g = m_settings_glyph ? m_settings_green : Color::hex(0x2f8f1a);
            m_gfx.rounded_rect(gate, 13.f, Color(std::min(g.r * 1.25f + 0.05f, 1.f), std::min(g.g * 1.25f + 0.05f, 1.f), std::min(g.b * 1.25f + 0.05f, 1.f), content),
                Color(g.r * 0.6f, g.g * 0.6f, g.b * 0.6f, content));
            m_gfx.rounded_rect({ gate.x, gate.y, gate.w, gate.h * 0.48f }, 13.f, { 1, 1, 1, 0.2f * content }, { 1, 1, 1, 0.f });
            const float icon_cx = gate.x + gate.w * 0.27f, icon_cy = gate.y + 70.f;
            if (m_settings_glyph) {
                const float w = 92.f, h = w * static_cast<float>(m_settings_glyph.height) / static_cast<float>(m_settings_glyph.width);
                m_gfx.image(m_settings_glyph, Rect::centered(icon_cx, icon_cy, w, h), 0.f, WHITE.with_alpha(content));
            } else {
                draw_sliders_icon(icon_cx, icon_cy, 60.f, WHITE.with_alpha(content));
            }
            m_fonts.draw("Settings", icon_cx + 58.f, icon_cy + m_fonts.cap_height(34.f, true) * 0.5f, 34.f, WHITE.with_alpha(content), Align::left, true,
                gate.x + gate.w - (icon_cx + 58.f) - 12.f);
        } else if (m_live.gate) {
            m_gfx.image(m_live.gate, gate, 13.f, { 1, 1, 1, content });
        } else {
            m_gfx.rounded_rect(gate, 13.f, Color::hex(0x323836), Color::hex(0x1f2423));
            if (m_apps[m_live_app].store_app) {
                // The Store's gate picture: its icon and name on its own blue.
                m_gfx.rounded_rect(gate, 13.f, Color::hex(0x3f9cff, content), Color::hex(0x0a3a9c, content));
                m_gfx.rounded_rect({ gate.x, gate.y, gate.w, gate.h * 0.48f }, 13.f, { 1, 1, 1, 0.2f * content }, { 1, 1, 1, 0.f });
                draw_store_icon(gate.x + gate.w * 0.3f, gate.y + 70.f, 84.f, content, true);
                m_fonts.draw("Store", gate.x + gate.w * 0.3f + 58.f, gate.y + 70.f + m_fonts.cap_height(36.f, true) * 0.5f, 36.f,
                    WHITE.with_alpha(content), Align::left, true);
            } else if (m_icons[m_live_app])
                m_gfx.image(m_icons[m_live_app], Rect::centered(gate.cx(), gate.y + 76.f, 104.f, 104.f), 0);
            else if (m_apps[m_live_app].settings_app)
                draw_sliders_icon(gate.cx(), gate.y + 74.f, 64.f, WHITE);
        }
        m_gfx.rounded_outline(gate, 13.f, 3.5f, { 1, 1, 1, focused ? 0.62f + 0.3f * p : 0.45f });
        const Rect start = Rect::centered(gate.cx(), gate.y + gate.h - 30.f, 150.f, 40.f);
        m_gfx.rounded_rect(start, 20.f, { 0, 0, 0, 0.4f }, 12.f);
        m_gfx.rounded_rect(start, 20.f, accent().color, accent().deep);
        m_gfx.rounded_rect(Rect::centered(start.cx(), start.y + 10.f, start.w - 16.f, 14.f), 7.f, { 1, 1, 1, 0.22f }, { 1, 1, 1, 0.f });
        m_fonts.draw(m_apps[m_live_app].settings_app || m_apps[m_live_app].store_app ? "Open" : "Start", start.cx(), start.cy() + m_fonts.cap_height(20.f, true) * 0.5f,
            20.f, WHITE, Align::center, true);
    }
    m_gfx.reset_transform();
}

void Frontend::draw_launch() {
    // The gate opens over the whole screen, then the game takes over.
    const float t = m_launch_t;
    const float grow = ease_in_out(t / 0.7f);
    const Rect gate = vita_rect(m_live.gate_rect);
    const Rect full{ 0, 0, SCREEN_W, SCREEN_H };
    const Rect r = lerp(gate, full, grow);
    const float radius = lerp(13.f, 0.f, grow);
    if (m_live.gate)
        m_gfx.image(m_live.gate, r, radius);
    else {
        m_gfx.rounded_rect(r, radius, Color::hex(0x323836), Color::hex(0x1f2423));
        if (m_icons[m_live_app])
            m_gfx.image(m_icons[m_live_app], Rect::centered(r.cx(), r.cy(), 104.f * (1 + grow), 104.f * (1 + grow)), 0);
    }
    const float dark = clamp01((t - 0.55f) / 0.4f);
    m_gfx.rect(full, { 0, 0, 0, dark }, { 0, 0, 0, dark });
}

void Frontend::draw_settings() {
    // The Settings app opens over the focused game's blurred picture: a glass
    // card of rows, and the choices in a glass panel from the right.
    const float t = ease_out(m_settings.t);
    // The game's page: its blurred picture over what was on screen.
    draw_background(t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.15f * t }, { 0, 0, 0, 0.3f * t });
    m_gfx.set_transform({ lerp(0.97f, 1.f, t), SCREEN_W * 0.5f, SCREEN_H * 0.5f, 0, 0, t });

    const bool game = m_settings.app >= 0;
    const auto &pages = m_settings.scope.pages;
    const auto &picker = m_settings.picker;

    // Header: whose settings, and where in them.
    const int icon_app = game ? m_settings.app : 0;
    draw_bubble(m_icons[icon_app], CARD_X + 30.f, 92.f, 58.f, 0.f, 1.f, m_apps[icon_app].settings_app);
    const std::string owner = game ? m_apps[m_settings.app].title : std::string("Settings");
    if (m_settings.level == 0) {
        m_fonts.draw(owner, CARD_X + 76.f, 102.f, 30.f, WHITE, Align::left, true, CARD_W - 120.f);
    } else {
        const std::string &parent = m_settings.level == 2 ? pages[m_settings.parent_page].title : owner;
        m_fonts.draw(parent, CARD_X + 76.f, 80.f, 17.f, TEXT_DIM, Align::left, false, CARD_W - 120.f);
        m_fonts.draw(pages[m_settings.page].title, CARD_X + 76.f, 112.f, 28.f, WHITE, Align::left, true, CARD_W - 120.f);
    }

    if (on_update_page()) {
        draw_update_page();
        m_gfx.reset_transform();
        return;
    }

    // The card fits its rows, up to the bottom bar.
    const int rows = settings_rows();
    const std::vector<int> top = top_settings_pages();
    const std::vector<int> shown = shown_settings();
    const float card_bottom = std::min(CARD_BOTTOM, LIST_Y + rows * ROW_H + 8.f);
    const Rect card{ CARD_X, CARD_Y, CARD_W, card_bottom - CARD_Y };
    draw_glass(card, 20.f, 1.f);

    // Rows: a name on the left, its value (or the way in) on the right.
    const Rect view{ CARD_X, LIST_Y, CARD_W, LIST_BOTTOM - LIST_Y };
    m_gfx.set_clip(&view);
    const float label_size = 21.f, value_size = 19.f;
    for (int i = 0; i < rows; i++) {
        const float y = LIST_Y + i * ROW_H - m_settings.scroll;
        if (y + ROW_H < view.y || y > view.y + view.h)
            continue;
        const float mid = y + ROW_H * 0.5f;
        std::string label, value;
        int toggle = -1; // an off/on setting: 0 off, 1 on
        bool differs = false, arrow = false, locked = false, status = false;
        int badge = 0;
        if (m_settings.level == 0) {
            if (game && i == 0) {
                label = "Settings to use";
                value = m_settings.scope.own ? "This game's" : "Global";
                differs = m_settings.scope.own;
            } else {
                const SettingsPage &page = pages[top[i - (game ? 1 : 0)]];
                label = page.title;
                arrow = true;
                if (page.screen == "update") {
                    // This Vista's version, or that a newer one waits.
                    value = m_update.newer ? std::string("Update available") : m_update.version;
                    badge = update_badges();
                }
            }
        } else {
            const Setting &setting = pages[m_settings.page].settings[shown[i]];
            label = setting.label;
            locked = !setting.locked.empty();
            status = setting.status;
            if (!setting.subpage.empty()) {
                arrow = true;
                if (game) {
                    const int sub = find_settings_page(setting.subpage);
                    if (sub >= 0) {
                        for (const Setting &s : pages[sub].settings)
                            if (s.locked.empty() && !s.status && s.global >= 0 && s.value != s.global) {
                                differs = true;
                                break;
                            }
                    }
                }
            } else if (is_switch(setting))
                toggle = switch_on(setting) ? 1 : 0;
            else if (!setting.choices.empty())
                value = setting.choices[std::clamp<size_t>(setting.value, 0, setting.choices.size() - 1)].label;
            if (setting.subpage.empty())
                differs = game && !locked && !status && setting.global >= 0 && setting.value != setting.global;
        }
        const bool selected = i == m_settings.row && !picker.open;
        if (selected)
            draw_row_highlight({ CARD_X + 10.f, y + 3.f, CARD_W - 20.f, ROW_H - 6.f }, 1.f);
        else if (i > 0)
            m_gfx.rect({ CARD_X + 28.f, y, CARD_W - 56.f, 1.f }, SEPARATOR, SEPARATOR);
        if (differs)
            m_gfx.rounded_rect(Rect::centered(CARD_X + 30.f, mid, 7.f, 7.f), 3.5f, accent().color);
        m_fonts.draw(label, CARD_X + 44.f, mid + m_fonts.cap_height(label_size) * 0.5f, label_size,
            (locked && !status) ? Color{ 1, 1, 1, 0.35f } : selected ? WHITE : Color{ 1, 1, 1, 0.88f }, Align::left, false, CARD_W * 0.55f);
        const float right = CARD_X + CARD_W - 36.f;
        if (toggle >= 0) {
            // Off or on: a switch, lit with the accent when on.
            const Rect track{ right - 54.f, mid - 15.f, 54.f, 30.f };
            const float there = locked ? 0.4f : 1.f;
            m_gfx.rounded_rect(track, 15.f, toggle ? accent().color : Color{ 1, 1, 1, 0.2f * there }, toggle ? accent().deep : Color{ 1, 1, 1, 0.14f * there });
            if (differs)
                m_gfx.rounded_outline(track, 15.f, 1.5f, accent().light);
            const Rect knob = Rect::centered(toggle ? track.x + track.w - 15.f : track.x + 15.f, track.cy(), 24.f, 24.f);
            m_gfx.rounded_rect({ knob.x, knob.y + 2.f, knob.w, knob.h }, 12.f, { 0, 0, 0, 0.3f * there }, 4.f);
            m_gfx.rounded_rect(knob, 12.f, WHITE.with_alpha(there), Color{ 0.88f, 0.9f, 0.94f, there });
        } else if (arrow) {
            draw_chevron(right - 4.f, mid, 16.f, 0, TEXT_DIM);
            float value_x = right - 30.f;
            if (!value.empty())
                value_x -= m_fonts.draw(value, value_x, mid + m_fonts.cap_height(value_size) * 0.5f, value_size,
                               selected ? Color{ 1, 1, 1, 0.9f } : TEXT_DIM, Align::right, false, CARD_W * 0.38f) + 14.f;
            if (badge > 0)
                draw_count_badge(badge, value_x - 12.f, mid, 1.f);
        } else if (!value.empty()) {
            Color value_color = differs ? accent().light : (selected ? Color{ 1, 1, 1, 0.9f } : TEXT_DIM);
            if (status)
                value_color = value == "Installed" ? Color{ 0.47f, 0.86f, 0.47f, 1.f } : Color{ 0.92f, 0.49f, 0.45f, 1.f };
            m_fonts.draw(value, right, mid + m_fonts.cap_height(value_size) * 0.5f, value_size,
                value_color, Align::right, differs, CARD_W * 0.38f);
        }
    }
    m_gfx.set_clip(nullptr);
    const float content = rows * ROW_H;
    if (content > view.h) {
        const float bar_h = std::max(40.f, view.h * view.h / content);
        const float bar_y = view.y + (view.h - bar_h) * clamp01(m_settings.scroll / (content - view.h));
        m_gfx.rounded_rect({ CARD_X + CARD_W - 12.f, bar_y, 4.f, bar_h }, 2.f, { 1, 1, 1, 0.22f });
    }

    // The choices, in a panel from the right; the current one has a check mark.
    if (picker.t > 0.f) {
        const float pt = ease_out(picker.t);
        m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.3f * pt }, { 0, 0, 0, 0.3f * pt });
        std::vector<std::string> labels;
        int current = 0;
        std::string heading;
        if (m_settings.level == 0) {
            labels = { "Global settings", "This game's settings" };
            current = m_settings.scope.own ? 1 : 0;
            heading = "Settings to use";
        } else if (const Setting *const setting = focused_setting()) {
            for (const SettingChoice &choice : setting->choices)
                labels.push_back(choice.label);
            current = setting->value;
            heading = setting->label;
        }
        m_gfx.set_transform({ 1.f, 0, 0, (1.f - pt) * 120.f, 0, pt * t });
        const Rect panel{ PANEL_X, PANEL_Y, PANEL_W, PANEL_BOTTOM - PANEL_Y };
        m_look.glass(panel, 24.f, 1.f, 0.66f);
        m_fonts.draw(heading, panel.x + 30.f, panel.y + 48.f, 22.f, WHITE, Align::left, true, panel.w - 60.f);
        m_gfx.rect({ panel.x + 20.f, PANEL_LIST_Y - 10.f, panel.w - 40.f, 1.f }, SEPARATOR, SEPARATOR);
        const Rect panel_view{ panel.x, PANEL_LIST_Y - 6.f, panel.w, PANEL_BOTTOM - 8.f - PANEL_LIST_Y + 6.f };
        m_gfx.set_clip(&panel_view);
        for (size_t i = 0; i < labels.size(); i++) {
            const float y = PANEL_LIST_Y + i * PANEL_ROW_H - picker.scroll;
            if (y + PANEL_ROW_H < panel_view.y || y > panel_view.y + panel_view.h)
                continue;
            const float mid = y + PANEL_ROW_H * 0.5f;
            if (static_cast<int>(i) == picker.choice)
                draw_row_highlight({ panel.x + 10.f, y + 2.f, panel.w - 20.f, PANEL_ROW_H - 4.f }, 1.f);
            const bool on = static_cast<int>(i) == current;
            if (on)
                draw_check(panel.x + 40.f, mid, 22.f, accent().light);
            m_fonts.draw(labels[i], panel.x + 66.f, mid + m_fonts.cap_height(20.f) * 0.5f, 20.f, on ? WHITE : Color{ 1, 1, 1, 0.82f },
                Align::left, on, panel.w - 90.f);
        }
        m_gfx.set_clip(nullptr);
    }
    m_gfx.reset_transform();
}

void Frontend::draw_dialog() {
    // A message on glass over the dimmed screen, and OK.
    const float t = ease_out(m_dialog.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.45f * t }, { 0, 0, 0, 0.45f * t });
    const bool qr = !m_dialog.link.empty();
    const float w = qr ? 800.f : 720.f, pad = 54.f;
    const float text_size = 21.f, line_h = 31.f;
    const std::vector<std::string> lines = wrap(m_dialog.text, text_size, qr ? w - 2.f * pad - QR_SIDE - QR_GAP : w - 110.f);
    const float body = qr ? text_with_qr(0, 0, w - 2.f * pad, lines, text_size, line_h, WHITE, m_dialog.link, m_dialog.shown, false) : 0.f;
    const float title_h = m_dialog.title.empty() ? 0.f : 40.f; // the title's baseline at 58, the body 26 under it
    const float h = qr ? 46.f + title_h + body + 36.f + 50.f + 34.f : 58.f + lines.size() * line_h + 32.f + 50.f + 34.f;
    const Rect card = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f - 10.f, w, h);
    m_gfx.set_transform({ lerp(0.94f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
    m_look.glass(card, 28.f, 1.f, 0.62f);
    float y = card.y + 58.f;
    if (qr && !m_dialog.title.empty())
        m_fonts.draw(m_dialog.title, card.cx(), y, 25.f, WHITE, Align::center, true, w - 80.f);
    if (qr)
        text_with_qr(card.x + pad, card.y + 46.f + title_h, w - 2.f * pad, lines, text_size, line_h, WHITE, m_dialog.link, m_dialog.shown, true);
    else
        for (const std::string &line : lines) {
            m_fonts.draw(line, card.cx(), y + m_fonts.cap_height(text_size) * 0.5f, text_size, WHITE, Align::center);
            y += line_h;
        }
    const Rect ok = Rect::centered(card.cx(), card.y + card.h - 34.f - 25.f, 220.f, 50.f);
    m_look.focus_ring(ok, 25.f, t);
    m_look.pill(ok, "OK", 'A', true, false, 1.f);
    m_gfx.reset_transform();
}

// ---------------------------------------------------------------------------
// Store

int Frontend::tab_at(float x, float y) const {
    const std::vector<Rect> &rects = m_look.tab_rects();
    for (size_t i = 0; i < rects.size(); i++)
        if (inside(rects[i], x, y))
            return static_cast<int>(i);
    return -1;
}

#include "fe_shop.inc"

// ---------------------------------------------------------------------------
// File Explorer (SD, USB, SMB) and Library scan folders

#include "fe_explorer.inc"

// ---------------------------------------------------------------------------
// Software Update

#include "fe_update.inc"

// ---------------------------------------------------------------------------
// Setup

// The name's card plays for this long.
constexpr float VISTA_CARD_SECONDS = 4.2f; // then Continue comes up

// The Vita's languages in their own words, as a Vita lists them, by
// SceSystemParamLang code.
struct SetupLanguage {
    int code;
    const char *name;
};
constexpr SetupLanguage SETUP_LANGUAGES[] = { { 1, "English (US)" }, { 18, "English (UK)" }, { 2, "Fran\u00E7ais" }, { 4, "Deutsch" },
    { 3, "Espa\u00F1ol" }, { 5, "Italiano" }, { 6, "Nederlands" }, { 7, "Portugu\u00EAs" }, { 17, "Portugu\u00EAs (Brasil)" },
    { 8, "\u0420\u0443\u0441\u0441\u043A\u0438\u0439" }, { 16, "Polski" }, { 19, "T\u00FCrk\u00E7e" }, { 12, "Suomi" }, { 13, "Svenska" },
    { 14, "Dansk" }, { 15, "Norsk" }, { 0, "\u65E5\u672C\u8A9E" }, { 9, "\uD55C\uAD6D\uC5B4" }, { 11, "\u7B80\u4F53\u4E2D\u6587" },
    { 10, "\u7E41\u9AD4\u4E2D\u6587" } };

void Frontend::open_setup(bool over_screen) {
    close_setup();
    m_setup = {};
    m_setup.open = true;
    m_setup_shown = true;
    m_setup.from_settings = over_screen;
    if (over_screen) {
        // Its making takes a moment (the wallpapers' tiles, the icons, Vita3K-nx's
        // folder on the card): done once the screen has gone, so nothing stands
        // frozen on it, and the long frame does not skip its coming in.
        m_setup.cover = 0.f;
        m_setup.prepare_pending = true;
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::page);
        return;
    }
    prepare_setup();
}

void Frontend::prepare_setup() {
    // Each part timed for the log: from Settings, it opened on a frozen screen.
    double mark = m_host.seconds();
    const auto took = [&] {
        const double now = m_host.seconds();
        const int ms = static_cast<int>((now - mark) * 1000.0 + 0.5);
        mark = now;
        return ms;
    };
    m_setup.theme = m_look.theme();
    // The name's card has its own music; the home screen's waits for it.
    m_mixer.set_music(false);
    m_setup.intro_pending = m_setup.theme.music || m_host.sounds_enabled();
    m_setup.language = m_host.system_language();
    m_lang.load(m_options.lang_dirs, m_setup.language);
    live_language_changed();
    const int language_ms = took();
    // Small copies of the home screen's own wallpapers for their tiles.
    for (const std::string &name : builtin_wallpapers()) {
        const Image image = make_wallpaper(name, 192, 108);
        m_setup.wallpapers.push_back(m_gfx.create_texture(image.width, image.height, image.rgba.data(), true));
        m_setup.wallpaper_names.push_back(name);
    }
    const int wallpapers_ms = took();
    if (const Image icon = load_image(m_options.app_icon))
        m_setup.icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
    m_setup.kernel_ok = m_host.vita_layout();
    m_setup.atmosphere = m_host.atmosphere_version();
    const int system_ms = took();
    m_setup.nx = m_host.find_vita3k_nx();
    setup_nx_tiles();
    const int nx_ms = took();
    if (!m_setup.kernel_ok)
        if (const Image icon = load_image(m_options.xenosphere_icon))
            m_setup.kernel_icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
    load_step_icons();
    m_setup.loaded = true;
    setup_step(SETUP_VISTA);
    const int icons_ms = took();
    char line[200];
    std::snprintf(line, sizeof(line), "Setup made in %d ms: language %d, wallpapers %d, Vista's icon and the system %d, Vita3K-nx %d, icons %d",
        language_ms + wallpapers_ms + system_ms + nx_ms + icons_ms, language_ms, wallpapers_ms, system_ms, nx_ms, icons_ms);
    m_host.log(line);
}

// Each step's icon (switch32/setup_icons); the bring over's list shows the
// system software's and the compiler's too.
void Frontend::load_step_icons() {
    static const std::pair<int, const char *> STEP_ICONS[] = { { SETUP_SYSTEM, "system.png" }, { SETUP_COMPILER, "compiler.png" },
        { SETUP_NAME, "name.png" }, { SETUP_ART, "art.png" }, { SETUP_DONE, "done.png" } };
    if (m_options.setup_icons.empty())
        return;
    for (const auto &[step, file] : STEP_ICONS)
        if (!m_setup.step_icons[step])
            if (const Image icon = load_image(m_options.setup_icons + "/" + file))
                m_setup.step_icons[step] = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
}

// The bring over's list: a tile for each game, then for ux0:data, the system
// software and the shader compiler, all chosen to start with.
void Frontend::setup_nx_tiles() {
    const BringOver &nx = m_setup.nx;
    m_setup.nx_tiles.clear();
    m_setup.nx_scroll = 0.f;
    for (const BringOverTitle &t : nx.titles) {
        // What of it comes: "Game + saved data" (its update and add-ons come with
        // the game, unsaid).
        std::string what;
        const auto add = [&](bool has, const char *word) {
            if (has)
                what += (what.empty() ? "" : ", ") + std::string(m_lang(word));
        };
        add(t.game && t.save, "Game + saved data");
        add(t.game && !t.save, "Game");
        add(!t.game && t.update, "Update");
        add(!t.game && t.addons, "Add-ons");
        add(!t.game && t.save, "Saved data");
        if (what.empty()) {
            add(t.trophies > 0, "Trophies");
            add(t.trophies == 0 && t.licences, "Licences");
        }
        m_setup.nx_tiles.push_back({ t.title_id, t.name.empty() ? t.title_id : t.name, what, t.icon });
    }
    if (nx.data > 0)
        m_setup.nx_tiles.push_back({ BRING_OVER_DATA, "Homebrew data", "ux0:data" });
    if (nx.firmware)
        m_setup.nx_tiles.push_back({ BRING_OVER_FIRMWARE, "System software", "Firmware" });
    if (nx.compiler)
        m_setup.nx_tiles.push_back({ BRING_OVER_COMPILER, "Shader compiler", "libshacccg.suprx" });
    if (nx.any() && !m_setup.nx_icon && !m_options.setup_icons.empty())
        if (const Image icon = load_image(m_options.setup_icons + "/vita3k-nx.jpg"))
            m_setup.nx_icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
}

// From Settings: the bring over's step alone, over Settings.
void Frontend::open_bring_over(const BringOver &nx) {
    close_setup();
    m_setup = {};
    m_setup.open = true;
    m_setup.only_nx = true;
    m_setup.music_started = true; // the music plays on as it was
    m_setup.theme = m_look.theme();
    m_setup.language = m_host.system_language();
    m_setup.nx = nx;
    if (const Image icon = load_image(m_options.app_icon))
        m_setup.icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
    load_step_icons();
    setup_nx_tiles();
    m_setup.loaded = true;
    m_setup.step = SETUP_NX;
    setup_step(SETUP_NX);
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::page);
}

void Frontend::close_setup() {
    for (Texture &t : m_setup.wallpapers)
        m_gfx.destroy_texture(t);
    m_setup.wallpapers.clear();
    m_setup.wallpaper_names.clear();
    m_gfx.destroy_texture(m_setup.icon);
    m_setup.icon = {};
    m_gfx.destroy_texture(m_setup.kernel_icon);
    m_setup.kernel_icon = {};
    for (Texture &t : m_setup.step_icons) {
        m_gfx.destroy_texture(t);
        t = {};
    }
    m_gfx.destroy_texture(m_setup.nx_icon);
    m_setup.nx_icon = {};
    for (auto &tile : m_setup.nx_tiles) {
        m_gfx.destroy_texture(tile.icon);
        tile.icon = {};
        tile.icon_tried = false;
    }
    m_setup.loaded = false;
}

void Frontend::look_at_system_software() {
    m_setup.fw_installed = m_host.system_software_installed();
    m_setup.fw_waiting = m_host.system_software_waiting();
    m_setup.compiler = m_host.shader_compiler_installed();
}

void Frontend::setup_step(int step) {
    // Xenosphere's step shows only when it is missing, Vita3K-nx's only when it
    // has something to bring over.
    const int towards = step >= m_setup.step ? 1 : -1;
    while (step > 0 && step < SETUP_STEPS - 1 && setup_step_hidden(step))
        step += towards;
    step = std::clamp(step, 0, SETUP_STEPS - 1);
    m_setup.direction = step >= m_setup.step ? 1 : -1;
    m_setup.step = step;
    m_setup.slide = 0.f;
    m_setup.anim = 0.f;
    m_setup.error.clear();
    m_setup.controls.clear();
    look_at_system_software();
    // Where the A button starts: the thing to do on the step.
    const bool system_done = m_setup.fw_installed || m_setup.fw_waiting || m_setup.firmware_fetched || nx_brings(BRING_OVER_FIRMWARE);
    const bool compiler_done = m_setup.compiler || nx_brings(BRING_OVER_COMPILER);
    if ((step == SETUP_SYSTEM && !system_done) || (step == SETUP_COMPILER && !compiler_done))
        m_setup.online = m_host.online();
    if (step == SETUP_ART) {
        m_setup.key = m_host.preference("steamgriddb-key");
        m_setup.keys = m_host.find_steamgriddb_keys();
    }
    m_setup.focus_id = step == SETUP_SYSTEM && !system_done && m_setup.online           ? SC_DOWNLOAD
        : step == SETUP_COMPILER && !compiler_done && m_setup.online                     ? SC_DOWNLOAD
        : step == SETUP_LANGUAGE                                                          ? SC_LANGUAGE + m_setup.language
        : step == SETUP_KERNEL                                                            ? SC_KERNEL_PAGE
        : step == SETUP_NX                                                                ? SC_NX_TILE
        : step == SETUP_ART && m_setup.key.empty()                                        ? (m_setup.keys.empty() ? SC_KEY_TYPE : SC_KEY_FOUND)
                                                                                          : SC_NEXT;
}

void Frontend::setup_activate(int id) {
    if (m_setup.downloading >= 0 && id != SC_BACK)
        return; // waiting for the download
    const bool sound = m_host.sounds_enabled();
    if (id == SC_NEXT && m_setup.step == SETUP_VISTA && m_setup.anim < VISTA_CARD_SECONDS)
        return; // the card plays out first
    if (m_setup.only_nx && (id == SC_NEXT || id == SC_BACK)) {
        // From Settings: what is chosen comes over now, on the install screen
        // (Settings is saved first, as when it closes).
        m_setup.open = false;
        if (id == SC_NEXT && nx_chosen() > 0) {
            if (m_settings.open)
                close_settings();
            m_result = { Action::install, {}, bring_over_path(nx_left()) };
            m_done = true;
            if (sound)
                m_mixer.play(Sound::launch);
        } else if (sound) {
            m_mixer.play(Sound::back);
        }
        return;
    }
    if (id == SC_NEXT) {
        if (m_setup.step < SETUP_DONE) {
            setup_step(m_setup.step + 1);
            if (sound)
                m_mixer.play(Sound::page);
            return;
        }
        // Done: the choices are kept; downloaded system software installs now. Setup
        // ends on the home screen's bubbles, whatever it was opened from: Settings and
        // its LiveArea are put away behind it.
        m_host.set_system_language(m_setup.language);
        m_host.setup_finished(m_setup.theme);
        m_setup.open = false;
        if (m_setup.key_changed)
            m_host.scan_store(); // official art and icons, with the new key
        close_settings();
        m_settings.t = 0.f;
        if (m_mode != Mode::home) {
            m_mode = Mode::home;
            m_live_t = 0.f;
            free_live();
        }
        m_tab = 0;
        m_tab_t = 0.f;
        m_tab_v = 0.f;
        m_mixer.set_music(m_setup.theme.music);
        if (sound)
            m_mixer.play(Sound::launch);
        // Vita3K-nx's games come over on the install screen (and downloaded system
        // software installs after them, when none came over).
        if (nx_chosen() > 0) {
            m_result = { Action::install, {}, bring_over_path(nx_left()), false, true };
            m_done = true;
        } else if (m_setup.firmware_fetched || (!m_host.system_software_installed() && m_host.system_software_waiting())) {
            m_result = { Action::install, {}, {}, false, true };
            m_done = true;
        }
        return;
    }
    if (id == SC_BACK) {
        if (m_setup.downloading >= 0) {
            m_setup.cancelled = true;
            m_host.cancel_job();
        } else if (m_setup.step == 0 && m_setup.from_settings) {
            m_setup.open = false;
            m_lang.load(m_options.lang_dirs, m_host.system_language());
            live_language_changed();
            apply_theme();
            m_mixer.set_music(m_look.theme().music);
            if (sound)
                m_mixer.play(Sound::back);
        } else if (m_setup.step > 0) {
            setup_step(m_setup.step - 1);
            // Back on the name's card: it has played, so it stays at its end.
            if (m_setup.step == SETUP_VISTA) {
                m_setup.anim = VISTA_CARD_SECONDS + 10.f;
                m_setup.intro_pending = false;
            }
            if (sound)
                m_mixer.play(Sound::back);
        }
        return;
    }
    if (id == SC_RETRY) {
        m_setup.online = m_host.online();
        if (m_setup.online)
            m_setup.focus_id = SC_DOWNLOAD;
        if (sound)
            m_mixer.play(m_setup.online ? Sound::select : Sound::notice);
        return;
    }
    if (id >= SC_LANGUAGE && id < SC_LANGUAGE + 20) {
        // A language chosen: lit, and the card (and the rest of setup) in it at
        // once. Pressed again (or Continue), setup goes on.
        const int language = id - SC_LANGUAGE;
        if (language == m_setup.language) {
            setup_step(m_setup.step + 1);
            if (sound)
                m_mixer.play(Sound::page);
            return;
        }
        m_setup.language = language;
        m_lang.load(m_options.lang_dirs, language);
        live_language_changed();
        if (sound)
            m_mixer.play(Sound::select);
        return;
    }
    if (id >= SC_NX_TILE && id < SC_NX_TILE + static_cast<int>(m_setup.nx_tiles.size())) {
        auto &tile = m_setup.nx_tiles[id - SC_NX_TILE];
        tile.chosen = !tile.chosen;
        if (sound)
            m_mixer.play(tile.chosen ? Sound::select : Sound::back);
        return;
    }
    if (id == SC_NX_ALL) {
        // All, or (when all are) none.
        const bool all = nx_chosen() == static_cast<int>(m_setup.nx_tiles.size());
        for (auto &tile : m_setup.nx_tiles)
            tile.chosen = !all;
        if (sound)
            m_mixer.play(all ? Sound::back : Sound::select);
        return;
    }
    if (id == SC_KERNEL_PAGE) {
        m_setup.error.clear();
        open_xenosphere_page(true);
        if (sound)
            m_mixer.play(Sound::select);
        return;
    }
    if (id == SC_DOWNLOAD) {
        const Job job = m_setup.step == SETUP_SYSTEM ? Job::download_firmware : Job::download_compiler;
        m_setup.error.clear();
        if (!m_host.start_job(job, {})) {
            m_setup.error = "The download could not start.";
            return;
        }
        m_setup.downloading = m_setup.step;
        m_setup.progress = -1.f;
        if (sound)
            m_mixer.play(Sound::select);
        return;
    }
    if (id == SC_NAME) {
        std::string name = m_host.user_name();
        if (m_host.edit_text("Your name", name, 16) && !name.empty())
            m_host.set_user_name(name);
        return;
    }
    if (id == SC_KEY_TYPE || (id >= SC_KEY_FOUND && id < SC_KEY_FOUND + static_cast<int>(m_setup.keys.size()))) {
        // A key from another app's settings, or typed in: kept at once.
        std::string key = m_setup.key;
        if (id == SC_KEY_TYPE) {
            if (!m_host.edit_text("SteamGridDB API key", key, 64))
                return;
            key.erase(std::remove_if(key.begin(), key.end(), [](unsigned char c) { return std::isspace(c) != 0; }), key.end());
            if (key.empty())
                return;
        } else {
            key = m_setup.keys[id - SC_KEY_FOUND].key;
        }
        if (key != m_setup.key) {
            m_host.set_preference("steamgriddb-key", key);
            m_setup.key = key;
            m_setup.key_changed = true;
        }
        m_setup.focus_id = SC_NEXT;
        if (sound)
            m_mixer.play(Sound::select);
        return;
    }
    if (id == SC_ICONS || id == SC_ICONS + 1) {
        m_setup.theme.square_icons = id == SC_ICONS + 1;
    } else if (id >= SC_SIZE && id < SC_SIZE + 3) {
        m_setup.theme.icon_size = id - SC_SIZE;
    } else if (id == SC_STYLE || id == SC_STYLE + 1) {
        m_setup.theme.flat_icons = id == SC_STYLE + 1;
    } else if (id == SC_MUSIC) {
        m_setup.theme.music = !m_setup.theme.music;
    } else if (id >= SC_ACCENT && id < SC_ACCENT + 5) {
        static const char *const ACCENTS[] = { "aqua", "green", "violet", "amber", "rose" };
        m_setup.theme.accent = ACCENTS[id - SC_ACCENT];
    } else if (id >= SC_WALLPAPER && id < SC_WALLPAPER + static_cast<int>(m_setup.wallpaper_names.size())) {
        m_setup.theme.wallpaper = m_setup.wallpaper_names[id - SC_WALLPAPER];
    } else {
        return;
    }
    // The look changes as it is chosen.
    preview_theme(m_setup.theme);
    if (sound)
        m_mixer.play(Sound::select);
}

void Frontend::handle_setup(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (m_setup.t < 0.6f)
        return;
    // The name's card plays out before anything can be pressed.
    if (m_setup.step == SETUP_VISTA && m_setup.anim < VISTA_CARD_SECONDS)
        return;
    auto &controls = m_setup.controls;
    const auto index_of = [&](int id) {
        for (size_t i = 0; i < controls.size(); i++)
            if (controls[i].first == id)
                return static_cast<int>(i);
        return -1;
    };
    if (index_of(m_setup.focus_id) < 0 && !controls.empty())
        m_setup.focus_id = index_of(SC_NEXT) >= 0 ? SC_NEXT : controls.front().first;
    // The D-pad goes to the nearest control that way.
    const int dx = (repeated & BUTTON_LEFT) ? -1 : (repeated & BUTTON_RIGHT) ? 1 : 0;
    const int dy = (repeated & BUTTON_UP) ? -1 : (repeated & BUTTON_DOWN) ? 1 : 0;
    const int at = index_of(m_setup.focus_id);
    if ((dx || dy) && at >= 0) {
        const Rect &from = controls[at].second;
        int best = -1;
        float best_score = 1e9f;
        for (size_t i = 0; i < controls.size(); i++) {
            if (static_cast<int>(i) == at)
                continue;
            const Rect &r = controls[i].second;
            const float ox = r.cx() - from.cx(), oy = r.cy() - from.cy();
            const float along = dx ? ox * dx : oy * dy, across = dx ? std::fabs(oy) : std::fabs(ox);
            if (along <= 4.f)
                continue;
            const float score = along + across * 2.5f;
            if (score < best_score) {
                best_score = score;
                best = static_cast<int>(i);
            }
        }
        if (best >= 0) {
            m_setup.focus_id = controls[best].first;
            if (m_host.sounds_enabled())
                m_mixer.play(Sound::move);
        }
    }
    if (pressed & BUTTON_A)
        setup_activate(m_setup.focus_id);
    else if (pressed & BUTTON_B)
        setup_activate(SC_BACK);
    else if ((pressed & BUTTON_Y) && m_setup.step == SETUP_NX && !m_setup.nx_tiles.empty())
        setup_activate(SC_NX_ALL);
    else if (tapped(input))
        for (const auto &[id, rect] : controls)
            if (inside(rect, input.touch_x, input.touch_y)
                && (id < SC_NX_TILE || inside(m_setup.nx_view, input.touch_x, input.touch_y))) {
                m_setup.focus_id = id;
                setup_activate(id);
                break;
            }
}

void Frontend::draw_setup() {
    Setup &st = m_setup;
    const float a = ease_out(st.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.18f * a }, { 0, 0, 0, 0.28f * a });
    const Rect panel = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f + 6.f, 880.f, 580.f);
    m_gfx.set_transform({ lerp(0.96f, 1.f, a), panel.cx(), panel.cy(), 0, 0, a });
    m_look.glass(panel, 36.f, 1.f, 0.5f);
    st.controls.clear();
    const Accent &acc = accent();
    const float in = ease_out(st.slide);
    const float shift = (1.f - in) * 70.f * st.direction;
    const Color text_dim{ 1, 1, 1, 0.74f * in };

    // The name, first: the sun sets on a horizon, "vita2hos" folds into
    // "vista", and the word's entry comes up under it.
    if (st.step == SETUP_VISTA) {
        const float cx = panel.cx() + shift, hy = panel.y + 330.f, at = st.anim;
        const auto phase = [&](float start, float length) { return clamp01((at - start) / length); };
        // The sky warms as the sun goes down.
        const float sun_p = ease_in_out(phase(0.f, 1.8f));
        const float glow = in * (0.25f + 0.75f * sun_p);
        // With "The Vita, running on Horizon." the sunset's gold turns to the
        // accent's blue, as a logo settles into its colour.
        const float cool = ease_in_out(phase(2.95f, 1.0f));
        const auto warm_to_cool = [&](uint32_t warm, Color cold, float alpha) {
            const Color w = Color::hex(warm);
            return Color{ lerp(w.r, cold.r, cool), lerp(w.g, cold.g, cool), lerp(w.b, cold.b, cool), alpha };
        };
        Rect above{ panel.x, panel.y, panel.w, hy - panel.y };
        m_gfx.set_clip(&above);
        m_gfx.rounded_rect(Rect::centered(cx, hy, 520.f, 220.f), 110.f, warm_to_cool(0xff9a5a, acc.color, 0.10f * glow), 90.f);
        m_gfx.rounded_rect(Rect::centered(cx, hy, 220.f, 130.f), 65.f, warm_to_cool(0xffc27a, acc.light, 0.16f * glow), 50.f);
        // The sun, from high in the sky to half below the line.
        const float sun_y = lerp(hy - 128.f, hy + 6.f, sun_p), sun_r = 31.f;
        m_gfx.rounded_rect(Rect::centered(cx, sun_y, sun_r * 4.f, sun_r * 4.f), sun_r * 2.f, warm_to_cool(0xffb067, acc.light, 0.16f * in), 26.f);
        m_gfx.rounded_rect(Rect::centered(cx, sun_y, sun_r * 2.f, sun_r * 2.f), sun_r, warm_to_cool(0xffe7a3, acc.light, in),
            warm_to_cool(0xff8f5c, acc.color, in));
        m_gfx.set_clip(nullptr);
        // The horizon draws out from the middle, a line of light fading at its ends.
        const float half = 300.f * ease_out(phase(0.1f, 0.8f));
        for (int i = 0; i < 40 && half > 1.f; i++) {
            const float t0 = i / 40.f, t1 = (i + 1) / 40.f;
            const float fade = 1.f - std::pow(std::fabs(t0 * 2.f - 1.f), 1.6f);
            m_gfx.rect({ cx - half + t0 * half * 2.f, hy - 1.f, (t1 - t0) * half * 2.f + 0.5f, 2.f }, WHITE.with_alpha(0.85f * fade * in),
                WHITE.with_alpha(0.85f * fade * in));
        }
        // Its light on the water under the line.
        for (int k = 0; k < 5; k++) {
            const float w = (70.f - k * 12.f) * (0.6f + 0.4f * sun_p) * (1.f + 0.06f * std::sin(m_time * 2.2f + k));
            m_gfx.rounded_rect(Rect::centered(cx, hy + 9.f + k * 7.f, w, 2.f), 1.f, warm_to_cool(0xffc58a, acc.light, (0.34f - k * 0.06f) * glow));
        }
        // "vita2hos" comes in, then folds into "vista": the 2, h and o fall
        // away and the s slips in after the i.
        const char *const FROM = "vita2hos";
        const float size = 78.f;
        float from_x[8], to_x[8], from_w = 0.f, to_w = 0.f, adv[8];
        for (int k = 0; k < 8; k++) {
            adv[k] = m_fonts.measure(std::string(1, FROM[k]), size, true);
            from_w += adv[k];
        }
        static const int TO_INDEX[8] = { 0, 1, 3, 4, -1, -1, -1, 2 }; // where each letter goes in "vista"
        static const int VISTA[5] = { 0, 1, 7, 2, 3 }; // "vista" from the letters of "vita2hos"
        for (int k = 0; k < 5; k++)
            to_w += adv[VISTA[k]];
        float x = cx - from_w * 0.5f;
        for (int k = 0; k < 8; k++) {
            from_x[k] = x;
            x += adv[k];
        }
        x = cx - to_w * 0.5f;
        for (int k = 0; k < 5; k++) {
            to_x[VISTA[k]] = x;
            x += adv[VISTA[k]];
        }
        const float appear = ease_out(phase(0.6f, 0.6f)), fold = ease_in_out(phase(1.5f, 0.9f));
        const float word_y = panel.y + 150.f + (1.f - appear) * 10.f;
        for (int k = 0; k < 8; k++) {
            const bool stays = TO_INDEX[k] >= 0;
            const float lx = stays ? lerp(from_x[k], to_x[k], fold) : from_x[k] + (cx - from_x[k]) * 0.15f * fold;
            const float la = appear * (stays ? 1.f : 1.f - fold) * in;
            const float ly = word_y + (stays ? 0.f : fold * 14.f) - (k == 7 ? std::sin(fold * 3.14159f) * 58.f : 0.f);
            if (la > 0.01f)
                m_fonts.draw(std::string(1, FROM[k]), lx, ly, size, WHITE.with_alpha(la), Align::left, true);
        }
        // Then the entry: how it is said, what it means, and what it is here.
        const Color soft{ 1, 1, 1, 0.62f * in };
        const float said = ease_out(phase(2.3f, 0.6f)), means = ease_out(phase(2.55f, 0.6f)), here = ease_out(phase(2.95f, 0.65f));
        m_fonts.draw("vis\u00B7ta   \u2014   noun   \u2014   from the Italian word for \u201Csight\u201D", cx, panel.y + 196.f, 17.f,
            soft.with_alpha(soft.a * said), Align::center);
        m_fonts.draw("a view that reaches all the way to the horizon.", cx, panel.y + 248.f + (1.f - means) * 8.f, 23.f,
            { 1, 1, 1, 0.9f * in * means }, Align::center);
        m_fonts.draw("The Vita, running on Horizon.", cx, panel.y + 392.f + (1.f - here) * 8.f, 22.f, acc.light.with_alpha(in * here), Align::center,
            true);
        m_fonts.draw("Horizon is the Switch\u2019s own system.", cx, panel.y + 424.f + (1.f - here) * 8.f, 16.f, soft.with_alpha(soft.a * here),
            Align::center);
    }

    // Its words.
    std::string title, text;
    const bool fw_installed = st.fw_installed;
    const bool fw_ready = st.firmware_fetched || st.fw_waiting;
    const bool compiler = st.compiler;
    // Or chosen to come over from Vita3K-nx.
    const bool fw_coming = nx_brings(BRING_OVER_FIRMWARE), compiler_coming = nx_brings(BRING_OVER_COMPILER);
    switch (st.step) {
    case SETUP_VISTA:
        break; // drawn above
    case SETUP_LANGUAGE:
        title = "Language";
        text = "The language games use, as on a Vita set to it.";
        break;
    case SETUP_WELCOME:
        title = "Welcome to Vista";
        text = "PlayStation Vita games, running natively on your Switch. A few things to set up first; all of it can be changed later in Settings.";
        break;
    case SETUP_KERNEL:
        title = "Xenosphere";
        text = xenosphere_text(st.atmosphere);
        break;
    case SETUP_NX:
        title = "Bring your games over";
        text = st.only_nx ? "Choose what comes over from Vita3K-nx. It is moved, not copied: it takes a moment and no extra space."
                          : "Choose what comes over from Vita3K-nx when setup ends. It is moved, not copied: it takes a moment and no extra space.";
        break;
    case SETUP_SYSTEM:
        title = "PS Vita system software";
        text = fw_installed ? "Installed. Games have the Vita's system modules and fonts."
            : fw_ready      ? "Downloaded. It installs when setup ends."
            : fw_coming     ? "It comes over from Vita3K-nx when setup ends."
            : !st.online    ? "Games need the Vita's system software and fonts. Your Switch is not online, so it can come from a computer instead, or later."
                            : "Games need the Vita's system software and fonts. Vista can download them from PlayStation's own servers (about 320 MB); they install when setup ends.";
        break;
    case SETUP_COMPILER:
        title = "Shader compiler";
        text = compiler        ? "Installed. Homebrew made with vitaGL can compile its shaders."
            : compiler_coming ? "It comes over from Vita3K-nx when setup ends."
            : !st.online ? "Homebrew made with vitaGL compiles its shaders with Sony's compiler. Your Switch is not online: it can come from a computer, or later."
                         : "Homebrew made with vitaGL compiles its shaders with Sony's compiler. It comes from the PIB Configuration Tool on GitHub (2 MB).";
        break;
    case SETUP_NAME:
        title = "Your name";
        text = "Games show it on leaderboards and to friends: it is the Vita's online ID.";
        break;
    case SETUP_ART:
        title = "Game art";
        text = !st.key.empty() ? "Set. The Store shows each port\u2019s official art, and games can get HOME menu icons from SteamGridDB."
                               : "Official art in the Store and icons for the HOME menu come from SteamGridDB, with a free key of your own "
                                 "(steamgriddb.com \u203A Preferences \u203A API).";
        break;
    case SETUP_LOOK:
        title = "Make it yours";
        text = "Pick a wallpaper, a colour, music and how the games sit.";
        break;
    default:
        title = "All set";
        text = fw_ready && !fw_installed ? "The system software installs now. Then put games in switch/vista/install on the SD card: they show up in the Library, ready to install."
                                        : m_host.shortcuts_available()
            ? "Put games in switch/vista/install on the SD card: they show up in the Library (R), ready to install. Press X on a game to put it on the HOME Menu."
            : "Put games in switch/vista/install on the SD card: they show up in the Library (R), ready to install.";
        if ((!fw_installed && !fw_ready && !fw_coming) || (!compiler && !compiler_coming) || st.key.empty())
            text += " What was left for later is in Settings \u203A System \u203A Setup.";
        break;
    }
    // No internet: the step says what to put on the SD card instead.
    const bool to_download = (st.step == SETUP_SYSTEM && !fw_installed && !fw_ready && !fw_coming) || (st.step == SETUP_COMPILER && !compiler && !compiler_coming);
    const bool from_computer = to_download && !st.online && st.downloading != st.step;
    // Long words (in some languages) are smaller or go up, so that what is under them stays clear.
    const bool no_badge = st.step == SETUP_LANGUAGE || st.step == SETUP_LOOK; // its controls need the room
    float words_size = 19.f, line_h = 29.f;
    std::vector<std::string> lines = wrap(text, words_size, panel.w - 170.f);
    if (st.step == SETUP_KERNEL && lines.size() > 4) {
        words_size = 17.f;
        line_h = 25.f;
        lines = wrap(text, words_size, panel.w - 130.f);
    }
    const float extra_lines = std::max(0.f, static_cast<float>(lines.size()) - (no_badge ? 1.f : 3.f));
    const float words_up = no_badge ? (st.step == SETUP_LOOK ? 88.f : 82.f) + std::min(extra_lines * line_h, 58.f) : st.step == SETUP_NX ? 14.f : from_computer ? 24.f : std::min(extra_lines * 8.f, 24.f);

    // The step's badge: its icon, as the HOME menu shows an app's (Vista's own on
    // the welcome card, Xenosphere's on its card), else a glossy disc of the
    // accent with its sign. Vita3K-nx's step shows the way from its icon to Vista's.
    const float bx = panel.cx() + shift, by = panel.y + (st.step == SETUP_NX ? 80.f : 92.f - words_up), br = 44.f;
    const Texture *tile = st.step == SETUP_WELCOME && st.icon ? &st.icon
        : st.step == SETUP_KERNEL && st.kernel_icon            ? &st.kernel_icon
        : st.step_icons[st.step]                                ? &st.step_icons[st.step]
                                                               : nullptr;
    const auto app_tile = [&](const Texture &texture, float cx, float cy, float side) {
        const float radius = side * 0.22f;
        m_gfx.rounded_rect(Rect::centered(cx, cy + 5.f, side, side), radius, { 0, 0, 0, 0.3f * in }, 10.f);
        m_gfx.image(texture, Rect::centered(cx, cy, side, side), radius, WHITE.with_alpha(in));
    };
    if (st.step == SETUP_NX && st.nx_icon && st.icon) {
        const float side = 84.f, apart = 100.f;
        app_tile(st.nx_icon, bx - apart, by, side);
        app_tile(st.icon, bx + apart, by, side);
        // Three chevrons between them, lit one after another, left to right.
        for (int k = 0; k < 3; k++) {
            const float phase = std::fmod(std::max(0.f, m_time * 1.2f - k * 0.2f), 1.f);
            const float lit = 0.3f + 0.7f * std::max(0.f, std::sin(phase * 3.14159f));
            const float cx = bx - 22.f + k * 22.f;
            const Color c = WHITE.with_alpha(in * lit);
            m_gfx.segment(cx - 5.f, by - 10.f, cx + 5.f, by, 4.f, c);
            m_gfx.segment(cx + 5.f, by, cx - 5.f, by + 10.f, 4.f, c);
        }
    } else if (tile) {
        app_tile(*tile, bx, by, br * 2.f + 8.f);
    } else if (st.step != SETUP_VISTA && st.step != SETUP_LANGUAGE && st.step != SETUP_LOOK) {
    m_gfx.rounded_rect(Rect::centered(bx, by + 4.f, br * 2.f, br * 2.f), br, { 0, 0, 0, 0.25f * in }, 8.f);
    m_gfx.rounded_rect(Rect::centered(bx, by, br * 2.f, br * 2.f), br, acc.light.with_alpha(in), acc.deep.with_alpha(in));
    m_gfx.rounded_rect({ bx - br * 0.72f, by - br * 0.86f, br * 1.44f, br * 0.8f }, br * 0.4f, { 1, 1, 1, 0.32f * in }, { 1, 1, 1, 0.f });
    const Color mark = WHITE.with_alpha(in);
    switch (st.step) {
    case SETUP_LANGUAGE: // a globe
        m_gfx.rounded_outline(Rect::centered(bx, by, 42.f, 42.f), 21.f, 3.5f, mark);
        m_gfx.rounded_outline(Rect::centered(bx, by, 18.f, 42.f), 9.f, 3.f, mark);
        m_gfx.segment(bx - 20.f, by, bx + 20.f, by, 3.f, mark);
        break;
    case SETUP_WELCOME: // a bubble
        m_gfx.rounded_outline(Rect::centered(bx, by, 40.f, 40.f), 20.f, 4.f, mark);
        m_gfx.rounded_rect(Rect::centered(bx - 7.f, by - 7.f, 9.f, 9.f), 4.5f, mark);
        break;
    case SETUP_NX: // something coming in: an arrow into a tray
        m_gfx.segment(bx, by - 21.f, bx, by + 3.f, 4.f, mark);
        m_gfx.segment(bx - 10.f, by - 7.f, bx, by + 3.f, 4.f, mark);
        m_gfx.segment(bx + 10.f, by - 7.f, bx, by + 3.f, 4.f, mark);
        m_gfx.segment(bx - 20.f, by + 4.f, bx - 20.f, by + 19.f, 4.f, mark);
        m_gfx.segment(bx + 20.f, by + 4.f, bx + 20.f, by + 19.f, 4.f, mark);
        m_gfx.segment(bx - 20.f, by + 19.f, bx + 20.f, by + 19.f, 4.f, mark);
        break;
    case SETUP_KERNEL: // three layers: the system Vista stands on
        for (int layer = 0; layer < 3; layer++)
            m_gfx.rounded_rect(Rect::centered(bx, by - 12.f + layer * 12.f, 40.f - layer * 0.f, 8.f), 4.f, mark.with_alpha(mark.a * (1.f - layer * 0.25f)));
        break;
    case SETUP_SYSTEM: // a chip
        m_gfx.rounded_outline(Rect::centered(bx, by, 38.f, 38.f), 7.f, 4.f, mark);
        m_gfx.rounded_rect(Rect::centered(bx, by, 14.f, 14.f), 3.f, mark);
        break;
    case SETUP_COMPILER: // a gear's worth of brackets
        m_fonts.draw("{ }", bx, by + m_fonts.cap_height(30.f, true) * 0.5f, 30.f, mark, Align::center, true);
        break;
    case SETUP_NAME: // a person
        m_gfx.rounded_rect(Rect::centered(bx, by - 9.f, 20.f, 20.f), 10.f, mark);
        m_gfx.rounded_rect({ bx - 17.f, by + 5.f, 34.f, 18.f }, 9.f, mark);
        break;
    case SETUP_ART: // a picture: its frame, a sun and a hill
        m_gfx.rounded_outline(Rect::centered(bx, by, 44.f, 34.f), 6.f, 3.5f, mark);
        m_gfx.rounded_rect(Rect::centered(bx + 9.f, by - 6.f, 8.f, 8.f), 4.f, mark);
        m_gfx.segment(bx - 15.f, by + 10.f, bx - 4.f, by - 1.f, 3.5f, mark);
        m_gfx.segment(bx - 4.f, by - 1.f, bx + 6.f, by + 10.f, 3.5f, mark);
        break;
    case SETUP_LOOK: // three drops of colour
        for (int i = 0; i < 3; i++)
            m_gfx.rounded_rect(Rect::centered(bx - 14.f + i * 14.f, by + (i == 1 ? -8.f : 6.f), 16.f, 16.f), 8.f, mark);
        break;
    default:
        draw_check(bx, by, 34.f, mark);
        break;
    }
    }

    if (!title.empty())
        m_fonts.draw(title, panel.cx() + shift, panel.y + 186.f - words_up, 31.f, WHITE.with_alpha(in), Align::center, true);
    float y = panel.y + 226.f - words_up;
    for (const std::string &line : lines) {
        m_fonts.draw(line, panel.cx() + shift, y + m_fonts.cap_height(words_size) * 0.5f, words_size, text_dim, Align::center);
        y += line_h;
    }
    // where something that goes at `usual` starts, clear of them
    const auto below_words = [&](float usual) { return std::max(usual, y - 2.f); };
    if (st.step == SETUP_WELCOME) {
        m_fonts.draw("Developed by aks796", panel.cx() + shift, panel.y + 356.f, 20.f, WHITE.with_alpha(0.9f * in), Align::center, true);
        m_fonts.draw("built on Vita3K and NaGaa95\u2019s Vita3K-nx", panel.cx() + shift, panel.y + 386.f, 16.f, { 1, 1, 1, 0.5f * in },
            Align::center);
        m_fonts.draw("inspired by xerpi\u2019s vita2hos", panel.cx() + shift, panel.y + 410.f, 16.f, { 1, 1, 1, 0.5f * in }, Align::center);
    }

    // Its controls.
    const auto focused = [&](int id) { return st.focus_id == id; };
    const auto card = [&](int id, const Rect &r) {
        st.controls.push_back({ id, r });
        m_look.glass(r, 22.f, in, focused(id) ? 0.25f : 0.38f);
        if (focused(id))
            m_look.focus_ring(r, 22.f, in);
    };
    const float content_y = panel.y + 330.f;
    if (st.step == SETUP_LANGUAGE) {
        // The languages, four to a row; the chosen one lit.
        constexpr int COLS = 4;
        const float cw = 186.f, ch = 40.f, gx = 12.f, gy = 12.f;
        const float gx0 = panel.cx() + shift - (COLS * cw + (COLS - 1) * gx) * 0.5f, gy0 = panel.y + 182.f;
        const int n = static_cast<int>(sizeof(SETUP_LANGUAGES) / sizeof(SETUP_LANGUAGES[0]));
        for (int i = 0; i < n; i++) {
            const SetupLanguage &lang = SETUP_LANGUAGES[i];
            const Rect r{ gx0 + (i % COLS) * (cw + gx), gy0 + (i / COLS) * (ch + gy), cw, ch };
            const int id = SC_LANGUAGE + lang.code;
            st.controls.push_back({ id, r });
            const bool chosen = st.language == lang.code;
            if (chosen)
                m_look.lit(r, ch * 0.5f, in);
            else
                m_look.glass(r, ch * 0.5f, in, focused(id) ? 0.25f : 0.38f);
            m_fonts.draw(lang.name, r.cx(), r.cy() + m_fonts.cap_height(17.f, chosen) * 0.5f, 17.f, WHITE.with_alpha(in), Align::center, chosen,
                r.w - 16.f);
            if (focused(id))
                m_look.focus_ring(r, ch * 0.5f, in);
        }
    } else if (st.step == SETUP_KERNEL) {
        // Its download page, for this Atmosphère's release.
        const Rect r{ panel.cx() + shift - 280.f, below_words(panel.y + 348.f), 560.f, 72.f };
        card(SC_KERNEL_PAGE, r);
        m_fonts.draw("Open the download page", r.cx(), r.cy() - 2.f, 20.f, WHITE.with_alpha(in), Align::center, true, r.w - 48.f);
        m_fonts.draw(XENOSPHERE_SHORT, r.cx(), r.cy() + 21.f, 15.f, text_dim, Align::center);
        if (!st.error.empty())
            m_fonts.draw(st.error, panel.cx() + shift, r.y + r.h + 26.f, 16.f, text_dim, Align::center, false, panel.w - 120.f);
    } else if (st.step == SETUP_NX) {
        // What comes over, game by game, under the words; under it, how many are
        // chosen and Y for all or none.
        const float top = std::max(panel.y + 276.f, y - 8.f), list_h = 134.f;
        draw_nx_list({ panel.x + 44.f + shift, top, panel.w - 88.f, list_h }, in);
        const int chosen = nx_chosen(), total = static_cast<int>(st.nx_tiles.size());
        const std::string summary = chosen == total ? std::string("All chosen. Press A on one to leave it in Vita3K-nx.")
            : chosen == 0                           ? std::string("None chosen: everything stays in Vita3K-nx.")
                                                    : m_lang("{0} of {1} chosen. The others stay in Vita3K-nx.", std::to_string(chosen), std::to_string(total));
        const std::string all = chosen == total ? "Choose none" : "Choose all";
        const float row_y = top + list_h + 24.f, all_w = m_fonts.measure(all, 19.f) + 80.f;
        const Rect all_r{ panel.x + panel.w - 52.f - all_w + shift, row_y - 20.f, all_w, 40.f };
        st.controls.push_back({ SC_NX_ALL, all_r });
        m_look.pill(all_r, all, 'Y', false, false, in);
        if (focused(SC_NX_ALL))
            m_look.focus_ring(all_r, 20.f, in);
        // On two lines beside it when it is long.
        std::vector<std::string> lines = wrap(summary, 15.f, all_r.x - panel.x - shift - 76.f);
        if (lines.size() > 2)
            lines.resize(2);
        float sy = row_y - (lines.size() - 1) * 9.5f;
        for (const std::string &line : lines) {
            m_fonts.draw(line, panel.x + 52.f + shift, sy + m_fonts.cap_height(15.f) * 0.5f, 15.f, text_dim, Align::left, false,
                all_r.x - panel.x - shift - 76.f);
            sy += 19.f;
        }
    } else if (from_computer) {
        const Rect r{ panel.cx() + shift - 330.f, below_words(content_y - 44.f), 660.f, 124.f };
        m_look.glass(r, 22.f, in, 0.38f);
        const std::string what = st.step == SETUP_SYSTEM
            ? "Get PSVUPDAT.PUP from PlayStation\u2019s PS Vita system software page and put it in SD card \u203A switch/vista/install. It installs from the Library."
            : "Get the PIB Configuration Tool\u2019s .vpk (2 MB) from its GitHub releases and put it in SD card \u203A switch/vista/install. Vista takes the compiler out of it.";
        m_fonts.draw("From a computer", r.x + 28.f, r.y + 36.f, 19.f, WHITE.with_alpha(in), Align::left, true);
        float ty = r.y + 64.f;
        for (const std::string &line : wrap(what, 16.f, r.w - 56.f)) {
            m_fonts.draw(line, r.x + 28.f, ty, 16.f, text_dim, Align::left);
            ty += 23.f;
        }
        const Rect retry = Rect::centered(panel.cx() + shift, r.y + r.h + 36.f, std::max(220.f, m_fonts.measure("Try again online", 17.f, true) + 48.f), 42.f);
        card(SC_RETRY, retry);
        m_fonts.draw("Try again online", retry.cx(), retry.cy() + m_fonts.cap_height(17.f, true) * 0.5f, 17.f, WHITE.with_alpha(in), Align::center, true);
    } else if (to_download) {
        const Rect r{ panel.cx() + shift - 260.f, below_words(content_y - 8.f), 520.f, 76.f };
        if (st.downloading == st.step) {
            m_look.glass(r, 22.f, in, 0.38f);
            const float done = std::clamp(st.progress, 0.f, 1.f);
            const Rect bar{ r.x + 28.f, r.cy() + 10.f, r.w - 56.f, 8.f };
            m_gfx.rounded_rect(bar, 4.f, { 1, 1, 1, 0.18f * in });
            if (st.progress >= 0.f)
                m_gfx.rounded_rect({ bar.x, bar.y, bar.w * done, bar.h }, 4.f, acc.light.with_alpha(in), acc.color.with_alpha(in));
            const std::string label = st.progress_label.empty() ? "Starting the download" : st.progress_label;
            const std::string percent = st.progress >= 0.f ? "  " + std::to_string(static_cast<int>(done * 100.f)) + "%" : std::string();
            m_fonts.draw(label + percent, r.x + 28.f, r.cy() - 10.f, 17.f,
                text_dim, Align::left, false, r.w - 56.f);
        } else {
            card(SC_DOWNLOAD, r);
            const std::string what = st.step == SETUP_SYSTEM ? "Download from PlayStation" : "Download from GitHub";
            const std::string size = st.step == SETUP_SYSTEM ? "320 MB" : "2 MB";
            const float size_w = m_fonts.draw(size, r.x + r.w - 30.f, r.cy() + m_fonts.cap_height(17.f) * 0.5f, 17.f, text_dim, Align::right);
            m_fonts.draw(what, r.x + 30.f, r.cy() + m_fonts.cap_height(21.f, true) * 0.5f, 21.f, WHITE.with_alpha(in), Align::left, true, r.w - 76.f - size_w);
        }
        if (!st.error.empty())
            m_fonts.draw(st.error, panel.cx() + shift, r.y + r.h + 30.f, 17.f, Color::hex(0xffc069, in), Align::center, false, panel.w - 120.f);
    } else if (st.step == SETUP_NAME) {
        const Rect r = Rect::centered(panel.cx() + shift, content_y + 30.f, 460.f, 72.f);
        card(SC_NAME, r);
        m_fonts.draw(m_host.user_name(), r.x + 30.f, r.cy() + m_fonts.cap_height(23.f, true) * 0.5f, 23.f, WHITE.with_alpha(in), Align::left, true);
        m_fonts.draw("Change", r.x + r.w - 30.f, r.cy() + m_fonts.cap_height(17.f) * 0.5f, 17.f, text_dim, Align::right);
    } else if (st.step == SETUP_ART) {
        // A row for each key found on the card (two at most), and one to type a
        // key in, each with its sign; under them, the file that is read too.
        struct Choice {
            int id;
            std::string title, detail;
            bool in_use, typed;
        };
        std::vector<Choice> choices;
        bool found_in_use = false;
        for (size_t i = 0; i < st.keys.size() && i < 2; i++) {
            const bool in_use = st.keys[i].key == st.key;
            found_in_use = found_in_use || in_use;
            choices.push_back({ SC_KEY_FOUND + static_cast<int>(i), m_lang("The key in {}", st.keys[i].source), secret_label(st.keys[i].key), in_use, false });
        }
        const bool typed_in_use = !st.key.empty() && !found_in_use;
        choices.push_back({ SC_KEY_TYPE, st.key.empty() || !typed_in_use ? "Type a key" : "Type another key",
            typed_in_use ? secret_label(st.key) : std::string("On the keyboard"), typed_in_use, true });
        // Three rows are lower, to stay clear of the footer.
        const bool three = choices.size() > 2;
        const float rw = 600.f, rh = three ? 52.f : 62.f, gap = three ? 8.f : 10.f, top = std::max(panel.y + 288.f, y - 6.f);
        for (size_t i = 0; i < choices.size(); i++) {
            const Choice &c = choices[i];
            const Rect r{ panel.cx() + shift - rw * 0.5f, top + i * (rh + gap), rw, rh };
            card(c.id, r);
            // Its sign on a disc of the accent: a key, or a keyboard.
            const float gx = r.x + 40.f, gy = r.cy();
            m_gfx.rounded_rect(Rect::centered(gx, gy, 40.f, 40.f), 20.f, acc.light.with_alpha(in), acc.deep.with_alpha(in));
            const Color mark = WHITE.with_alpha(in);
            if (c.typed) {
                m_gfx.rounded_outline(Rect::centered(gx, gy, 26.f, 18.f), 4.f, 2.f, mark);
                for (int k = 0; k < 4; k++)
                    m_gfx.rounded_rect(Rect::centered(gx - 7.5f + k * 5.f, gy - 3.f, 2.6f, 2.6f), 1.f, mark);
                m_gfx.rounded_rect(Rect::centered(gx, gy + 3.5f, 12.f, 2.6f), 1.f, mark);
            } else {
                m_gfx.rounded_outline(Rect::centered(gx - 6.f, gy, 13.f, 13.f), 6.5f, 2.6f, mark);
                m_gfx.segment(gx + 0.5f, gy, gx + 12.f, gy, 2.6f, mark);
                m_gfx.segment(gx + 8.f, gy, gx + 8.f, gy + 5.f, 2.6f, mark);
                m_gfx.segment(gx + 12.f, gy, gx + 12.f, gy + 4.f, 2.6f, mark);
            }
            // In use: a tick and the word, on the right.
            float right = r.x + r.w - 24.f;
            if (c.in_use) {
                const float w = m_fonts.measure("In use", 15.f, true);
                m_fonts.draw("In use", right, r.cy() + m_fonts.cap_height(15.f, true) * 0.5f, 15.f, acc.light.with_alpha(in), Align::right, true);
                draw_check(right - w - 14.f, r.cy(), 16.f, acc.light.with_alpha(in));
                right -= w + 36.f;
            }
            const float tx = r.x + 74.f;
            m_fonts.draw(c.title, tx, r.cy() - 3.f, 18.f, WHITE.with_alpha(in), Align::left, true, right - tx);
            m_fonts.draw(c.detail, tx, r.cy() + 16.f, 14.f, text_dim, Align::left, false, right - tx);
        }
        // Where keys are looked for, so an empty row of choices says why.
        if (choices.size() < 3) {
            const std::string where = st.keys.empty()
                ? "None in sphaira\u2019s or tico\u2019s settings. A key put in SD card \u203A switch/vista/steamgriddb.txt is read too."
                : "Or put the key in SD card \u203A switch/vista/steamgriddb.txt";
            float wy = top + choices.size() * (rh + gap) + 18.f;
            for (const std::string &line : wrap(where, 15.f, rw)) {
                m_fonts.draw(line, panel.cx() + shift, wy + m_fonts.cap_height(15.f) * 0.5f, 15.f, text_dim, Align::center);
                wy += 22.f;
            }
        }
    } else if (st.step == SETUP_LOOK) {
        // Wallpapers in a row, the colours under them, music beside.
        const int n = static_cast<int>(st.wallpapers.size());
        const float tw = 128.f, th = 72.f, gap = 18.f;
        const float row_x = panel.cx() + shift - (n * tw + (n - 1) * gap) * 0.5f;
        for (int i = 0; i < n; i++) {
            const Rect r{ row_x + i * (tw + gap), panel.y + 176.f, tw, th };
            st.controls.push_back({ SC_WALLPAPER + i, r });
            m_gfx.image(st.wallpapers[i], r, 14.f, WHITE.with_alpha(in));
            const bool chosen = st.theme.wallpaper == st.wallpaper_names[i];
            if (chosen)
                m_gfx.rounded_outline(r, 14.f, 3.f, WHITE.with_alpha(in));
            if (focused(SC_WALLPAPER + i))
                m_look.focus_ring(r, 14.f, in);
        }
        static const char *const ACCENTS[] = { "aqua", "green", "violet", "amber", "rose" };
        const float d = 46.f, sgap = 26.f, row_y = panel.y + 300.f;
        const float sw_x = panel.cx() + shift - 150.f - (5 * d + 4 * sgap) * 0.5f;
        for (int i = 0; i < 5; i++) {
            const Rect r{ sw_x + i * (d + sgap), row_y - d * 0.5f, d, d };
            st.controls.push_back({ SC_ACCENT + i, r });
            const Accent swatch = accent_of(ACCENTS[i]);
            m_gfx.rounded_rect(r, d * 0.5f, swatch.light.with_alpha(in), swatch.deep.with_alpha(in));
            if (st.theme.accent == ACCENTS[i])
                draw_check(r.cx(), r.cy(), 20.f, WHITE.with_alpha(in));
            if (focused(SC_ACCENT + i))
                m_look.focus_ring(r, d * 0.5f, in);
        }
        const Rect music{ panel.cx() + shift + 110.f, row_y - 28.f, 246.f, 56.f };
        card(SC_MUSIC, music);
        m_fonts.draw("Music", music.x + 24.f, music.cy() + m_fonts.cap_height(19.f, true) * 0.5f, 19.f, WHITE.with_alpha(in), Align::left, true, music.w - 108.f);
        const Rect track{ music.x + music.w - 70.f, music.cy() - 13.f, 50.f, 26.f };
        m_gfx.rounded_rect(track, 13.f, st.theme.music ? acc.color.with_alpha(in) : Color{ 1, 1, 1, 0.22f * in });
        m_gfx.rounded_rect(Rect::centered(st.theme.music ? track.x + track.w - 13.f : track.x + 13.f, track.cy(), 20.f, 20.f), 10.f,
            WHITE.with_alpha(in));
        // How the games sit: bubbles or square tiles, and how big.
        const float iy = panel.y + 380.f, ch = 46.f;
        const auto chip = [&](int id, const Rect &r, const char *label, bool chosen, int glyph) {
            st.controls.push_back({ id, r });
            if (chosen)
                m_look.lit(r, ch * 0.5f, in);
            else
                m_look.glass(r, ch * 0.5f, in, focused(id) ? 0.25f : 0.38f);
            float tx = r.cx();
            if (glyph) {
                // A small bubble or tile before the word.
                const float gw = 18.f, lw = m_fonts.measure(label, 17.f, chosen);
                const float gx = r.cx() - (gw + 10.f + lw) * 0.5f;
                m_gfx.rounded_outline({ gx, r.cy() - gw * 0.5f, gw, gw }, glyph == 1 ? gw * 0.5f : 5.f, 2.f, WHITE.with_alpha(in));
                tx = gx + gw + 10.f + lw * 0.5f;
            }
            m_fonts.draw(label, tx, r.cy() + m_fonts.cap_height(17.f, chosen) * 0.5f, 17.f, WHITE.with_alpha(in), Align::center, chosen, r.w - (glyph ? 44.f : 14.f));
            if (focused(id))
                m_look.focus_ring(r, ch * 0.5f, in);
        };
        const float left = panel.cx() + shift - 360.f;
        chip(SC_ICONS + 0, { left, iy - ch * 0.5f, 160.f, ch }, "Bubbles", !st.theme.square_icons, 1);
        chip(SC_ICONS + 1, { left + 172.f, iy - ch * 0.5f, 160.f, ch }, "Squares", st.theme.square_icons, 2);
        static const char *const SIZES[] = { "Small", "Medium", "Large" };
        for (int i = 0; i < 3; i++)
            chip(SC_SIZE + i, { panel.cx() + shift + 26.f + i * 116.f, iy - ch * 0.5f, 106.f, ch }, SIZES[i], st.theme.icon_size == i, 0);
        // Their look: glossy as the Vita's, or flat.
        const float sy = iy + 56.f;
        chip(SC_STYLE + 0, { left, sy - ch * 0.5f, 160.f, ch }, "Glossy", !st.theme.flat_icons, 0);
        chip(SC_STYLE + 1, { left + 172.f, sy - ch * 0.5f, 160.f, ch }, "Flat", st.theme.flat_icons, 0);
    } else if (st.step == SETUP_DONE) {
        // Supporting Vista: Ko-fi's card, to read (its address is on it).
        draw_support_card(Rect::centered(panel.cx() + shift, content_y + 60.f, 600.f, 128.f), in, false,
            "Vista took a lot of work and stays free. If you'd like to support it, supporters get a special role on the Discord.");
    } else if (st.step != SETUP_VISTA && st.step != SETUP_WELCOME && st.step != SETUP_DONE) {
        // Done already: a quiet tick.
        draw_check(panel.cx() + shift, content_y + 30.f, 34.f, acc.light.with_alpha(in));
    }

    // The footer: back, where in the setup, and on.
    const float fy = panel.y + panel.h - 92.f;
    if (st.step > 0 || st.from_settings) {
        const Rect back{ panel.x + 40.f, fy, 150.f, 52.f };
        st.controls.push_back({ SC_BACK, back });
        m_look.pill(back, st.downloading >= 0 ? "Cancel" : "Back", 'B', false, false, 1.f);
        if (focused(SC_BACK))
            m_look.focus_ring(back, 26.f, 1.f);
    }
    const bool needs_more = to_download || (st.step == SETUP_ART && st.key.empty()) || st.step == SETUP_KERNEL || (st.step == SETUP_NX && nx_chosen() == 0);
    const std::string next = st.only_nx ? (nx_chosen() > 0 ? "Bring over" : "Close")
        : st.step == SETUP_VISTA                      ? "Continue"
        : st.step == SETUP_WELCOME                    ? "Get started"
        : st.step == SETUP_DONE                       ? (fw_ready && !fw_installed ? "Install and start" : "Start playing")
        : needs_more                                  ? "Set up later"
                                                      : "Continue";
    const float next_w = m_fonts.measure(next, 19.f, true) + 100.f;
    // The page dots: one a step shown (Xenosphere's only when it is missing,
    // Vita3K-nx's only when it has something to bring over).
    int dots = 0;
    for (int i = 0; i < SETUP_STEPS; i++)
        dots += setup_step_hidden(i) ? 0 : 1;
    const float dots_w = dots * 9.f + 17.f + (dots - 1) * 9.f;
    const float dots_x = std::min(panel.cx() - dots_w * 0.5f, panel.x + panel.w - 40.f - next_w - 24.f - dots_w); // clear of a long button
    for (int i = 0, dot = 0; i < SETUP_STEPS && !st.only_nx; i++) {
        if (setup_step_hidden(i))
            continue;
        const float w = i == st.step ? 26.f : 9.f;
        const float x = dots_x + dot * 18.f + (i > st.step ? 17.f : 0.f);
        m_gfx.rounded_rect({ x, fy + 22.f, w, 9.f }, 4.5f, i == st.step ? acc.light : Color{ 1, 1, 1, i < st.step ? 0.7f : 0.3f });
        dot++;
    }
    // On the name's card, Continue comes up once it has played.
    const float shown = st.step == SETUP_VISTA ? clamp01((st.anim - VISTA_CARD_SECONDS) / 0.45f) : 1.f;
    if (shown > 0.f) {
        const Rect on{ panel.x + panel.w - 40.f - next_w, fy + (1.f - ease_out(shown)) * 10.f, next_w, 52.f };
        st.controls.push_back({ SC_NEXT, on });
        const bool primary = st.step == SETUP_ART ? !needs_more : !needs_more || !st.online;
        m_look.pill(on, next, 'A', primary, false, (st.downloading >= 0 ? 0.5f : 1.f) * shown);
        if (focused(SC_NEXT))
            m_look.focus_ring(on, 26.f, shown);
    }
    m_gfx.reset_transform();
}

// The bring over's list: each game's icon (a bubble or a tile, as the home
// screen shows them) with a tick while it is chosen, its name and what of it
// comes, in a row that scrolls to the focus and fades at its ends.
void Frontend::draw_nx_list(const Rect &view, float in) {
    Setup &st = m_setup;
    const Accent &acc = accent();
    const int n = static_cast<int>(st.nx_tiles.size());
    const float tw = 126.f, gap = 7.f, side = 70.f;
    const float radius = st.theme.square_icons ? side * 0.22f : side * 0.5f;
    const float row_w = n * tw + std::max(0, n - 1) * gap;
    st.nx_view = view;
    float x0 = view.cx() - row_w * 0.5f;
    if (row_w > view.w) {
        const int focus = st.focus_id - SC_NX_TILE;
        float target = st.nx_scroll;
        if (focus >= 0 && focus < n) {
            const float fx = focus * (tw + gap), margin = tw * 0.75f;
            target = std::clamp(target, fx + tw + margin - view.w, fx - margin);
        }
        target = std::clamp(target, 0.f, row_w - view.w);
        st.nx_scroll += (target - st.nx_scroll) * 0.22f;
        x0 = view.x - st.nx_scroll;
    } else {
        st.nx_scroll = 0.f;
    }
    // Room above for the ticks and focus rings, none at the sides.
    const Rect clip{ view.x, view.y - 14.f, view.w, view.h + 20.f };
    m_gfx.set_clip(&clip);
    bool loaded = false; // one icon read a frame, as the list comes into view
    for (int i = 0; i < n; i++) {
        auto &tile = st.nx_tiles[i];
        const Rect r{ x0 + i * (tw + gap), view.y, tw, view.h };
        const int id = SC_NX_TILE + i;
        st.controls.push_back({ id, r });
        // Fading as it goes out at either end.
        const float edge = std::min(r.cx() - view.x, view.x + view.w - r.cx());
        const float part = clamp01((edge + tw * 0.5f) / tw), shown = in * part * part;
        if (shown <= 0.01f)
            continue;
        if (!tile.icon && !tile.icon_tried && !tile.icon_path.empty() && !loaded) {
            tile.icon_tried = loaded = true;
            if (const Image image = load_image(tile.icon_path))
                tile.icon = m_gfx.create_texture(image.width, image.height, image.rgba.data(), true);
        }
        const Rect ir = Rect::centered(r.cx(), r.y + side * 0.5f + 4.f, side, side);
        const float a = shown * (tile.chosen ? 1.f : 0.38f);
        m_gfx.rounded_rect({ ir.x, ir.y + 4.f, ir.w, ir.h }, radius, { 0, 0, 0, 0.28f * a }, 9.f);
        const Texture *picture = tile.icon ? &tile.icon
            : tile.key == BRING_OVER_FIRMWARE && st.step_icons[SETUP_SYSTEM]   ? &st.step_icons[SETUP_SYSTEM]
            : tile.key == BRING_OVER_COMPILER && st.step_icons[SETUP_COMPILER] ? &st.step_icons[SETUP_COMPILER]
                                                                               : nullptr;
        if (picture) {
            m_gfx.image(*picture, ir, radius, WHITE.with_alpha(a));
        } else if (tile.key == BRING_OVER_DATA) {
            // ux0:data: a folder, on amber.
            m_gfx.rounded_rect(ir, radius, Color::hex(0xffbe55, a), Color::hex(0xdf7a12, a));
            const Color mark = WHITE.with_alpha(a);
            m_gfx.rounded_rect({ ir.cx() - 20.f, ir.cy() - 15.f, 17.f, 10.f }, 3.f, mark);
            m_gfx.rounded_rect({ ir.cx() - 20.f, ir.cy() - 10.f, 40.f, 28.f }, 4.f, mark);
            m_gfx.rounded_rect({ ir.cx() - 20.f, ir.cy() - 4.f, 40.f, 2.f }, 1.f, Color::hex(0xdf7a12, a * 0.5f));
        } else {
            // No icon: its name's first letter on the accent.
            m_gfx.rounded_rect(ir, radius, acc.light.with_alpha(a), acc.deep.with_alpha(a));
            size_t len = 1;
            while (len < tile.name.size() && (static_cast<unsigned char>(tile.name[len]) & 0xC0) == 0x80)
                len++;
            m_fonts.draw(tile.name.substr(0, len), ir.cx(), ir.cy() + m_fonts.cap_height(32.f, true) * 0.5f, 32.f, WHITE.with_alpha(a),
                Align::center, true);
        }
        // The tick, on the icon's top right (on a bubble's edge).
        const float off = st.theme.square_icons ? side * 0.5f - 7.f : side * 0.5f * 0.72f;
        const Rect tick = Rect::centered(ir.cx() + off, ir.cy() - off, 26.f, 26.f);
        if (tile.chosen) {
            m_gfx.rounded_rect({ tick.x, tick.y + 2.f, tick.w, tick.h }, 13.f, { 0, 0, 0, 0.3f * shown }, 4.f);
            m_gfx.rounded_rect(tick, 13.f, acc.light.with_alpha(shown), acc.color.with_alpha(shown));
            m_gfx.rounded_outline(tick, 13.f, 2.f, WHITE.with_alpha(shown));
            draw_check(tick.cx(), tick.cy(), 13.f, WHITE.with_alpha(shown));
        } else {
            m_gfx.rounded_rect(tick, 13.f, { 0, 0, 0, 0.35f * shown });
            m_gfx.rounded_outline(tick, 13.f, 2.f, { 1, 1, 1, 0.75f * shown });
        }
        // Its name on up to two lines, then what of it comes.
        const std::string name(m_fonts.words(tile.name));
        std::vector<std::string> lines = m_fonts.wrap(name, 14.f, tw - 10.f, true);
        if (lines.size() > 2) {
            // The second line is the rest, cut short with an ellipsis.
            const size_t at = name.find(lines[0]);
            std::string rest = at == std::string::npos ? lines[1] : name.substr(at + lines[0].size());
            rest.erase(0, rest.find_first_not_of(' '));
            lines = { lines[0], rest };
        }
        float ty = ir.y + ir.h + 20.f;
        for (const std::string &line : lines) {
            m_fonts.draw(line, r.cx(), ty, 14.f, { 1, 1, 1, shown * (tile.chosen ? 1.f : 0.55f) }, Align::center, true, tw - 8.f);
            ty += 17.f;
        }
        // A long one a little smaller, to fit.
        const float what_w = m_fonts.measure(tile.what, 12.5f);
        const float what_size = what_w > tw - 8.f ? std::max(10.5f, 12.5f * (tw - 8.f) / what_w) : 12.5f;
        m_fonts.draw(tile.what, r.cx(), ty + 1.f, what_size, { 1, 1, 1, shown * (tile.chosen ? 0.6f : 0.35f) }, Align::center, false, tw - 8.f);
        if (st.focus_id == id)
            m_look.focus_ring(ir, radius, shown);
    }
    m_gfx.set_clip(nullptr);
}

void Frontend::open_icon_picker(const std::string &title_id, std::vector<IconChoice> choices) {
    close_icon_picker();
    IconPicker &p = m_icon_picker;
    p.open = true;
    p.t = 0.f;
    p.choice = 0;
    p.target = title_id;
    const int app = app_index(title_id);
    p.name = app >= 0 ? m_apps[app].title : title_id;
    // The first choice is the game's own icon (its icon0.png), whichever is in use now.
    const Image original = app >= 0 && !m_apps[app].app_dir.empty() ? load_image(m_apps[app].app_dir + "/sce_sys/icon0.png") : Image{};
    p.pictures.push_back(original ? m_gfx.create_texture(original.width, original.height, original.rgba.data(), true) : Texture{});
    p.urls.emplace_back();
    for (IconChoice &c : choices) {
        if (p.urls.size() >= 15)
            break;
        p.pictures.push_back(m_gfx.create_texture(c.width, c.height, c.rgba.data(), true));
        p.urls.push_back(std::move(c.url));
    }
}

void Frontend::close_icon_picker() {
    for (Texture &t : m_icon_picker.pictures)
        m_gfx.destroy_texture(t);
    m_icon_picker.pictures.clear();
    m_icon_picker.urls.clear();
    m_icon_picker.tiles.clear();
}

void Frontend::reload_icon(const std::string &title_id) {
    const int app = app_index(title_id);
    if (app < 0)
        return;
    m_apps[app].icon = m_host.app_icon(title_id);
    Image icon = m_apps[app].icon.empty() ? Image{} : load_image(m_apps[app].icon);
    if (!icon)
        icon = load_image(m_apps[app].app_dir + "/sce_sys/icon0.png");
    if (!icon)
        return;
    m_gfx.destroy_texture(m_icons[app]);
    m_icons[app] = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
}

void Frontend::handle_icon_picker(uint32_t pressed, uint32_t repeated, const Input &input) {
    IconPicker &p = m_icon_picker;
    const int count = static_cast<int>(p.urls.size());
    constexpr int COLUMNS = 5;
    const int before = p.choice;
    if (repeated & BUTTON_LEFT)
        p.choice = std::max(0, p.choice - 1);
    if (repeated & BUTTON_RIGHT)
        p.choice = std::min(count - 1, p.choice + 1);
    if (repeated & BUTTON_UP)
        p.choice = p.choice - COLUMNS >= 0 ? p.choice - COLUMNS : p.choice;
    if (repeated & BUTTON_DOWN)
        p.choice = std::min(count - 1, p.choice + COLUMNS);
    if (p.choice != before && m_host.sounds_enabled())
        m_mixer.play(Sound::move);
    int picked = -1;
    if (pressed & BUTTON_A)
        picked = p.choice;
    if (pressed & BUTTON_B) {
        p.open = false;
        return;
    }
    if (tapped(input))
        for (int i = 0; i < static_cast<int>(p.tiles.size()); i++)
            if (inside(p.tiles[i], input.touch_x, input.touch_y))
                picked = i;
    if (picked < 0)
        return;
    p.open = false;
    m_chose = true;
    if (!m_host.start_job(Job::set_icon, p.target + "\n" + p.urls[picked])) {
        show_dialog("The icon could not be set. The details are in vista.log.");
        return;
    }
    m_working.active = true;
    m_working.action = ACT_SET_ICON;
    m_working.target = p.target;
    m_working.label = picked == 0 ? m_lang("Going back to {}'s own icon", p.name) : m_lang("Setting {}'s icon", p.name);
}

void Frontend::draw_icon_picker() {
    IconPicker &p = m_icon_picker;
    const float t = ease_out(p.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.5f * t }, { 0, 0, 0, 0.5f * t });
    constexpr int COLUMNS = 5;
    constexpr float TILE = 150.f, GAP = 28.f;
    const int count = static_cast<int>(p.urls.size());
    const int rows = (count + COLUMNS - 1) / COLUMNS;
    const float grid_w = COLUMNS * TILE + (COLUMNS - 1) * GAP;
    const float panel_h = 118.f + rows * TILE + (rows - 1) * GAP + 44.f;
    const Rect panel = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f - 16.f, grid_w + 96.f, panel_h);
    m_gfx.set_transform({ lerp(0.95f, 1.f, t), panel.cx(), panel.cy(), 0, 0, t });
    m_look.glass(panel, 30.f, 1.f, 0.6f);
    m_fonts.draw("Choose an icon", panel.x + 48.f, panel.y + 58.f, 25.f, WHITE, Align::left, true);
    m_fonts.draw(p.name + "  \u00B7  SteamGridDB", panel.x + panel.w - 48.f, panel.y + 58.f, 17.f, { 1, 1, 1, 0.6f }, Align::right,
        false, panel.w * 0.5f);
    p.tiles.assign(count, {});
    const int app = app_index(p.target);
    for (int i = 0; i < count; i++) {
        const Rect tile{ panel.x + 48.f + (i % COLUMNS) * (TILE + GAP), panel.y + 92.f + (i / COLUMNS) * (TILE + GAP), TILE, TILE };
        p.tiles[i] = tile;
        m_look.glass(tile, 24.f, 1.f, 0.3f);
        const Rect inner{ tile.x + 8.f, tile.y + 8.f, tile.w - 16.f, tile.h - 16.f };
        const Texture *picture = i == 0 && !p.pictures[0] && app >= 0 ? &m_icons[app] : &p.pictures[i];
        if (picture && *picture) {
            m_gfx.image(*picture, inner, 18.f);
        }
        if (i == 0)
            m_fonts.draw("Original", tile.cx(), tile.y + tile.h + 22.f, 15.f, { 1, 1, 1, 0.7f }, Align::center);
        if (i == p.choice)
            m_look.focus_ring(tile, 24.f, 1.f);
    }
    m_gfx.reset_transform();
    if (t > 0.5f)
        draw_hints({ { 'A', "Choose" }, { 'B', "Back" } }, (t - 0.5f) * 2.f);
}

void Frontend::draw_question() {
    const float t = ease_out(m_question.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.5f * t }, { 0, 0, 0, 0.5f * t });
    const float w = 760.f;
    const float text_size = 20.f, line_h = 30.f;
    const std::vector<std::string> lines = wrap(m_question.text, text_size, w - 120.f);
    // An app's own notice (Software Update) carries its icon above the title.
    if (m_question.icon)
        load_update_icons();
    static const Texture no_icon{};
    const Texture &icon = m_question.icon == 1 ? m_vista_icon : m_question.icon == 2 ? m_xeno_icon : no_icon;
    const float icon_d = 84.f, icon_h = icon ? icon_d + 18.f : 0.f;
    const float h = icon_h + 56.f + 38.f + lines.size() * line_h + 34.f + 50.f + 36.f;
    const Rect card = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f - 10.f, w, h);
    m_gfx.set_transform({ lerp(0.94f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
    m_look.glass(card, 28.f, 1.f, 0.62f);
    if (icon)
        m_gfx.image(icon, { card.cx() - icon_d * 0.5f, card.y + 36.f, icon_d, icon_d }, 20.f, WHITE);
    float y = card.y + 58.f + icon_h;
    m_fonts.draw(m_question.title, card.cx(), y, 25.f, WHITE, Align::center, true, w - 80.f);
    y += 38.f;
    for (const std::string &line : lines) {
        m_fonts.draw(line, card.cx(), y + m_fonts.cap_height(text_size) * 0.5f, text_size, { 1, 1, 1, 0.82f }, Align::center);
        y += line_h;
    }
    const float pill_h = 50.f, gap = 22.f;
    const float yes_w = m_fonts.measure(m_question.yes, 19.f, true) + 96.f;
    const float no_w = m_fonts.measure(m_question.no, 19.f) + 96.f;
    const float x0 = card.cx() - (yes_w + gap + no_w) * 0.5f;
    const float pill_y = card.y + card.h - 36.f - pill_h;
    m_question.yes_rect = { x0, pill_y, yes_w, pill_h };
    m_question.no_rect = { x0 + yes_w + gap, pill_y, no_w, pill_h };
    m_look.pill(m_question.yes_rect, m_question.yes, 'A', true, m_question.danger, 1.f);
    m_look.pill(m_question.no_rect, m_question.no, 'B', false, false, 1.f);
    m_gfx.reset_transform();
}

void Frontend::draw_working() {
    const float t = ease_out(m_working.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.4f * t }, { 0, 0, 0, 0.4f * t });
    const float w = std::max(420.f, m_fonts.measure(m_working.label, 21.f, true) + 150.f);
    const Rect card = Rect::centered(SCREEN_W * 0.5f, SCREEN_H * 0.5f, std::min(w, 900.f), 112.f);
    m_gfx.set_transform({ lerp(0.95f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
    m_look.glass(card, 28.f, 1.f, 0.6f);
    draw_spinner(card.x + 58.f, card.cy(), 18.f, 1.f);
    const bool bar = (m_working.action == ACT_STORE_GET || m_working.action == ACT_THEME_GET || m_working.action == ACT_PATCH) && m_working.progress >= 0.f;
    m_fonts.draw(m_working.label, card.x + 98.f, card.cy() + m_fonts.cap_height(21.f, true) * 0.5f - (bar ? 9.f : 0.f), 21.f, WHITE,
        Align::left, true, card.w - 130.f);
    if (bar) {
        const Rect track{ card.x + 98.f, card.cy() + 16.f, card.w - 136.f, 6.f };
        m_gfx.rounded_rect(track, 3.f, { 1, 1, 1, 0.18f });
        m_gfx.rounded_rect({ track.x, track.y, track.w * clamp01(m_working.progress), track.h }, 3.f, accent().light, accent().color);
    }
    m_gfx.reset_transform();
}

void Frontend::draw_menu() {
    // Beside what it is for: right of it when there is room, else left.
    const float t = ease_out(m_menu.t);
    const float h = 20.f + m_menu.items.size() * MENU_ROW_H;
    const Rect &a = m_menu.anchor;
    float x = a.x + a.w - MENU_W - 18.f;
    if (a.w < 400.f)
        x = a.x + a.w + 18.f + MENU_W > SCREEN_W - 20.f ? a.x - 18.f - MENU_W : a.x + a.w + 18.f;
    const float y = std::clamp(a.cy() - h * 0.5f, 84.f, SCREEN_H - 80.f - h);
    m_menu.panel = { x, y, MENU_W, h };
    m_gfx.set_transform({ lerp(0.92f, 1.f, t), a.cx() < x ? x : x + MENU_W, a.cy(), 0, 0, t });
    m_look.glass(m_menu.panel, 22.f, 1.f, 0.58f);
    for (size_t i = 0; i < m_menu.items.size(); i++) {
        const Rect row{ x + 8.f, y + 10.f + i * MENU_ROW_H, MENU_W - 16.f, MENU_ROW_H };
        if (static_cast<int>(i) == m_menu.choice) {
            m_gfx.rounded_rect(row, 14.f, { 1, 1, 1, 0.16f }, { 1, 1, 1, 0.08f });
            m_gfx.rounded_outline(row, 14.f, 1.5f, { 1, 1, 1, 0.5f + 0.3f * pulse() });
        }
        const Color ink = m_menu.items[i].danger ? Color::hex(0xff9b93) : WHITE;
        m_fonts.draw(m_menu.items[i].label, row.x + 22.f, row.cy() + m_fonts.cap_height(20.f) * 0.5f, 20.f, ink, Align::left,
            static_cast<int>(i) == m_menu.choice, row.w - 40.f);
    }
    m_gfx.reset_transform();
}

void Frontend::draw_library(float alpha, float offset) {
    const Rect &card = LIBRARY;
    m_gfx.set_transform({ 1.f, card.cx(), card.cy(), offset, 0, alpha });
    m_look.glass(card, 30.f, 1.f, 0.46f);
    m_look.text_shadowed("Library", card.x + 36.f, card.y + 52.f, 28.f, WHITE, Align::left, true);

    // Clean File Explorer pill in the Library header (SD, USB, SMB).
    if (m_host.explorer_available()) {
        const Rect exp = library_explorer_rect();
        const bool exp_focused = m_library_focus == -2 && !m_menu.open && !m_explorer.open && m_settings.t <= 0.f;
        if (exp_focused) {
            m_gfx.rounded_rect(exp, exp.h * 0.5f, { 1, 1, 1, 0.2f }, { 1, 1, 1, 0.1f });
            m_look.focus_ring(exp, exp.h * 0.5f, 1.f);
        } else {
            m_gfx.rounded_rect(exp, exp.h * 0.5f, { 1, 1, 1, 0.11f }, { 1, 1, 1, 0.04f });
            m_gfx.rounded_outline(exp, exp.h * 0.5f, 1.f, { 1, 1, 1, 0.22f });
        }
        draw_folder_glyph(exp.x + 20.f, exp.cy() + 0.5f, 17.f, accent().light);
        float ex = exp.x + 36.f;
        ex += m_fonts.draw("File Explorer", ex, exp.cy() + m_fonts.cap_height(16.f, true) * 0.5f, 16.f, WHITE, Align::left, true) + 8.f;
        if (!m_explorer.state.usb.empty()) {
            const Rect ub{ ex, exp.cy() - 9.5f, 36.f, 19.f };
            m_gfx.rounded_rect(ub, 9.5f, Color::hex(0x3bd688, 0.25f));
            m_fonts.draw("USB", ub.cx(), ub.cy() + m_fonts.cap_height(11.f, true) * 0.5f, 11.f, Color::hex(0xa8f5ce), Align::center, true);
            ex += 42.f;
        }
        const bool any_smb = std::any_of(m_explorer.state.smb.begin(), m_explorer.state.smb.end(),
            [](const ExplorerSmb &s) { return s.state == 2; });
        if (any_smb) {
            const Rect sb{ ex, exp.cy() - 9.5f, 38.f, 19.f };
            m_gfx.rounded_rect(sb, 9.5f, accent().color.with_alpha(0.28f));
            m_fonts.draw("SMB", sb.cx(), sb.cy() + m_fonts.cap_height(11.f, true) * 0.5f, 11.f, accent().light, Align::center, true);
        }
        if (m_explorer.state.scan_folders.size() > 1) {
            m_fonts.draw_raw(m_lang("{} scan folders", std::to_string(m_explorer.state.scan_folders.size())),
                exp.x + exp.w + 14.f, exp.cy() + m_fonts.cap_height(14.f) * 0.5f, 14.f, { 1, 1, 1, 0.45f });
        }
    }

    // The card's room, at the top right.
    if (m_library_known && m_library.total_bytes > 0) {
        const float bar_w = 150.f;
        const float right = card.x + card.w - 36.f;
        const Rect bar{ right - bar_w, card.y + 44.f, bar_w, 6.f };
        const float used = 1.f - static_cast<float>(static_cast<double>(m_library.free_bytes) / static_cast<double>(m_library.total_bytes));
        m_gfx.rounded_rect(bar, 3.f, { 1, 1, 1, 0.16f });
        m_gfx.rounded_rect({ bar.x, bar.y, std::max(6.f, bar.w * clamp01(used)), bar.h }, 3.f, accent().light, accent().color);
        m_fonts.draw(m_lang("{} free", size_text(m_library.free_bytes)), bar.x - 16.f, card.y + 52.f, 17.f, { 1, 1, 1, 0.72f }, Align::right);
    }

    // (a clip is not moved by the transform: it goes where the card is now)
    const Rect view{ card.x + offset, LIBRARY_LIST_Y - 4.f, card.w, LIBRARY_LIST_BOTTOM - LIBRARY_LIST_Y + 4.f };
    m_gfx.set_clip(&view);
    for (int i = 0; i < static_cast<int>(m_rows.size()); i++) {
        const Rect r = library_row_rect(i);
        if (r.y + r.h < view.y || r.y > view.y + view.h)
            continue;
        const LibraryRow &row = m_rows[i];
        if (row.kind == LibraryRow::pending_header || row.kind == LibraryRow::installed_header) {
            const bool pending = row.kind == LibraryRow::pending_header;
            const size_t n = pending ? m_library.pending.size() : static_cast<size_t>(m_games);
            const std::string label = pending ? "READY TO INSTALL" : "INSTALLED";
            const float base = r.y + 32.f;
            const float w = m_fonts.draw(label, r.x + 24.f, base, 15.f, accent().light, Align::left, true);
            if (m_library_known || !pending) {
                const float nw = m_fonts.draw(std::to_string(n), r.x + 24.f + w + 10.f, base, 15.f, { 1, 1, 1, 0.5f }, Align::left, true);
                // Where the games' status comes from, and that it is a guide.
                if (!pending && !m_library.compat.empty())
                    m_fonts.draw(m_library.compat_switch ? "\u00B7  status from games tested on Vista, else Vita3K's PC list"
                                                         : "\u00B7  status from Vita3K's PC list; it can differ here",
                        r.x + 24.f + w + 10.f + nw + 14.f, base, 14.f, { 1, 1, 1, 0.42f }, Align::left, false, r.w * 0.55f);
            }
            if (!pending) {
                // How they are ordered, with a chevron: X (or a tap) changes it.
                const Rect sort = library_sort_rect();
                const bool open = m_popover.open && m_popover.owner == 1;
                m_gfx.rounded_rect(sort, sort.h * 0.5f, { 1, 1, 1, open ? 0.2f : 0.1f }, { 1, 1, 1, open ? 0.12f : 0.04f });
                m_gfx.rounded_outline(sort, sort.h * 0.5f, 1.f, { 1, 1, 1, 0.2f });
                m_look.button('X', sort.x + 17.f, sort.cy(), 20.f, 0.85f);
                m_fonts.draw(LIBRARY_SORT_LABELS[m_library_sort], sort.x + 34.f, sort.cy() + m_fonts.cap_height(15.f) * 0.5f, 15.f, { 1, 1, 1, 0.78f });
                draw_chevron(sort.x + sort.w - 18.f, sort.cy(), 9.f, 2, { 1, 1, 1, 0.7f });
            }
            if (pending && !m_library.pending.empty()) {
                const float lw = m_fonts.draw("Install all", r.x + r.w - 24.f, base, 16.f, { 1, 1, 1, 0.8f }, Align::right);
                m_look.button('Y', r.x + r.w - 24.f - lw - 18.f, base - m_fonts.cap_height(16.f) * 0.5f, 22.f, 0.9f);
            }
            continue;
        }
        if (row.kind == LibraryRow::pending_empty) {
            const std::string text = m_library_known
                ? (m_host.explorer_available()
                        ? m_lang("Nothing waiting. Put games in {} or open File Explorer to browse SD, USB, or SMB.", m_options.install_dir)
                        : m_lang("Nothing waiting. Put a game's .pkg with its work.bin, homebrew (.vpk) or the firmware (.PUP) in {}.", m_options.install_dir))
                : m_lang("Looking in {}...", m_options.install_dir);
            const std::vector<std::string> lines = wrap(text, 17.f, r.w - 60.f);
            float y = r.y + 30.f;
            for (const std::string &line : lines) {
                m_fonts.draw(line, r.x + 24.f, y, 17.f, { 1, 1, 1, 0.55f });
                y += 24.f;
            }
            continue;
        }

        const bool focused = i == m_library_focus && !m_menu.open && m_settings.t <= 0.f;
        const Rect inner{ r.x + 6.f, r.y + 4.f, r.w - 12.f, r.h - 8.f };
        if (focused) {
            m_gfx.rounded_rect(inner, 18.f, { 1, 1, 1, 0.14f }, { 1, 1, 1, 0.06f });
            m_gfx.rounded_outline(inner, 18.f, 2.2f, { 1, 1, 1, 0.65f + 0.3f * pulse() });
        } else if (i + 1 < static_cast<int>(m_rows.size()) && (m_rows[i + 1].kind == LibraryRow::pending || m_rows[i + 1].kind == LibraryRow::installed)) {
            m_gfx.rect({ r.x + 112.f, r.y + r.h - 0.5f, r.w - 136.f, 1.f }, { 1, 1, 1, 0.07f }, { 1, 1, 1, 0.07f });
        }
        const float icon_x = r.x + 62.f, mid = r.cy();
        std::string title, detail, right, right_under;
        Color right_color{ 1, 1, 1, 0.62f };
        const Texture *icon = nullptr;
        if (row.kind == LibraryRow::pending) {
            const LibraryItem &item = m_library.pending[row.index];
            const int app = item.title_id.empty() ? -1 : app_index(item.title_id);
            icon = app >= 0 && m_icons[app] ? &m_icons[app] : (row.index < static_cast<int>(m_pending_icons.size()) ? &m_pending_icons[row.index] : nullptr);
            title = item.title;
            detail = item.kind;
            if (!item.title_id.empty())
                detail += "  \u00B7  " + item.title_id;
            if (!item.version.empty())
                detail += "  \u00B7  " + item.version;
            if (!item.note.empty())
                detail += "  \u00B7  " + item.note;
            if (!item.source.empty())
                detail += "  \u00B7  " + item.source;
            right = size_text(item.size);
            if (item.blocked)
                right_color = Color::hex(0xffc069);
        } else {
            const AppInfo &app = m_apps[row.index];
            icon = &m_icons[row.index];
            title = app.title;
            detail = app.title_id;
            if (!app.version.empty())
                detail += "  \u00B7  " + app.version;
            const auto size = m_library.sizes.find(app.title_id);
            right = size != m_library.sizes.end() ? size_text(size->second) : m_library.sizes_known ? std::string() : std::string("...");
            // Under its size: how long it has been played.
            const auto played = m_library.played.find(app.title_id);
            if (played != m_library.played.end() && played->second >= 60) {
                const int64_t minutes = played->second / 60;
                right_under = minutes >= 60 ? m_lang("{0} h {1} min played", std::to_string(minutes / 60), std::to_string(minutes % 60))
                                            : m_lang("{} min played", std::to_string(minutes));
            } else if (played != m_library.played.end()) {
                right_under = "Played briefly";
            }
        }
        const bool has_icon = icon && *icon;
        m_look.bubble(has_icon ? *icon : Texture{}, icon_x, mid, 62.f, focused ? 0.6f : 0.f, 1.f);
        const bool download = row.kind == LibraryRow::pending && m_library.pending[row.index].download;
        if (!has_icon && download) {
            // Something to download: an arrow down to a line.
            draw_chevron(icon_x, mid - 4.f, 26.f, 2, WHITE);
            m_gfx.segment(icon_x, mid - 17.f, icon_x, mid + 2.f, 3.5f, WHITE);
            m_gfx.rounded_rect({ icon_x - 12.f, mid + 12.f, 24.f, 3.5f }, 1.75f, WHITE);
        } else if (!has_icon) {
            // No picture until it is installed: its initial on the glass.
            const auto initial = std::find_if(title.begin(), title.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)); });
            if (initial != title.end())
                m_fonts.draw_centered(static_cast<char32_t>(std::toupper(static_cast<unsigned char>(*initial))), icon_x, mid, 28.f, WHITE, true);
        }
        const float text_x = r.x + 112.f;
        const float right_w = std::max(right.empty() ? 0.f : m_fonts.measure(right, 17.f) + 40.f,
            right_under.empty() ? 0.f : m_fonts.measure(right_under, 14.f) + 40.f);
        m_fonts.draw(title, text_x, mid - 4.f, 21.f, WHITE, Align::left, true, r.w - 112.f - right_w - 20.f);
        const bool blocked = row.kind == LibraryRow::pending && m_library.pending[row.index].blocked;
        const float detail_w = m_fonts.draw(detail, text_x, mid + 22.f, 16.f, blocked ? Color{ 1.f, 0.78f, 0.48f, 0.9f } : Color{ 1, 1, 1, 0.56f },
            Align::left, false, r.w - 112.f - right_w - 20.f);
        if (row.kind == LibraryRow::installed)
            draw_status_line(m_apps[row.index].title_id, text_x + detail_w + 16.f, mid + 22.f, 15.f, 1.f, false,
                r.w - 112.f - right_w - 20.f - detail_w - 16.f);
        if (!right.empty() && right_under.empty())
            m_fonts.draw(right, r.x + r.w - 28.f, mid + m_fonts.cap_height(17.f) * 0.5f, 17.f, right_color, Align::right);
        else if (!right_under.empty()) {
            if (!right.empty())
                m_fonts.draw(right, r.x + r.w - 28.f, mid - 4.f, 17.f, right_color, Align::right);
            m_fonts.draw(right_under, r.x + r.w - 28.f, mid + 21.f, 14.f, { 1, 1, 1, 0.5f }, Align::right);
        }
    }
    m_gfx.set_clip(nullptr);
    const float view_h = LIBRARY_LIST_BOTTOM - LIBRARY_LIST_Y;
    if (m_rows_h > view_h) {
        const float bar_h = std::max(40.f, view_h * view_h / m_rows_h);
        const float bar_y = LIBRARY_LIST_Y + (view_h - bar_h) * clamp01(m_library_scroll / (m_rows_h - view_h));
        m_gfx.rounded_rect({ card.x + card.w - 12.f, bar_y, 4.f, bar_h }, 2.f, { 1, 1, 1, 0.22f });
    }
    m_gfx.reset_transform();
}
} // namespace

// Its fields with tabs between them (none of them has a tab or a line break).
std::string StoreTheme::line() const {
    const auto clean = [](std::string text) {
        for (char &c : text)
            if (c == '\t' || c == '\n' || c == '\r')
                c = ' ';
        return text;
    };
    return clean(id) + "\t" + clean(title) + "\t" + clean(tags) + "\t" + std::to_string(downloads) + "\t" + clean(preview);
}

bool StoreTheme::from_line(const std::string &line, StoreTheme &out) {
    std::vector<std::string> fields;
    for (size_t at = 0;;) {
        const size_t tab = line.find('\t', at);
        fields.push_back(line.substr(at, tab == std::string::npos ? std::string::npos : tab - at));
        if (tab == std::string::npos)
            break;
        at = tab + 1;
    }
    if (fields.size() < 5 || fields[0].empty())
        return false;
    out = {};
    out.id = fields[0];
    out.title = fields[1];
    out.tags = fields[2];
    out.downloads = std::strtoull(fields[3].c_str(), nullptr, 10);
    out.preview = fields[4];
    return true;
}

std::string bring_over_path(const std::vector<std::string> &left) {
    std::string path = BRING_OVER_VITA3K_NX;
    for (size_t i = 0; i < left.size(); i++)
        path += (i == 0 ? "?left=" : ",") + left[i];
    return path;
}

bool parse_bring_over_path(const std::string &path, std::vector<std::string> &left) {
    left.clear();
    const std::string head = BRING_OVER_VITA3K_NX;
    if (path.compare(0, head.size(), head) != 0)
        return false;
    std::string rest = path.substr(head.size());
    if (rest.empty())
        return true;
    if (rest.compare(0, 6, "?left=") != 0)
        return false;
    rest = rest.substr(6);
    for (size_t at = 0; at <= rest.size();) {
        size_t end = rest.find(',', at);
        if (end == std::string::npos)
            end = rest.size();
        if (end > at)
            left.push_back(rest.substr(at, end - at));
        at = end + 1;
    }
    return true;
}

Result run(Host &host, const std::vector<AppInfo> &apps, const Options &options) {
    Frontend frontend(host, apps, options);
    return frontend.run();
}

} // namespace vfe

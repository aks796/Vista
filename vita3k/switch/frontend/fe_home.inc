// The Games page's icons: their order, and folders of them, as on the Vita. A finger
// held on the page starts moving them: an icon follows the finger and the others make
// room for it; let go on a folder, it goes into it. The corner makes a new folder, with
// the icon dropped there or touched last in it. An open folder fills the screen, and the
// corner goes back (an icon held there leaves the folder).
// Until something is moved, the games are by name.
// #included in frontend.cpp.

namespace {
constexpr double HOLD_TO_MOVE = 0.5; // seconds a finger rests before the icons can be moved
constexpr char FOLDER_LINE[] = "folder:";
constexpr Rect OPEN_FOLDER{ 100.f, -146.f, 1080.f, 1080.f }; // the bubble an open folder is
constexpr Rect OPEN_FOLDER_TILE{ 190.f, 161.f, 900.f, 478.f }; // the same with square icons

int place_in(const std::vector<int> &icons, int app) {
    const auto it = std::find(icons.begin(), icons.end(), app);
    return it == icons.end() ? -1 : static_cast<int>(it - icons.begin());
}

bool in_corner(float x, float y) {
    return x < 130.f && y > 590.f;
}
} // namespace

// Kept as text: an icon's title ID a line, "folder:" and its name for a folder, and the
// IDs in it after a tab each. Games that came since go last.
void Frontend::load_home() {
    m_home.clear();
    const int apps = app_count();
    std::vector<bool> placed(apps, false);
    const auto take = [&](const std::string &title_id) {
        for (int i = 0; i < apps; i++)
            if (!placed[i] && m_apps[i].title_id == title_id) {
                placed[i] = true;
                return i;
            }
        return -1;
    };
    std::istringstream in(m_host.preference("home-layout"));
    int folder = -1;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        if (line.starts_with(FOLDER_LINE)) {
            folder = make_folder(line.substr(sizeof(FOLDER_LINE) - 1), static_cast<int>(m_home.size()));
        } else if (line.starts_with('\t')) {
            if (const int app = folder >= 0 ? take(line.substr(1)) : -1; app >= 0)
                m_apps[folder].inside.push_back(app);
        } else if (const int app = take(line); app >= 0) {
            m_home.push_back(app);
        }
    }
    for (int i = 0; i < apps; i++) {
        if (placed[i])
            continue;
        if (m_apps[i].title_id == WELCOME_PARK_APP) {
            int pos = 0;
            for (int k = 0; k < static_cast<int>(m_home.size()); k++) {
                const AppInfo &item = m_apps[m_home[k]];
                if (item.settings_app || item.store_app)
                    pos = k + 1;
            }
            m_home.insert(m_home.begin() + pos, i);
        } else {
            m_home.push_back(i);
        }
    }
}

void Frontend::save_home() {
    std::string text;
    for (const int app : m_home) {
        if (!m_apps[app].folder) {
            text += m_apps[app].title_id + '\n';
            continue;
        }
        text += FOLDER_LINE + m_apps[app].title + '\n';
        for (const int inside : m_apps[app].inside)
            text += '\t' + m_apps[inside].title_id + '\n';
    }
    m_host.set_preference("home-layout", text);
}

int Frontend::folder_of(int app) const {
    for (const int icon : m_home)
        if (m_apps[icon].folder && place_in(m_apps[icon].inside, app) >= 0)
            return icon;
    return -1;
}

// The place on the page shown of an app, or of the folder it is in.
int Frontend::place_of(int app) const {
    const int place = place_in(icons(), app);
    return place >= 0 ? place : std::max(0, place_in(icons(), folder_of(app)));
}

// Where an icon is on the screen now (one in a closed folder: where the folder is).
Frontend::Spot Frontend::icon_spot(int app) const {
    const int folder = folder_of(app);
    const bool in_folder = folder >= 0 && folder == m_folder;
    const int icon = folder >= 0 && !in_folder ? folder : app;
    Spot spot;
    if (icon < static_cast<int>(m_spots.size()))
        spot = m_spots[icon];
    if (!spot.placed) {
        const std::vector<int> &list = in_folder ? m_apps[folder].inside : m_home;
        const Slot slot = slot_of(std::max(0, place_in(list, icon)), static_cast<int>(list.size()), in_folder ? g_folder_grid : g_grid);
        spot = { slot.x, slot.y + slot.page * SCREEN_H, true };
    }
    spot.y -= (in_folder == m_folder_open ? m_page_scroll : m_other_scroll) * SCREEN_H;
    return spot;
}

// The icon at a point of the page shown, -1: none.
int Frontend::icon_at(float x, float y) const {
    const int page = static_cast<int>(std::lround(m_page_scroll)), count = static_cast<int>(icons().size());
    for (int i = std::max(0, page * per_page(grid())); i < std::min(count, (page + 1) * per_page(grid())); i++) {
        const Slot slot = slot_of(i, count, grid());
        if (std::hypot(x - slot.x, y - slot.y) < grid().size * 0.58f)
            return icons()[i];
    }
    return -1;
}

// ---------------------------------------------------------------------------
// Folders

int Frontend::make_folder(const std::string &name, int place) {
    // One that was removed is used again.
    int folder = -1;
    for (int i = 0; i < app_count() && folder < 0; i++)
        if (m_apps[i].folder && place_in(m_home, i) < 0)
            folder = i;
    if (folder < 0) {
        folder = app_count();
        AppInfo info;
        info.folder = true;
        int id = folder;
        while (app_index("FOLDER" + std::to_string(id)) >= 0)
            id++;
        info.title_id = "FOLDER" + std::to_string(id);
        m_apps.push_back(std::move(info));
        m_icons.resize(m_apps.size());
        m_focus_amount.resize(m_apps.size(), 0.f);
    }
    m_apps[folder].title = name;
    m_apps[folder].inside.clear();
    m_spots.resize(m_apps.size());
    m_spots[folder].placed = false;
    m_home.insert(m_home.begin() + place, folder);
    return folder;
}

// The console's keyboard; false: cancelled, or nothing typed.
bool Frontend::ask_folder_name(std::string &name) {
    std::string text = name;
    if (!m_host.edit_text(std::string(m_lang("Folder name")), text, 32))
        return false;
    std::replace_if(text.begin(), text.end(), [](unsigned char c) { return c < ' '; }, ' ');
    if (text.find_first_not_of(' ') == std::string::npos)
        return false;
    name = text;
    return true;
}

void Frontend::rename_folder(int folder) {
    if (folder >= 0 && ask_folder_name(m_apps[folder].title))
        save_home();
}

// Everywhere Vista names the game, on its HOME Menu shortcut and for its icons
// on SteamGridDB. An empty name is the game's own again.
void Frontend::rename_game(int app) {
    if (app < 0)
        return;
    const AppInfo &game = m_apps[app];
    // The keyboard is the Latin one: a name it can't type is only its hint.
    std::string name = game.title;
    if (game.title == game.own_title && std::any_of(name.begin(), name.end(), [](unsigned char c) { return (c >= 0xD0 && c < 0xE0) || c >= 0xE3; }))
        name.clear();
    const std::string before = name;
    if (!m_host.edit_text(std::string(m_lang("Rename")), name, 64, game.own_title) || name == before)
        return;
    std::replace_if(name.begin(), name.end(), [](unsigned char c) { return c < ' '; }, ' ');
    name.erase(0, std::min(name.find_first_not_of(' '), name.size()));
    name.erase(name.find_last_not_of(' ') + 1);
    if (name == game.own_title)
        name.clear();
    if ((name.empty() ? game.own_title : name) == game.title)
        return;
    const std::string target = game.title_id + "\n" + name;
    if (!m_host.start_job(Job::rename_game, target)) {
        show_dialog("The name could not be saved.");
        return;
    }
    m_working.active = true;
    m_working.action = ACT_RENAME_GAME;
    m_working.target = target;
    m_working.label = m_lang("Renaming {}", game.title);
}

// The folder goes, and its icons take its place.
void Frontend::remove_folder(int folder) {
    const int place = place_in(m_home, folder);
    if (place < 0)
        return;
    if (folder == m_folder) {
        if (m_folder_open)
            close_folder();
        m_folder = -1;
        m_folder_t = 0.f;
    }
    const std::vector<int> inside = std::exchange(m_apps[folder].inside, {});
    m_home.erase(m_home.begin() + place);
    m_home.insert(m_home.begin() + place, inside.begin(), inside.end());
    for (const int app : inside) // they come out of where it was
        m_spots[app] = m_spots[folder];
    if (folder == m_focus)
        m_focus = m_home[std::min<size_t>(place, m_home.size() - 1)];
    m_header_app = m_header_old = m_focus;
}

// A new folder where an app is, with it inside; without one (-1), an empty one at the end
// of the page shown. Returns false when the name is cancelled.
bool Frontend::new_folder(int app) {
    std::string name(m_lang("New folder"));
    if (!ask_folder_name(name))
        return false;
    const int page_end = (static_cast<int>(std::lround(m_page_scroll)) + 1) * per_page(g_grid) - 1;
    const int folder = make_folder(name, app >= 0 ? place_in(m_home, app) : std::min(static_cast<int>(m_home.size()), page_end));
    m_focus = folder;
    m_moving.selected = -1;
    if (app >= 0)
        put_in_folder(app, folder);
    else
        save_home();
    return true;
}

void Frontend::put_in_folder(int app, int folder) {
    const Spot from = icon_spot(app);
    m_home.erase(m_home.begin() + place_in(m_home, app));
    m_apps[folder].inside.push_back(app);
    m_moving.sinking = app;
    m_moving.sunk = 0.f;
    m_moving.x = from.x;
    m_moving.y = from.y;
    m_moving.selected = -1;
    m_focus = folder;
    if (m_host.sounds_enabled())
        m_mixer.play(Sound::select);
    save_home();
}

void Frontend::open_folder(int folder) {
    m_folder = folder;
    m_folder_open = true;
    m_folder_t = 0.f;
    m_other_scroll = std::exchange(m_page_scroll, 0.f);
    for (const int app : m_apps[folder].inside)
        m_spots[app].placed = false;
    // (an empty one has nothing else to be on)
    m_focus = m_apps[folder].inside.empty() ? folder : m_apps[folder].inside.front();
    m_moving.selected = m_touched_icon = -1;
}

void Frontend::close_folder() {
    m_folder_open = false;
    std::swap(m_other_scroll, m_page_scroll);
    m_focus = m_folder;
    m_moving.selected = m_moving.app;
    m_touched_icon = -1;
}

// ---------------------------------------------------------------------------
// Moving icons

void Frontend::stop_moving() {
    if (m_moving.app >= 0)
        let_go();
    m_moving.on = false;
}

// A finger on the Games page: held there, it starts moving the icons, and then the
// icon under it goes with it. True: the finger has an icon.
bool Frontend::hold_icons(const Input &input) {
    if (m_moving.app >= 0) {
        if (input.touching)
            move_icon(input);
        else
            let_go();
        return true;
    }
    if (!input.touching || !m_touch_was)
        return false;
    const bool still = !m_dragging && !m_swiping;
    if (!m_moving.on) {
        if (!still || m_host.seconds() - m_touch_start_time < HOLD_TO_MOVE || (!m_folder_open && tab_at(input.touch_x, input.touch_y) >= 0))
            return false;
        m_moving = {};
        m_moving.on = true;
        m_caught = true; // letting go is not a tap
    } else if (still) {
        return false;
    }
    if (m_touched_icon < 0)
        return false;
    const Spot spot = icon_spot(m_touched_icon);
    m_moving.app = m_moving.selected = m_focus = m_touched_icon;
    m_moving.original_home_place = place_in(m_home, m_touched_icon);
    m_moving.page = std::clamp(static_cast<int>(std::lround(m_page_scroll)), 0, pages() - 1);
    m_moving.grip_x = spot.x - m_touch_start_x;
    m_moving.grip_y = spot.y - m_touch_start_y;
    move_icon(input);
    return true;
}

void Frontend::move_icon(const Input &input) {
    Moving &m = m_moving;
    m.x = input.touch_x + m.grip_x;
    m.y = input.touch_y + m.grip_y;
    const double now = m_host.seconds();
    // How long it has been over the same thing.
    const auto over = [&](Over what, int at = -1) {
        if (what != m.over || at != m.over_at) {
            m.over = what;
            m.over_at = at;
            m.over_since = now;
        }
        return now - m.over_since;
    };
    // How long the finger has rested: icons make room where it stops, not on its way.
    if (std::hypot(input.touch_x - m.rest_x, input.touch_y - m.rest_y) > 16.f) {
        m.rest_x = input.touch_x;
        m.rest_y = input.touch_y;
        m.rest_since = now;
    }
    const double rested = now - m.rest_since;
    const int page = m.page;
    if (std::fabs(m_page_scroll - page) > 0.1f) {
        over(Over::nothing);
        return; // the pages are turning
    }
    if (in_corner(input.touch_x, input.touch_y) && !m_apps[m.app].folder) {
        if (over(Over::corner) >= 0.4 && m_folder_open) {
            // Out of the folder, and on over the page it is on.
            std::vector<int> &inside = m_apps[m_folder].inside;
            inside.erase(inside.begin() + place_in(inside, m.app));
            m_home.insert(m_home.begin() + place_in(m_home, m_folder) + 1, m.app);
            close_folder();
            m_focus = m.app;
            m.page = static_cast<int>(std::lround(m_page_scroll));
            m.left_folder = true;
        }
        return;
    }
    m.left_folder = false;

    std::vector<int> &list = m_folder_open ? m_apps[m_folder].inside : m_home;
    const int count = static_cast<int>(list.size()), on_page = per_page(grid());
    const auto to_place = [&](int place) {
        list.erase(list.begin() + place_in(list, m.app));
        list.insert(list.begin() + place, m.app);
        m.over = Over::nothing;
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::move, 0.6f);
    };
    // Held at the top or the bottom, the page there comes. The icon keeps its place until
    // it rests on another, so what is on that page stays there.
    const int turn = input.touch_y < 100.f ? -1 : input.touch_y > SCREEN_H - 70.f ? 1 : 0;
    if (turn != 0 && page + turn >= 0 && (page + turn) * on_page < count) {
        if (over(Over::page, turn) >= 0.5) {
            m.page += turn;
            m.over = Over::nothing;
            if (m_host.sounds_enabled())
                m_mixer.play(Sound::page);
        }
        return;
    }
    float distance = 0.f;
    const int place = nearest_place(page, m.x, m.y, distance);
    const bool from_here = place_in(list, m.app) / on_page == page;
    if (place < 0 || distance > grid().step * 0.55f || list[place] == m.app) {
        over(Over::nothing);
    } else if (m_apps[list[place]].folder && !m_apps[m.app].folder && distance < grid().size * 0.5f) {
        over(Over::folder, list[place]); // into it; at its side, it takes its place
    } else {
        over(Over::place, place);
        if (rested >= (from_here && !m_apps[list[place]].folder ? 0.15 : 0.4))
            to_place(place);
    }
}

// The place of a page nearest a point of it, -1: it has none.
int Frontend::nearest_place(int page, float x, float y, float &distance) const {
    int best = -1;
    distance = 1e9f;
    const int count = static_cast<int>(icons().size()), on_page = per_page(grid());
    for (int i = page * on_page; i < std::min(count, (page + 1) * on_page); i++) {
        const Slot slot = slot_of(i, count, grid());
        if (const float d = std::hypot(x - slot.x, y - slot.y); d < distance) {
            distance = d;
            best = i;
        }
    }
    return best;
}

void Frontend::let_go() {
    Moving &m = m_moving;
    const int app = std::exchange(m.app, -1);
    const Over over = std::exchange(m.over, Over::nothing);
    if (over == Over::folder) {
        put_in_folder(app, m.over_at);
        return;
    }
    const bool new_folder_drop = over == Over::corner && !m_folder_open && !m.left_folder;
    if (new_folder_drop && new_folder(app))
        return;
    // Let go on another page than its own: there, at the nearest place.
    std::vector<int> &list = m_folder_open ? m_apps[m_folder].inside : m_home;
    float distance = 0.f;
    if (const int from = place_in(list, app), to = nearest_place(m.page, m.x, m.y, distance); to >= 0 && from / per_page(grid()) != m.page) {
        list.erase(list.begin() + from);
        list.insert(list.begin() + to, app);
    }
    // Keep automatic ordering when cancelling the name leaves the icon where it started.
    if (!new_folder_drop || place_in(m_home, app) != m.original_home_place)
        save_home();
}

// A tap while icons are moved: into a folder, on its name, the corner, or done.
void Frontend::tap_while_moving(const Input &input) {
    if (const int app = icon_at(input.touch_x, input.touch_y); app >= 0) {
        m_focus = app;
        if (m_apps[app].folder)
            open_folder(app);
        else
            m_moving.selected = m_moving.selected == app ? -1 : app;
    } else if (m_folder_open && input.touch_y < 80.f && std::fabs(input.touch_x - SCREEN_W * 0.5f) < 260.f) {
        rename_folder(m_folder);
    } else if (!in_corner(input.touch_x, input.touch_y) && (input.touch_y < 640.f || input.touch_x > 300.f)) { // (the corner's words count too)
        stop_moving();
    } else if (m_folder_open) {
        close_folder();
    } else {
        new_folder(m_moving.selected >= 0 && !m_apps[m_moving.selected].folder ? m_moving.selected : -1);
    }
}

// The icons on their way to their places, the folder opening and closing.
void Frontend::update_home(float dt, const Input &input) {
    Moving &m = m_moving;
    if (m.app >= 0 && !input.touching)
        let_go(); // something came up over the page
    m.t = m.on ? std::min(1.f, m.t + dt / 0.2f) : std::max(0.f, m.t - dt / 0.2f);
    m.into = approach(m.into, m.app >= 0 && !m.left_folder && (m.over == Over::folder || m.over == Over::corner) ? 1.f : 0.f, 16.f, dt);
    if (m.sinking >= 0 && (m.sunk += dt / 0.2f) >= 1.f)
        m.sinking = -1;
    m_folder_t = m_folder_open ? std::min(1.f, m_folder_t + dt / 0.3f) : std::max(0.f, m_folder_t - dt / 0.24f);
    if (!m_folder_open && m_folder_t <= 0.f)
        m_folder = -1;

    m_spots.resize(m_apps.size());
    const auto settle = [&](const std::vector<int> &list, const Grid &grid) {
        for (int i = 0; i < static_cast<int>(list.size()); i++) {
            const Slot slot = slot_of(i, static_cast<int>(list.size()), grid);
            const float x = slot.x, y = slot.y + slot.page * SCREEN_H;
            Spot &spot = m_spots[list[i]];
            if (!spot.placed || std::hypot(spot.x - x, spot.y - y) < 0.2f)
                spot = { x, y, true };
            spot.x = approach(spot.x, x, 13.f, dt);
            spot.y = approach(spot.y, y, 13.f, dt);
        }
    };
    settle(m_home, g_grid);
    if (m_folder >= 0)
        settle(m_apps[m_folder].inside, g_folder_grid);
    if (m.app >= 0)
        m_spots[m.app] = { m.x, m.y + m_page_scroll * SCREEN_H, true };
}

// ---------------------------------------------------------------------------
// Drawing

// A folder: a clear bubble (or tile) with its first games small in it, cut by its edge.
void Frontend::draw_folder_icon(int folder, float cx, float cy, float d, float focus, float alpha) {
    const Rect body = Rect::centered(cx, cy, d, d);
    const float radius = d * (g_square_icons ? 0.22f : 0.5f);
    if (focus > 0.01f)
        m_look.focus_glow(body, radius, focus * alpha);
    m_gfx.rounded_rect(body, radius, { 0.02f, 0.04f, 0.1f, 0.2f * alpha }, { 0.02f, 0.06f, 0.16f, 0.36f * alpha });
    const std::vector<int> &inside = m_apps[folder].inside;
    for (int i = 0; i < std::min(static_cast<int>(inside.size()), g_square_icons ? 9 : 10); i++) {
        const int app = inside[i];
        if (app == m_moving.sinking)
            continue; // on its way there
        const float size = d * 0.25f;
        float x = (i % 3 - 1) * d * 0.285f, y = (i / 3 - 1) * d * 0.285f;
        if (!g_square_icons) { // three, four and three, as they are in it
            const int row = i < 3 ? 0 : i < 7 ? 1 : 2;
            x = (row == 0 ? i - 1.f : row == 1 ? i - 4.5f : i - 8.f) * d * 0.295f;
            y = (row - 1) * d * 0.272f;
        }
        if (!m_icons[app]) {
            // Drawn, not a picture: whole, so a little further in.
            const float k = g_square_icons ? 1.f : std::min(1.f, d * 0.35f / std::max(std::hypot(x, y), 1.f));
            draw_bubble({}, cx + x * k, cy + y * k, size, 0.f, alpha, m_apps[app].settings_app, m_apps[app].store_app);
        } else if (g_square_icons) {
            m_gfx.image(m_icons[app], Rect::centered(cx + x, cy + y, size, size), size * 0.2f, WHITE.with_alpha(alpha));
        } else {
            m_gfx.round_image(m_icons[app], Rect::centered(cx + x, cy + y, size, size), body, radius, WHITE.with_alpha(alpha));
        }
    }
    // The light on the glass: a soft shine at the top, its edge lit all round.
    if (!m_look.theme().flat_icons)
        m_gfx.rounded_rect({ cx - d * 0.2f, cy - d * 0.42f, d * 0.4f, d * 0.18f }, d * 0.09f, { 1, 1, 1, 0.8f * alpha }, { 1, 1, 1, 0.2f * alpha }, d * 0.12f);
    m_gfx.rounded_outline(body, radius, d * 0.05f, accent().light.with_alpha(0.22f * alpha));
    m_gfx.rounded_outline(body, radius, 1.4f + 1.8f * focus, { 1, 1, 1, (0.5f + 0.45f * focus) * alpha });
}

void Frontend::draw_icon(int app, float x, float y, float size, float focus, float alpha) {
    const AppInfo &info = m_apps[app];
    if (m_moving.t > 0.f && app != m_moving.app) {
        // Swaying: it can be moved.
        x += std::sin(m_time * 7.f + app * 2.1f) * 1.7f * m_moving.t;
        y += std::cos(m_time * 6.1f + app * 1.3f) * 1.7f * m_moving.t;
    }
    const float d = size * (1.f + (g_square_icons ? 0.09f : 0.13f) * focus);
    if (info.folder)
        draw_folder_icon(app, x, y, d, focus, alpha);
    else if (g_square_icons)
        draw_tile(m_icons[app], x, y, d, focus, alpha, info.settings_app, info.store_app);
    else
        draw_bubble(m_icons[app], x, y, d, focus, alpha, info.settings_app, info.store_app);
    // Updates waiting, a count on the corner: the Store's for what came from it,
    // Settings' for Vista's own (and Xenosphere's). A folder shows what is in it.
    const auto waiting_on = [this](const AppInfo &i) { return i.store_app ? store_updates() : i.settings_app ? update_badges() : 0; };
    int waiting = waiting_on(info);
    for (const int inside : info.inside)
        waiting += waiting_on(m_apps[inside]);
    if (waiting > 0) {
        const float corner = g_square_icons ? 0.40f : 0.34f;
        draw_count_badge(waiting, x + d * corner, y - d * corner, alpha);
    }
    if (info.own_settings) {
        // A game with its own settings carries their mark.
        const float corner = g_square_icons ? 0.42f : 0.36f;
        const float bx = x + d * corner, by = y + d * corner;
        m_gfx.rounded_rect(Rect::centered(bx, by + 2.f, 30.f, 30.f), 15.f, { 0, 0, 0, 0.45f * alpha }, 8.f);
        m_gfx.rounded_rect(Rect::centered(bx, by, 28.f, 28.f), 14.f, accent().color.with_alpha(alpha), accent().deep.with_alpha(alpha));
        m_gfx.rounded_outline(Rect::centered(bx, by, 28.f, 28.f), 14.f, 1.5f, { 1, 1, 1, 0.85f * alpha });
        draw_sliders_icon(bx, by, 14.f, WHITE.with_alpha(alpha));
    }
}

// The icons of the page, or of the folder shown, and the dots of its pages.
void Frontend::draw_icons(const std::vector<int> &list, const Grid &grid, float scroll, bool entrance) {
    const int count = static_cast<int>(list.size()), pages = (count + per_page(grid) - 1) / per_page(grid);
    const int first = std::max(0, static_cast<int>(std::floor(scroll)) * per_page(grid));
    for (int i = 0; i < count; i++) {
        const int app = list[i];
        const Spot spot = icon_spot(app);
        if (app == m_moving.app || spot.y < -grid.size || spot.y > SCREEN_H + grid.size)
            continue;
        const float f = m_focus_amount[app];
        // The entrance: one after another in reading order, rising a little and settling.
        const float in = entrance ? intro_at(0.2f + 0.035f * static_cast<float>(std::max(0, i - first)), 0.45f) : 1.f;
        if (in <= 0.f)
            continue;
        const float ia = ease_out(in);
        const float bob = std::sin(m_time * 2.1f) * 2.5f * f + (1.f - ia) * 18.f;
        // A folder an icon is held over opens up to it.
        const float into = m_moving.over == Over::folder && m_moving.over_at == app ? m_moving.into : 0.f;
        draw_icon(app, spot.x, spot.y + bob, grid.size * lerp(0.78f, 1.f, ease_out_back(in)) * (1.f + 0.16f * into), std::max(f, into), ia);
    }
    // The pages, on the right.
    if (pages > 1) {
        const float spacing = 22.f;
        const float top = SCREEN_H * 0.5f - (pages - 1) * spacing * 0.5f + 8.f;
        for (int p = 0; p < pages; p++) {
            const float near = clamp01(1.f - std::fabs(p - scroll));
            const float d = 8.f + 5.f * near;
            m_gfx.rounded_rect(Rect::centered(SCREEN_W - 30.f, top + p * spacing, d, d), d * 0.5f,
                { 1, 1, 1, (0.35f + 0.6f * near) * intro_at(0.6f, 0.4f) });
        }
    }
}

// An open folder: its bubble, grown out of its icon until it fills the screen.
void Frontend::draw_folder(float live_amount) {
    const float t = ease_out(m_folder_t);
    const Rect body = g_square_icons ? OPEN_FOLDER_TILE : OPEN_FOLDER;
    if (live_amount > 0.f) {
        const Spot focus = icon_spot(m_focus);
        m_gfx.set_transform({ 1.f + 0.45f * live_amount, focus.x, focus.y, 0.f, 0.f, t * (1.f - live_amount) });
    } else {
        const Spot from = icon_spot(m_folder);
        m_gfx.set_transform({ lerp(g_grid.size / body.h, 1.f, t), body.cx(), body.cy(), (from.x - body.cx()) * (1.f - t), (from.y - body.cy()) * (1.f - t), t });
    }
    const float radius = g_square_icons ? 60.f : body.w * 0.5f;
    m_gfx.rounded_rect(body, radius, { 1, 1, 1, 0.03f }, { 1, 1, 1, 0.1f });
    m_gfx.rounded_outline(body, radius, 16.f, { 1, 1, 1, 0.05f });
    m_gfx.rounded_outline(body, radius, 3.f, { 1, 1, 1, 0.34f });
    draw_icons(m_apps[m_folder].inside, g_folder_grid, m_folder_open ? m_page_scroll : m_other_scroll, false);
    if (m_apps[m_folder].inside.empty())
        text_shadowed("This folder is empty. Drag games onto it on the Games page.", SCREEN_W * 0.5f, SCREEN_H * 0.5f, 21.f, WHITE.with_alpha(0.85f), Align::center, false, 860.f);
    m_gfx.reset_transform();

    // Its name at the top, and the way back in the corner.
    const float a = t * (1.f - live_amount);
    const std::string &name = m_apps[m_folder].title;
    if (m_moving.t > 0.f) { // a tap changes it
        const Rect box = Rect::centered(SCREEN_W * 0.5f, 44.f, std::min(m_fonts.measure(name, 28.f, true), 470.f) + 52.f, 46.f);
        m_gfx.rounded_rect(box, box.h * 0.5f, { 1, 1, 1, 0.14f * a * m_moving.t });
        m_gfx.rounded_outline(box, box.h * 0.5f, 1.3f, { 1, 1, 1, 0.4f * a * m_moving.t });
    }
    text_shadowed(name, SCREEN_W * 0.5f, 44.f + m_fonts.cap_height(28.f, true) * 0.5f, 28.f, WHITE.with_alpha(a), Align::center, true, 470.f);
    const float into = m_folder_open && m_moving.over == Over::corner ? m_moving.into : 0.f;
    const float d = 176.f + 24.f * into;
    const Rect corner = Rect::centered(6.f, SCREEN_H - 6.f, d, d);
    m_gfx.rounded_rect(corner, d * 0.5f, { 0, 0, 0, 0.4f * a }, 14.f);
    m_gfx.rounded_rect(corner, d * 0.5f, Color::hex(0x2b3f5a, 0.92f * a), Color::hex(0x101a2a, 0.92f * a));
    m_gfx.rounded_outline(corner, d * 0.5f, 2.f, { 1, 1, 1, (0.45f + 0.5f * into) * a });
    const float x = 36.f, y = SCREEN_H - 35.f;
    const Color ink = WHITE.with_alpha(0.95f * a);
    m_gfx.segment(x - 15.f, y - 7.f, x + 8.f, y - 7.f, 4.f, ink);
    m_gfx.segment(x - 15.f, y - 7.f, x - 7.f, y - 15.f, 4.f, ink);
    m_gfx.segment(x - 15.f, y - 7.f, x - 7.f, y + 1.f, 4.f, ink);
    m_gfx.segment(x + 8.f, y - 7.f, x + 15.f, y, 4.f, ink);
    m_gfx.segment(x + 15.f, y, x + 8.f, y + 8.f, 4.f, ink);
    m_gfx.segment(x + 8.f, y + 8.f, x - 4.f, y + 8.f, 4.f, ink);
    if (m_moving.t > 0.f)
        text_shadowed("Take out of the folder", 112.f, SCREEN_H - 26.f, 16.f, WHITE.with_alpha(a * m_moving.t), Align::left, true, 420.f);
}

// The corner makes a folder, while icons are moved.
void Frontend::draw_new_folder() {
    const float x = 58.f, y = SCREEN_H - 58.f, a = m_moving.t * (1.f - ease_out(m_folder_t));
    const float into = !m_folder_open && m_moving.over == Over::corner ? m_moving.into : 0.f;
    const float d = 54.f * (1.f + 0.35f * into) * lerp(0.7f, 1.f, ease_out(a));
    const Rect r = Rect::centered(x, y, d, d);
    const float radius = d * (g_square_icons ? 0.22f : 0.5f);
    if (into > 0.01f)
        m_look.focus_glow(r, radius, into * a);
    m_gfx.rounded_rect({ r.x, r.y + 4.f, r.w, r.h }, radius, { 0, 0, 0, 0.35f * a }, 12.f);
    m_look.frost(r, radius, a, 0.3f);
    m_gfx.rounded_outline(r, radius, 1.6f, { 1, 1, 1, (0.6f + 0.4f * into) * a });
    const float arm = d * 0.19f;
    m_gfx.segment(x - arm, y, x + arm, y, 3.4f, WHITE.with_alpha(0.95f * a));
    m_gfx.segment(x, y - arm, x, y + arm, 3.4f, WHITE.with_alpha(0.95f * a));
    text_shadowed("New folder", x + 40.f, y + m_fonts.cap_height(16.f, true) * 0.5f, 16.f, WHITE.with_alpha(a), Align::left, true, 420.f);
}

// Over everything: the icon a finger has, and one going into a folder.
void Frontend::draw_held_icon() {
    const Moving &m = m_moving;
    if (m.app >= 0)
        draw_icon(m.app, m.x, m.y, g_grid.size * lerp(1.1f, 0.6f, m.into), 1.f, 0.96f);
    if (m.sinking >= 0) {
        const Spot to = icon_spot(m.sinking);
        const float t = ease_out(m.sunk);
        draw_icon(m.sinking, lerp(m.x, to.x, t), lerp(m.y, to.y, t), g_grid.size * lerp(0.6f, 0.22f, t), 0.f, 1.f - 0.5f * t);
    }
}

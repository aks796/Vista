// ---------------------------------------------------------------------------
// File Explorer (SD, USB, SMB), SMB configuration, and Library scan folders.
// Included inside Frontend in frontend.cpp, matching Vista's frosted-glass UI.

namespace {

constexpr Rect EXP_CARD{ 72.f, 84.f, 1136.f, 558.f };
constexpr float EXP_SIDE_W = 296.f;
constexpr float EXP_HEADER_H = 62.f;
constexpr float EXP_ROW_H = 62.f;
constexpr float EXP_SIDE_ROW_H = 54.f;

constexpr Rect EXP_SMB_CARD{ 180.f, 84.f, 920.f, 558.f };
constexpr float EXP_SMB_HEADER_H = 64.f;
constexpr float EXP_SMB_FOOTER_H = 74.f;
constexpr float EXP_SMB_ROW_H = 50.f;
constexpr int EXP_SMB_FIELDS = 8;

constexpr Rect EXP_SCAN_CARD{ 140.f, 88.f, 1000.f, 550.f };
constexpr float EXP_SCAN_HEADER_H = 72.f;
constexpr float EXP_SCAN_ROW_H = 66.f;

std::string explorer_parent_path(const std::string &path) {
    const size_t colon = path.find(':');
    if (colon == std::string::npos)
        return {};
    std::string p = path;
    while (p.size() > colon + 2 && p.back() == '/')
        p.pop_back();
    if (p.size() <= colon + 2)
        return {}; // already at device root (e.g. "sdmc:/")
    const size_t slash = p.find_last_of('/');
    if (slash == std::string::npos || slash <= colon + 1)
        return p.substr(0, colon + 2); // device root with trailing slash
    return p.substr(0, slash);
}

std::string explorer_device_prefix(const std::string &path) {
    const size_t colon = path.find(':');
    return colon == std::string::npos ? std::string{} : path.substr(0, colon + 1);
}

} // namespace

bool Frontend::explorer_at_root(const std::string &path) {
    const size_t colon = path.find(':');
    if (colon == std::string::npos)
        return true;
    size_t i = colon + 1;
    while (i < path.size() && path[i] == '/')
        ++i;
    return i >= path.size();
}

void Frontend::draw_folder_glyph(float cx, float cy, float size, Color color) {
    const float w = size, h = size * 0.72f;
    m_gfx.rounded_rect({ cx - w * 0.5f, cy - h * 0.52f, w * 0.44f, h * 0.34f }, size * 0.1f, color);
    m_gfx.rounded_rect({ cx - w * 0.5f, cy - h * 0.34f, w, h * 0.84f }, size * 0.14f, color);
    m_gfx.rounded_rect({ cx - w * 0.5f, cy - h * 0.16f, w, std::max(1.5f, size * 0.06f) }, 1.f, { 0, 0, 0, 0.2f * color.a });
}

Rect Frontend::library_explorer_rect() {
    if (!m_host.explorer_available())
        return {};
    const float title_w = m_fonts.measure("Library", 28.f, true);
    float w = 36.f + m_fonts.measure("File Explorer", 16.f, true) + 18.f;
    if (!m_explorer.state.usb.empty())
        w += 42.f;
    const bool any_smb = std::any_of(m_explorer.state.smb.begin(), m_explorer.state.smb.end(),
        [](const ExplorerSmb &s) { return s.state == 2; });
    if (any_smb)
        w += 44.f;
    return { LIBRARY.x + 36.f + title_w + 22.f, LIBRARY.y + 24.f, w, 36.f };
}

void Frontend::explorer_toast(const std::string &text) {
    m_explorer.toast = text;
    m_explorer.toast_timer = 2.8f;
}

void Frontend::explorer_refresh_state() {
    if (!m_host.explorer_available())
        return;
    const uint64_t gen = m_host.explorer_generation();
    if (m_explorer.state_loaded && gen == m_explorer.state.generation)
        return;
    m_explorer.state = m_host.explorer_state();
    m_explorer.state_loaded = true;

    // Rebuild sidebar items cleanly.
    auto &items = m_explorer.sidebar;
    items.clear();
    items.push_back({ ExplorerSidebar::sd, 0, "sdmc:/", "SD Card",
        m_library_known && m_library.total_bytes > 0 ? m_lang("{} free", size_text(m_library.free_bytes)) : std::string("sdmc:/") });
    for (int i = 0; i < static_cast<int>(m_explorer.state.usb.size()); ++i) {
        const ExplorerUsb &u = m_explorer.state.usb[i];
        std::string sub = "USB";
        if (!u.fs_name.empty())
            sub += " \u00B7 " + u.fs_name;
        if (u.capacity > 0)
            sub += " \u00B7 " + size_text(u.capacity);
        items.push_back({ ExplorerSidebar::usb, i, u.root_path, u.label, sub });
    }
    for (int i = 0; i < static_cast<int>(m_explorer.state.smb.size()); ++i) {
        const ExplorerSmb &s = m_explorer.state.smb[i];
        const std::string title = s.name.empty() ? (s.server + " / " + s.share) : s.name;
        std::string sub = s.state == 2 ? (s.server + "/" + s.share)
            : s.state == 1             ? std::string(m_lang("Connecting..."))
            : s.state == 3 && !s.error.empty() ? s.error
                                               : std::string(m_lang("Offline \u00B7 Select to connect"));
        items.push_back({ ExplorerSidebar::smb, i, s.browse_path.empty() ? s.root_path : s.browse_path, title, sub });
    }
    items.push_back({ ExplorerSidebar::add_smb, -1, {}, "+ Add SMB share", {} });
    items.push_back({ ExplorerSidebar::scan_list, -1, {}, "Scan folders", {} });

    if (m_explorer.side_focus >= static_cast<int>(items.size()))
        m_explorer.side_focus = std::max(0, static_cast<int>(items.size()) - 1);

    // If the currently open USB drive or SMB share disappeared, fall back to SD cleanly.
    if (m_explorer.open && !m_explorer.current_path.empty()) {
        const std::string dev = explorer_device_prefix(m_explorer.current_path);
        bool still_valid = (dev == "sdmc:");
        if (!still_valid) {
            for (const ExplorerUsb &u : m_explorer.state.usb)
                if (explorer_device_prefix(u.root_path) == dev)
                    still_valid = true;
            for (const ExplorerSmb &s : m_explorer.state.smb)
                if (s.state == 2 && explorer_device_prefix(s.root_path) == dev)
                    still_valid = true;
        }
        if (!still_valid) {
            explorer_toast(std::string(m_lang("Storage source disconnected.")));
            explorer_navigate("sdmc:/");
        } else if (!m_explorer.listing.error.empty()) {
            explorer_navigate(m_explorer.current_path); // its share may be connected again
        }
    }

    // If the user triggered an async SMB connect from the sidebar and it just
    // connected, jump right into browsing that share.
    if (m_explorer.open && !m_explorer.pending_smb_id.empty()) {
        for (const ExplorerSmb &s : m_explorer.state.smb) {
            if (s.id != m_explorer.pending_smb_id)
                continue;
            if (s.state == 2) {
                m_explorer.pending_smb_id.clear();
                m_explorer.pane = 1;
                explorer_navigate(s.browse_path.empty() ? s.root_path : s.browse_path);
            } else if (s.state == 3) {
                const std::string err = s.error.empty() ? std::string(m_lang("Could not connect to SMB share.")) : s.error;
                m_explorer.pending_smb_id.clear();
                show_dialog(err);
            }
            break;
        }
    }
}

void Frontend::open_explorer() {
    if (!m_host.explorer_available())
        return;
    m_explorer.open = true;
    m_explorer.sub = ExplorerSub::browse;
    m_explorer.pane = 1;
    m_explorer.side_focus = 0;
    m_explorer.side_scroll = 0.f;
    m_explorer.list_focus = 0;
    m_explorer.list_scroll = 0.f;
    m_explorer.pending_smb_id.clear();
    m_explorer.state_loaded = false;
    explorer_refresh_state();
    const std::string start = m_explorer.current_path.empty() ? std::string("sdmc:/") : m_explorer.current_path;
    explorer_navigate(start);
}

void Frontend::close_explorer() {
    if (m_explorer.smb_testing) {
        m_host.explorer_smb_cancel();
        m_explorer.smb_testing = false;
    }
    m_explorer.open = false;
    m_explorer.pending_smb_id.clear();
}

void Frontend::explorer_navigate(std::string path) {
    // Up from a folder: it is the focused one when its parent has been read.
    m_explorer.came_from = path == explorer_parent_path(m_explorer.current_path) ? m_explorer.current_path : std::string();
    m_explorer.current_path = std::move(path);
    m_explorer.list_focus = 0;
    m_explorer.list_scroll = 0.f;
    m_explorer_list_fling.stop();
    m_explorer.listing = {};
    m_explorer.listing.path = m_explorer.current_path;
    m_explorer.listing.busy = true;
    m_host.explorer_browse(m_explorer.current_path);
}

std::string Frontend::explorer_breadcrumbs(const std::string &path) const {
    const size_t colon = path.find(':');
    if (colon == std::string::npos)
        return path;
    const std::string dev = path.substr(0, colon + 1);
    std::string root = dev;
    if (dev == "sdmc:") {
        root = std::string(m_lang("SD Card"));
    } else {
        for (const ExplorerUsb &u : m_explorer.state.usb) {
            if (explorer_device_prefix(u.root_path) == dev) {
                root = u.label;
                break;
            }
        }
        for (const ExplorerSmb &s : m_explorer.state.smb) {
            if (explorer_device_prefix(s.root_path) == dev) {
                root = s.name.empty() ? (s.server + " / " + s.share) : s.name;
                break;
            }
        }
    }
    std::string rel = path.substr(colon + 1);
    while (!rel.empty() && rel.front() == '/')
        rel.erase(rel.begin());
    while (!rel.empty() && rel.back() == '/')
        rel.pop_back();
    if (rel.empty())
        return root;
    std::string out = root;
    size_t pos = 0;
    while (pos < rel.size()) {
        size_t slash = rel.find('/', pos);
        if (slash == std::string::npos)
            slash = rel.size();
        if (slash > pos)
            out += " \u203A " + rel.substr(pos, slash - pos);
        pos = slash + 1;
    }
    return out;
}

int Frontend::explorer_list_count() const {
    const bool has_up = !explorer_at_root(m_explorer.current_path);
    return (has_up ? 1 : 0) + static_cast<int>(m_explorer.listing.entries.size());
}

float Frontend::explorer_list_max() const {
    const float view_h = EXP_CARD.h - EXP_HEADER_H - 16.f;
    return std::max(0.f, explorer_list_count() * EXP_ROW_H - view_h);
}

float Frontend::explorer_side_max() const {
    return std::max(0.f, m_explorer.side_h - EXP_CARD.h);
}

float Frontend::explorer_scan_max() const {
    const float view_h = EXP_SCAN_CARD.h - EXP_SCAN_HEADER_H - 20.f;
    return std::max(0.f, static_cast<float>(m_explorer.state.scan_folders.size()) * EXP_SCAN_ROW_H - view_h);
}

void Frontend::open_explorer_smb_form(const ExplorerSmb *existing) {
    m_explorer.sub = ExplorerSub::smb_form;
    m_explorer.smb_focus = 1; // Server / IP
    m_explorer.smb_testing = false;
    m_explorer.smb_status.clear();
    m_explorer.smb_editing = existing != nullptr;
    if (existing) {
        m_explorer.smb_draft = *existing;
    } else {
        m_explorer.smb_draft = {};
        m_explorer.smb_draft.auto_mount = true;
    }
}

void Frontend::open_explorer_scan_list() {
    m_explorer.sub = ExplorerSub::scan_list;
    m_explorer.scan_focus = m_explorer.state.scan_folders.size() > 1 ? 1 : 0;
    m_explorer.scan_scroll = 0.f;
}

void Frontend::open_explorer_entry_menu(const ExplorerEntry &entry, const Rect &anchor) {
    Menu menu;
    menu.open = true;
    menu.t = 0.f;
    menu.anchor = anchor;
    menu.target = entry.path;
    menu.name = entry.name;
    if (entry.game_dump) {
        menu.items = {
            { "Install game now", ACT_EXP_INSTALL },
            { "Open folder", ACT_EXP_OPEN_DIR },
            { entry.scanned ? "Remove from scan list" : "Add folder to scan list", ACT_EXP_TOGGLE_SCAN },
        };
    } else if (entry.directory) {
        menu.items = {
            { "Open folder", ACT_EXP_OPEN_DIR },
            { "Install from folder", ACT_EXP_INSTALL_FOLDER },
            { entry.scanned ? "Remove from scan list" : "Add folder to scan list", ACT_EXP_TOGGLE_SCAN },
        };
    } else {
        menu.items = { { "Install now", ACT_EXP_INSTALL } };
        if (entry.kind == "PKG")
            menu.items.push_back({ "Install with zRIF key...", ACT_EXP_INSTALL_ZRIF });
        if (m_explorer.listing.has_installables)
            menu.items.push_back({ "Install all in this folder", ACT_EXP_INSTALL_CURRENT_FOLDER });
    }
    m_menu = std::move(menu);
}

void Frontend::open_explorer_smb_menu(const ExplorerSmb &share, const Rect &anchor) {
    Menu menu;
    menu.open = true;
    menu.t = 0.f;
    menu.anchor = anchor;
    menu.target = share.id;
    menu.name = share.name.empty() ? (share.server + " / " + share.share) : share.name;
    if (share.state == 2)
        menu.items.push_back({ "Disconnect", ACT_EXP_SMB_DISCONNECT });
    else
        menu.items.push_back({ "Connect", ACT_EXP_SMB_CONNECT });
    menu.items.push_back({ "Edit share...", ACT_EXP_SMB_EDIT });
    menu.items.push_back({ "Delete share", ACT_EXP_SMB_DELETE, true });
    m_menu = std::move(menu);
}

void Frontend::update_explorer(float dt) {
    if (m_host.explorer_available())
        explorer_refresh_state();
    m_explorer.t = m_explorer.open ? std::min(1.f, m_explorer.t + dt / 0.24f) : std::max(0.f, m_explorer.t - dt / 0.18f);
    if (m_explorer.toast_timer > 0.f)
        m_explorer.toast_timer = std::max(0.f, m_explorer.toast_timer - dt);
    if (!m_explorer.open)
        return;

    // Receive async directory listings.
    ExplorerListing fresh;
    if (m_host.explorer_take_listing(fresh) && fresh.path == m_explorer.current_path) {
        m_explorer.listing = std::move(fresh);
        const int max_idx = std::max(0, explorer_list_count() - 1);
        if (!m_explorer.came_from.empty()) {
            const auto &entries = m_explorer.listing.entries;
            const auto left = std::find_if(entries.begin(), entries.end(), [&](const ExplorerEntry &e) { return e.path == m_explorer.came_from; });
            if (left != entries.end())
                m_explorer.list_focus = static_cast<int>(left - entries.begin()) + (explorer_at_root(m_explorer.current_path) ? 0 : 1);
            m_explorer.came_from.clear();
        }
        m_explorer.list_focus = std::clamp(m_explorer.list_focus, 0, max_idx);
    }

    // Receive async SMB test/save results.
    if (m_explorer.smb_testing) {
        bool ok = false;
        std::string msg, saved_id;
        if (m_host.explorer_smb_test_done(ok, msg, saved_id)) {
            m_explorer.smb_testing = false;
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            if (ok) {
                m_explorer.sub = ExplorerSub::browse;
                m_explorer.pane = 1;
                explorer_toast(msg.empty() ? std::string(m_lang("SMB share connected and saved.")) : m_lang("Connected to {}.", msg));
                for (const ExplorerSmb &s : m_explorer.state.smb) {
                    if (s.id == saved_id) {
                        explorer_navigate(s.browse_path.empty() ? s.root_path : s.browse_path);
                        break;
                    }
                }
            } else {
                m_explorer.smb_status = msg.empty() ? std::string(m_lang("Could not connect to SMB share.")) : msg;
            }
        }
    }

    // Smooth auto-scroll toward focused row.
    if (m_explorer.sub == ExplorerSub::browse) {
        // The sidebar follows its focused row once there are more sources than fit.
        float side = m_explorer.side_scroll;
        for (const auto &[idx, rect] : m_explorer.side_hits) {
            if (idx != m_explorer.side_focus)
                continue;
            const float top = EXP_CARD.y + 18.f, bottom = EXP_CARD.y + EXP_CARD.h - 18.f;
            if (rect.y < top)
                side -= top - rect.y;
            else if (rect.y + rect.h > bottom)
                side += rect.y + rect.h - bottom;
        }
        side = m_explorer.side_focus == 0 ? 0.f : std::clamp(side, 0.f, explorer_side_max());
        m_explorer.side_scroll = approach(m_explorer.side_scroll, side, 18.f, dt);

        if (!m_explorer_list_fling.busy()) {
            const float view_h = EXP_CARD.h - EXP_HEADER_H - 16.f;
            const float row_y = m_explorer.list_focus * EXP_ROW_H;
            float target = m_explorer.list_scroll;
            if (row_y < target)
                target = row_y;
            if (row_y + EXP_ROW_H > target + view_h)
                target = row_y + EXP_ROW_H - view_h;
            target = std::clamp(target, 0.f, explorer_list_max());
            m_explorer.list_scroll = approach(m_explorer.list_scroll, target, 18.f, dt);
        }
    } else if (m_explorer.sub == ExplorerSub::scan_list && !m_explorer_list_fling.busy()) {
        const float view_h = EXP_SCAN_CARD.h - EXP_SCAN_HEADER_H - 20.f;
        const float row_y = m_explorer.scan_focus * EXP_SCAN_ROW_H;
        float target = m_explorer.scan_scroll;
        if (row_y < target)
            target = row_y;
        if (row_y + EXP_SCAN_ROW_H > target + view_h)
            target = row_y + EXP_SCAN_ROW_H - view_h;
        target = std::clamp(target, 0.f, explorer_scan_max());
        m_explorer.scan_scroll = approach(m_explorer.scan_scroll, target, 18.f, dt);
    }
}

void Frontend::handle_explorer(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (m_explorer.sub == ExplorerSub::smb_form) {
        if (pressed & BUTTON_B) {
            if (m_explorer.smb_testing) {
                m_host.explorer_smb_cancel();
                m_explorer.smb_testing = false;
                m_explorer.smb_status = std::string(m_lang("Cancelled."));
            } else {
                m_explorer.sub = ExplorerSub::browse;
            }
            return;
        }
        if (m_explorer.smb_testing)
            return;
        if (repeated & BUTTON_UP)
            m_explorer.smb_focus = std::max(0, m_explorer.smb_focus - 1);
        if (repeated & BUTTON_DOWN)
            m_explorer.smb_focus = std::min(EXP_SMB_FIELDS - 1, m_explorer.smb_focus + 1);

        const auto edit_field = [this](int idx) {
            ExplorerSmb &d = m_explorer.smb_draft;
            switch (idx) {
            case 0: m_host.edit_text(std::string(m_lang("Display name (optional)")), d.name, 48); break;
            case 1: m_host.edit_text(std::string(m_lang("Server IP or hostname")), d.server, 128); break;
            case 2: m_host.edit_text(std::string(m_lang("Share name")), d.share, 128); break;
            case 3: m_host.edit_text(std::string(m_lang("Subfolder (optional)")), d.path, 256); break;
            case 4: m_host.edit_text(std::string(m_lang("Username (blank for Guest)")), d.user, 64); break;
            case 5: m_host.edit_text(std::string(m_lang("Password (optional)")), d.password, 128); break;
            case 6: m_host.edit_text(std::string(m_lang("Domain / Workgroup (optional)")), d.domain, 64); break;
            case 7: d.auto_mount = !d.auto_mount; break;
            }
            m_explorer.smb_status.clear();
        };

        const auto submit = [this]() {
            if (m_explorer.smb_draft.server.empty() || m_explorer.smb_draft.share.empty()) {
                m_explorer.smb_status = std::string(m_lang("Please enter both Server / IP and Share name."));
                return;
            }
            m_explorer.smb_testing = true;
            m_explorer.smb_status = std::string(m_lang("Testing SMB2 connection..."));
            m_host.explorer_smb_save_and_test(m_explorer.smb_draft);
        };

        if (pressed & BUTTON_A) {
            edit_field(m_explorer.smb_focus);
            return;
        }
        if (pressed & BUTTON_Y) {
            submit();
            return;
        }
        if (tapped(input)) {
            const float list_y = EXP_SMB_CARD.y + EXP_SMB_HEADER_H + 8.f;
            for (int i = 0; i < EXP_SMB_FIELDS; ++i) {
                const Rect r{ EXP_SMB_CARD.x + 18.f, list_y + i * EXP_SMB_ROW_H, EXP_SMB_CARD.w - 36.f, EXP_SMB_ROW_H };
                if (inside(r, input.touch_x, input.touch_y)) {
                    m_explorer.smb_focus = i;
                    edit_field(i);
                    return;
                }
            }
            const float fy = EXP_SMB_CARD.y + EXP_SMB_CARD.h - EXP_SMB_FOOTER_H + 14.f;
            const Rect cancel_r{ EXP_SMB_CARD.x + 28.f, fy, 150.f, 44.f };
            const Rect save_r{ EXP_SMB_CARD.x + EXP_SMB_CARD.w - 28.f - 210.f, fy, 210.f, 44.f };
            const Rect del_r{ save_r.x - 14.f - 130.f, fy, 130.f, 44.f };
            if (inside(cancel_r, input.touch_x, input.touch_y)) {
                m_explorer.sub = ExplorerSub::browse;
            } else if (inside(save_r, input.touch_x, input.touch_y)) {
                submit();
            } else if (m_explorer.smb_editing && inside(del_r, input.touch_x, input.touch_y)) {
                m_menu.target = m_explorer.smb_draft.id;
                m_menu.name = m_explorer.smb_draft.name.empty() ? m_explorer.smb_draft.server : m_explorer.smb_draft.name;
                act(ACT_EXP_SMB_DELETE);
            }
        }
        return;
    }

    if (m_explorer.sub == ExplorerSub::scan_list) {
        const int n = static_cast<int>(m_explorer.state.scan_folders.size());
        if (pressed & BUTTON_B) {
            m_explorer.sub = ExplorerSub::browse;
            return;
        }
        if (repeated & BUTTON_UP)
            m_explorer.scan_focus = std::max(0, m_explorer.scan_focus - 1);
        if (repeated & BUTTON_DOWN)
            m_explorer.scan_focus = std::min(std::max(0, n - 1), m_explorer.scan_focus + 1);
        const auto remove_at = [this](int idx) {
            if (idx <= 0 || idx >= static_cast<int>(m_explorer.state.scan_folders.size()))
                return;
            if (m_explorer.state.scan_folders[idx].builtin)
                return;
            if (m_host.explorer_remove_scan(static_cast<size_t>(idx - 1))) {
                m_explorer.state_loaded = false;
                explorer_refresh_state();
                m_explorer.scan_focus = std::clamp(m_explorer.scan_focus, 0, std::max(0, static_cast<int>(m_explorer.state.scan_folders.size()) - 1));
                explorer_toast(std::string(m_lang("Removed folder from Library scan list.")));
                m_host.explorer_browse(m_explorer.current_path);
            }
        };
        if (pressed & (BUTTON_X | BUTTON_A)) {
            if (m_explorer.scan_focus >= 0 && m_explorer.scan_focus < n) {
                const ExplorerScanFolder &sf = m_explorer.state.scan_folders[m_explorer.scan_focus];
                if ((pressed & BUTTON_X) && !sf.builtin) {
                    remove_at(m_explorer.scan_focus);
                } else if ((pressed & BUTTON_A) && !sf.resolved_path.empty()) {
                    m_explorer.sub = ExplorerSub::browse;
                    m_explorer.pane = 1;
                    explorer_navigate(sf.resolved_path);
                }
            }
            return;
        }
        if (tapped(input)) {
            const float list_y = EXP_SCAN_CARD.y + EXP_SCAN_HEADER_H + 8.f;
            for (int i = 0; i < n; ++i) {
                const float y = list_y + i * EXP_SCAN_ROW_H - m_explorer.scan_scroll;
                const Rect row{ EXP_SCAN_CARD.x + 18.f, y + 3.f, EXP_SCAN_CARD.w - 36.f, EXP_SCAN_ROW_H - 6.f };
                if (!inside(row, input.touch_x, input.touch_y))
                    continue;
                m_explorer.scan_focus = i;
                if (!m_explorer.state.scan_folders[i].resolved_path.empty()) {
                    m_explorer.sub = ExplorerSub::browse;
                    m_explorer.pane = 1;
                    explorer_navigate(m_explorer.state.scan_folders[i].resolved_path);
                }
                return;
            }
        }
        return;
    }

    // --- ExplorerSub::browse ---
    const auto activate_sidebar = [this](int idx) {
        if (idx < 0 || idx >= static_cast<int>(m_explorer.sidebar.size()))
            return;
        const ExplorerSidebar item = m_explorer.sidebar[idx];
        if (item.kind == ExplorerSidebar::sd || item.kind == ExplorerSidebar::usb) {
            m_explorer.pane = 1;
            explorer_navigate(item.path);
        } else if (item.kind == ExplorerSidebar::smb && item.index >= 0 && item.index < static_cast<int>(m_explorer.state.smb.size())) {
            const ExplorerSmb s = m_explorer.state.smb[item.index];
            if (s.state == 2) {
                m_explorer.pane = 1;
                explorer_navigate(s.browse_path.empty() ? s.root_path : s.browse_path);
            } else if (s.state != 1) {
                m_explorer.pending_smb_id = s.id;
                m_host.explorer_smb_connect(s.id);
                explorer_toast(m_lang("Connecting to {}...", s.name.empty() ? s.server : s.name));
            }
        } else if (item.kind == ExplorerSidebar::add_smb) {
            open_explorer_smb_form(nullptr);
        } else if (item.kind == ExplorerSidebar::scan_list) {
            open_explorer_scan_list();
        }
    };

    const auto toggle_current_scan = [this]() {
        if (m_explorer.listing.is_builtin_scan) {
            explorer_toast(std::string(m_lang("Default install folder is always scanned.")));
            return;
        }
        if (!m_explorer.listing.can_scan) {
            explorer_toast(std::string(m_lang("Open a subfolder to add it to the scan list.")));
            return;
        }
        const bool was_scanned = m_explorer.listing.is_custom_scan;
        if (m_host.explorer_toggle_scan(m_explorer.current_path)) {
            m_explorer.listing.is_custom_scan = !was_scanned;
            m_explorer.state_loaded = false;
            explorer_refresh_state();
            explorer_toast(std::string(m_lang(was_scanned ? "Removed folder from Library scan list." : "Added folder to Library scan list.")));
        }
    };

    if (pressed & BUTTON_B) {
        if (m_explorer.pane == 1) {
            const std::string parent = explorer_parent_path(m_explorer.current_path);
            if (!parent.empty())
                explorer_navigate(parent);
            else
                m_explorer.pane = 0;
        } else {
            close_explorer();
        }
        return;
    }

    if (pressed & BUTTON_Y) {
        toggle_current_scan();
        return;
    }

    if (pressed & BUTTON_LEFT) {
        m_explorer.pane = 0;
        return;
    }
    if (pressed & BUTTON_RIGHT) {
        m_explorer.pane = 1;
        return;
    }

    if (m_explorer.pane == 0) {
        const int n = static_cast<int>(m_explorer.sidebar.size());
        if (repeated & BUTTON_UP)
            m_explorer.side_focus = std::max(0, m_explorer.side_focus - 1);
        if (repeated & BUTTON_DOWN)
            m_explorer.side_focus = std::min(std::max(0, n - 1), m_explorer.side_focus + 1);
        if (pressed & BUTTON_A) {
            activate_sidebar(m_explorer.side_focus);
            return;
        }
        if (pressed & BUTTON_X && m_explorer.side_focus >= 0 && m_explorer.side_focus < n) {
            const ExplorerSidebar &item = m_explorer.sidebar[m_explorer.side_focus];
            const Rect anchor{ EXP_CARD.x + EXP_SIDE_W, EXP_CARD.y + 120.f, 40.f, 40.f };
            if (item.kind == ExplorerSidebar::usb && item.index >= 0 && item.index < static_cast<int>(m_explorer.state.usb.size())) {
                const ExplorerUsb &u = m_explorer.state.usb[item.index];
                m_menu.target = u.id;
                m_menu.name = u.label;
                act(ACT_EXP_USB_EJECT);
            } else if (item.kind == ExplorerSidebar::smb && item.index >= 0 && item.index < static_cast<int>(m_explorer.state.smb.size())) {
                open_explorer_smb_menu(m_explorer.state.smb[item.index], anchor);
            }
            return;
        }
    } else {
        const int total = explorer_list_count();
        const bool has_up = !explorer_at_root(m_explorer.current_path);
        if (repeated & BUTTON_UP)
            m_explorer.list_focus = std::max(0, m_explorer.list_focus - 1);
        if (repeated & BUTTON_DOWN)
            m_explorer.list_focus = std::min(std::max(0, total - 1), m_explorer.list_focus + 1);

        const auto row_rect_at = [&](int idx) -> Rect {
            const float list_x = EXP_CARD.x + EXP_SIDE_W + 14.f;
            const float list_w = EXP_CARD.w - EXP_SIDE_W - 28.f;
            const float list_y = EXP_CARD.y + EXP_HEADER_H + 8.f;
            return { list_x, list_y + idx * EXP_ROW_H - m_explorer.list_scroll, list_w, EXP_ROW_H };
        };

        if (pressed & BUTTON_A && total > 0 && !m_explorer.listing.busy) {
            if (has_up && m_explorer.list_focus == 0) {
                explorer_navigate(explorer_parent_path(m_explorer.current_path));
                return;
            }
            const int ei = m_explorer.list_focus - (has_up ? 1 : 0);
            if (ei >= 0 && ei < static_cast<int>(m_explorer.listing.entries.size())) {
                const ExplorerEntry e = m_explorer.listing.entries[ei];
                if (e.directory && !e.game_dump)
                    explorer_navigate(e.path);
                else
                    open_explorer_entry_menu(e, row_rect_at(m_explorer.list_focus));
            }
            return;
        }
        if (pressed & BUTTON_X && !m_explorer.listing.busy) {
            const int ei = m_explorer.list_focus - (has_up ? 1 : 0);
            if (ei >= 0 && ei < static_cast<int>(m_explorer.listing.entries.size())) {
                open_explorer_entry_menu(m_explorer.listing.entries[ei], row_rect_at(m_explorer.list_focus));
            } else if (m_explorer.listing.has_installables) {
                Menu menu;
                menu.open = true;
                menu.t = 0.f;
                menu.anchor = { EXP_CARD.x + EXP_SIDE_W + 100.f, EXP_CARD.y + EXP_HEADER_H + 20.f, 200.f, 40.f };
                menu.target = m_explorer.current_path;
                menu.name = explorer_breadcrumbs(m_explorer.current_path);
                menu.items = { { "Install all in this folder", ACT_EXP_INSTALL_CURRENT_FOLDER } };
                m_menu = std::move(menu);
            }
            return;
        }
    }

    if (tapped(input)) {
        // Tap inside Left Sidebar.
        const Rect side_rect{ EXP_CARD.x, EXP_CARD.y, EXP_SIDE_W, EXP_CARD.h };
        if (inside(side_rect, input.touch_x, input.touch_y)) {
            m_explorer.pane = 0;
            for (const auto &[idx, rect] : m_explorer.side_hits) {
                if (!inside(rect, input.touch_x, input.touch_y))
                    continue;
                m_explorer.side_focus = idx;
                activate_sidebar(idx);
                return;
            }
            return;
        }
        // Tap inside Right File List.
        const Rect list_view{ EXP_CARD.x + EXP_SIDE_W, EXP_CARD.y + EXP_HEADER_H, EXP_CARD.w - EXP_SIDE_W, EXP_CARD.h - EXP_HEADER_H };
        if (inside(list_view, input.touch_x, input.touch_y) && !m_explorer.listing.busy) {
            m_explorer.pane = 1;
            const bool has_up = !explorer_at_root(m_explorer.current_path);
            const int total = explorer_list_count();
            const float list_y = EXP_CARD.y + EXP_HEADER_H + 8.f;
            for (int i = 0; i < total; ++i) {
                const Rect r{ EXP_CARD.x + EXP_SIDE_W + 14.f, list_y + i * EXP_ROW_H - m_explorer.list_scroll,
                    EXP_CARD.w - EXP_SIDE_W - 28.f, EXP_ROW_H };
                if (!inside(r, input.touch_x, input.touch_y))
                    continue;
                m_explorer.list_focus = i;
                if (has_up && i == 0) {
                    explorer_navigate(explorer_parent_path(m_explorer.current_path));
                } else {
                    const ExplorerEntry e = m_explorer.listing.entries[i - (has_up ? 1 : 0)];
                    if (e.directory && !e.game_dump)
                        explorer_navigate(e.path);
                    else
                        open_explorer_entry_menu(e, r);
                }
                return;
            }
        }
    }
}

void Frontend::draw_explorer() {
    const float t = ease_out(m_explorer.t);
    m_gfx.rect({ 0, 0, SCREEN_W, SCREEN_H }, { 0, 0, 0, 0.34f * t }, { 0, 0, 0, 0.44f * t });

    if (m_explorer.sub == ExplorerSub::smb_form) {
        const Rect &card = EXP_SMB_CARD;
        m_gfx.set_transform({ lerp(0.96f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
        m_look.glass(card, 28.f, 1.f, 0.56f);

        m_look.text_shadowed(m_explorer.smb_editing ? "Edit SMB share" : "Add SMB share", card.x + 30.f, card.y + 40.f, 24.f, WHITE, Align::left, true);
        if (!m_explorer.smb_status.empty()) {
            const Color sc = m_explorer.smb_testing ? Color::hex(0xffd08f) : Color::hex(0xff9b93);
            m_fonts.draw_raw(m_explorer.smb_status, card.x + card.w - 30.f, card.y + 40.f, 15.f, sc, Align::right, true, 460.f);
        }
        m_gfx.rect({ card.x + 18.f, card.y + EXP_SMB_HEADER_H, card.w - 36.f, 1.f }, SEPARATOR, SEPARATOR);

        const ExplorerSmb &d = m_explorer.smb_draft;
        const char *const labels[EXP_SMB_FIELDS] = {
            "Display name", "Server / IP", "Share name", "Subfolder",
            "Username", "Password", "Domain / Workgroup", "Auto-connect on startup"
        };
        const std::string values[EXP_SMB_FIELDS] = {
            d.name.empty() ? std::string("Optional") : d.name,
            d.server.empty() ? std::string("Required (e.g. 192.168.1.50)") : d.server,
            d.share.empty() ? std::string("Required") : d.share,
            d.path.empty() ? std::string("Optional") : d.path,
            d.user.empty() ? std::string("Guest (blank)") : d.user,
            d.password.empty() ? std::string("None") : std::string("\u2022\u2022\u2022\u2022\u2022\u2022"),
            d.domain.empty() ? std::string("Optional") : d.domain,
            {}
        };
        const bool is_set[EXP_SMB_FIELDS] = {
            !d.name.empty(), !d.server.empty(), !d.share.empty(), !d.path.empty(),
            !d.user.empty(), !d.password.empty(), !d.domain.empty(), true
        };

        const float list_y = card.y + EXP_SMB_HEADER_H + 8.f;
        for (int i = 0; i < EXP_SMB_FIELDS; ++i) {
            const float y = list_y + i * EXP_SMB_ROW_H;
            const float mid = y + EXP_SMB_ROW_H * 0.5f;
            const bool sel = (i == m_explorer.smb_focus && !m_menu.open && !m_question.open);
            if (sel)
                draw_row_highlight({ card.x + 16.f, y + 2.f, card.w - 32.f, EXP_SMB_ROW_H - 4.f }, 1.f);
            else if (i > 0)
                m_gfx.rect({ card.x + 30.f, y, card.w - 60.f, 1.f }, SEPARATOR, SEPARATOR);

            m_fonts.draw(labels[i], card.x + 34.f, mid + m_fonts.cap_height(18.f) * 0.5f, 18.f, sel ? WHITE : Color{ 1, 1, 1, 0.86f });
            const float right = card.x + card.w - 34.f;
            if (i == 7) {
                const Rect track{ right - 54.f, mid - 14.f, 54.f, 28.f };
                m_gfx.rounded_rect(track, 14.f, d.auto_mount ? accent().color : Color{ 1, 1, 1, 0.2f }, d.auto_mount ? accent().deep : Color{ 1, 1, 1, 0.12f });
                m_gfx.rounded_rect(Rect::centered(d.auto_mount ? track.x + track.w - 14.f : track.x + 14.f, track.cy(), 22.f, 22.f), 11.f, WHITE);
            } else if (is_set[i]) {
                m_fonts.draw_raw(values[i], right, mid + m_fonts.cap_height(17.f) * 0.5f, 17.f, accent().light, Align::right, true, 440.f);
            } else {
                m_fonts.draw(values[i], right, mid + m_fonts.cap_height(17.f) * 0.5f, 17.f, Color{ 1, 1, 1, 0.36f }, Align::right, false, 440.f);
            }
        }

        const float fy = card.y + card.h - EXP_SMB_FOOTER_H;
        m_gfx.rect({ card.x + 18.f, fy, card.w - 36.f, 1.f }, SEPARATOR, SEPARATOR);
        m_look.pill({ card.x + 28.f, fy + 14.f, 150.f, 44.f }, "Cancel", 'B', false, false, 1.f);
        const Rect save_r{ card.x + card.w - 28.f - 210.f, fy + 14.f, 210.f, 44.f };
        if (m_explorer.smb_editing)
            m_look.pill({ save_r.x - 14.f - 130.f, fy + 14.f, 130.f, 44.f }, "Delete", 0, false, true, 1.f);
        m_look.pill(save_r, m_explorer.smb_testing ? "Connecting..." : "Test & Save", 'Y', true, false, 1.f);
        m_gfx.reset_transform();
        return;
    }

    if (m_explorer.sub == ExplorerSub::scan_list) {
        const Rect &card = EXP_SCAN_CARD;
        m_gfx.set_transform({ lerp(0.96f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
        m_look.glass(card, 28.f, 1.f, 0.54f);
        m_look.text_shadowed("Library scan folders", card.x + 30.f, card.y + 38.f, 24.f, WHITE, Align::left, true);
        m_fonts.draw("Scanned into Library \u203A Ready to Install. External folders are never modified.",
            card.x + 30.f, card.y + 62.f, 15.f, { 1, 1, 1, 0.54f }, Align::left, false, card.w - 60.f);
        m_gfx.rect({ card.x + 18.f, card.y + EXP_SCAN_HEADER_H, card.w - 36.f, 1.f }, SEPARATOR, SEPARATOR);

        const Rect view{ card.x, card.y + EXP_SCAN_HEADER_H + 6.f, card.w, card.h - EXP_SCAN_HEADER_H - 14.f };
        m_gfx.set_clip(&view);
        const float list_y = card.y + EXP_SCAN_HEADER_H + 8.f;
        for (int i = 0; i < static_cast<int>(m_explorer.state.scan_folders.size()); ++i) {
            const ExplorerScanFolder &sf = m_explorer.state.scan_folders[i];
            const float y = list_y + i * EXP_SCAN_ROW_H - m_explorer.scan_scroll;
            if (y + EXP_SCAN_ROW_H < view.y || y > view.y + view.h)
                continue;
            const Rect row{ card.x + 18.f, y + 3.f, card.w - 36.f, EXP_SCAN_ROW_H - 6.f };
            const bool sel = (i == m_explorer.scan_focus);
            if (sel) {
                m_gfx.rounded_rect(row, 16.f, { 1, 1, 1, 0.14f }, { 1, 1, 1, 0.06f });
                m_gfx.rounded_outline(row, 16.f, 2.f, { 1, 1, 1, 0.65f + 0.3f * pulse() });
            } else if (i > 0) {
                m_gfx.rect({ row.x + 16.f, y, row.w - 32.f, 1.f }, SEPARATOR, SEPARATOR);
            }
            const char *badge = sf.source == 1 ? "USB" : sf.source == 2 ? "SMB" : "SD";
            const Color bc = sf.source == 1 ? Color::hex(0x3bd688, 0.24f) : sf.source == 2 ? Color::hex(0x3fb8ff, 0.24f) : Color{ 1, 1, 1, 0.15f };
            const Color bt = sf.source == 1 ? Color::hex(0xa8f5ce) : sf.source == 2 ? Color::hex(0x9ee0ff) : WHITE;
            const Rect br{ row.x + 16.f, row.cy() - 12.f, 46.f, 24.f };
            m_gfx.rounded_rect(br, 12.f, bc);
            m_fonts.draw_raw(badge, br.cx(), br.cy() + m_fonts.cap_height(13.f, true) * 0.5f, 13.f, bt, Align::center, true);

            const float tx = br.x + br.w + 14.f;
            const float right_pad = sf.builtin ? 110.f : 24.f;
            std::string label = sf.label;
            if (sf.source == 0 && label.rfind("SD Card", 0) == 0)
                label.replace(0, 7, std::string(m_lang("SD Card")));
            m_fonts.draw_raw(label, tx, row.cy() - 4.f, 18.f, WHITE, Align::left, true, row.w - (tx - row.x) - right_pad);
            const bool offline = sf.resolved_path.empty();
            if (offline) {
                m_fonts.draw("Offline (skipped until connected)", tx, row.cy() + 18.f, 14.f, Color::hex(0xffc978),
                    Align::left, false, row.w - (tx - row.x) - right_pad);
            } else {
                m_fonts.draw_raw(sf.resolved_path, tx, row.cy() + 18.f, 14.f, Color{ 1, 1, 1, 0.48f },
                    Align::left, false, row.w - (tx - row.x) - right_pad);
            }

            if (sf.builtin) {
                m_fonts.draw("Built-in", row.x + row.w - 22.f, row.cy() + m_fonts.cap_height(15.f) * 0.5f, 15.f, { 1, 1, 1, 0.42f }, Align::right);
            }
        }
        m_gfx.set_clip(nullptr);
        m_gfx.reset_transform();
        return;
    }

    // --- ExplorerSub::browse (2-pane glass modal) ---
    const Rect &card = EXP_CARD;
    m_gfx.set_transform({ lerp(0.96f, 1.f, t), card.cx(), card.cy(), 0, 0, t });
    m_look.glass(card, 28.f, 1.f, 0.52f);

    // Subtle darker tint for Left Sidebar + crisp vertical divider.
    m_gfx.rounded_rect({ card.x + 1.f, card.y + 1.f, EXP_SIDE_W - 1.f, card.h - 2.f }, 27.f, { 0, 0, 0, 0.18f });
    m_gfx.rect({ card.x + EXP_SIDE_W, card.y + 14.f, 1.f, card.h - 28.f }, { 1, 1, 1, 0.11f }, { 1, 1, 1, 0.11f });

    // --- Left Sidebar ---
    m_explorer.side_hits.clear();
    const std::string active_dev = explorer_device_prefix(m_explorer.current_path);
    const Rect side_clip{ card.x + 6.f, card.y + 10.f, EXP_SIDE_W - 12.f, card.h - 20.f };
    m_gfx.set_clip(&side_clip);
    float sy = card.y + 18.f - m_explorer.side_scroll;
    bool drew_storage_hdr = false, drew_smb_hdr = false;
    for (int i = 0; i < static_cast<int>(m_explorer.sidebar.size()); ++i) {
        const ExplorerSidebar &item = m_explorer.sidebar[i];
        if (!drew_storage_hdr && item.kind == ExplorerSidebar::sd) {
            drew_storage_hdr = true;
            m_fonts.draw("STORAGE", card.x + 22.f, sy + 14.f, 13.f, accent().light, Align::left, true);
            sy += 24.f;
        }
        if (!drew_smb_hdr && (item.kind == ExplorerSidebar::smb || item.kind == ExplorerSidebar::add_smb)) {
            drew_smb_hdr = true;
            if (m_explorer.state.usb.empty()) {
                m_fonts.draw("No USB drive plugged in", card.x + 22.f, sy + 16.f, 13.f, { 1, 1, 1, 0.36f });
                sy += 26.f;
            }
            sy += 8.f;
            m_fonts.draw("NETWORK (SMB)", card.x + 22.f, sy + 14.f, 13.f, accent().light, Align::left, true);
            sy += 24.f;
        }
        if (item.kind == ExplorerSidebar::scan_list) {
            m_explorer.side_h = sy + m_explorer.side_scroll + 72.f - card.y;
            sy = std::max(sy + 10.f, card.y + card.h - 62.f);
            m_gfx.rect({ card.x + 18.f, sy - 8.f, EXP_SIDE_W - 36.f, 1.f }, SEPARATOR, SEPARATOR);
        }

        const float h = (item.kind == ExplorerSidebar::add_smb || item.kind == ExplorerSidebar::scan_list) ? 44.f : EXP_SIDE_ROW_H;
        const Rect r{ card.x + 12.f, sy, EXP_SIDE_W - 24.f, h };
        m_explorer.side_hits.push_back({ i, r });

        const bool focused = (m_explorer.pane == 0 && m_explorer.side_focus == i && !m_menu.open && !m_question.open);
        const bool active = !item.path.empty() && explorer_device_prefix(item.path) == active_dev;
        if (focused) {
            m_gfx.rounded_rect(r, 14.f, { 1, 1, 1, 0.16f }, { 1, 1, 1, 0.07f });
            m_gfx.rounded_outline(r, 14.f, 2.f, { 1, 1, 1, 0.68f + 0.3f * pulse() });
        } else if (active) {
            m_gfx.rounded_rect(r, 14.f, accent().color.with_alpha(0.22f), accent().deep.with_alpha(0.14f));
            m_gfx.rounded_outline(r, 14.f, 1.f, accent().light.with_alpha(0.45f));
        } else if (item.kind == ExplorerSidebar::add_smb || item.kind == ExplorerSidebar::scan_list) {
            m_gfx.rounded_rect(r, 14.f, { 1, 1, 1, 0.08f }, { 1, 1, 1, 0.03f });
            m_gfx.rounded_outline(r, 14.f, 1.f, { 1, 1, 1, 0.16f });
        }

        if (item.kind == ExplorerSidebar::add_smb) {
            m_fonts.draw(item.title, r.x + 14.f, r.cy() + m_fonts.cap_height(15.f, true) * 0.5f, 15.f, accent().light, Align::left, true);
        } else if (item.kind == ExplorerSidebar::scan_list) {
            m_fonts.draw(item.title, r.x + 14.f, r.cy() + m_fonts.cap_height(15.f, true) * 0.5f, 15.f, WHITE, Align::left, true, r.w - 60.f);
            const std::string cnt = std::to_string(m_explorer.state.scan_folders.size());
            const Rect pill{ r.x + r.w - 42.f, r.cy() - 11.f, 30.f, 22.f };
            m_gfx.rounded_rect(pill, 11.f, accent().color.with_alpha(0.35f));
            m_fonts.draw_raw(cnt, pill.cx(), pill.cy() + m_fonts.cap_height(13.f, true) * 0.5f, 13.f, accent().light, Align::center, true);
        } else {
            float tx = r.x + 12.f;
            if (item.kind == ExplorerSidebar::usb || item.kind == ExplorerSidebar::smb) {
                Color dot = Color::hex(0x4be38a);
                if (item.kind == ExplorerSidebar::smb && item.index >= 0 && item.index < static_cast<int>(m_explorer.state.smb.size())) {
                    const int st = m_explorer.state.smb[item.index].state;
                    dot = st == 2 ? Color::hex(0x4be38a)
                        : st == 1 ? Color::hex(0xffc978, 0.55f + 0.45f * pulse())
                        : st == 3 ? Color::hex(0xff7e76)
                                  : Color{ 1, 1, 1, 0.3f };
                }
                m_gfx.rounded_rect(Rect::centered(tx + 4.f, r.cy() - 8.f, 8.f, 8.f), 4.f, dot);
                tx += 14.f;
            }
            const float max_title = r.w - (tx - r.x) - 12.f;
            if (item.kind == ExplorerSidebar::sd)
                m_fonts.draw(item.title, tx, r.cy() - 3.f, 16.f, WHITE, Align::left, true, max_title);
            else
                m_fonts.draw_raw(item.title, tx, r.cy() - 3.f, 16.f, WHITE, Align::left, true, max_title);
            m_fonts.draw_raw(item.subtitle, r.x + 12.f, r.cy() + 16.f, 12.5f, { 1, 1, 1, 0.5f }, Align::left, false, r.w - 24.f);
        }
        sy += h + 6.f;
    }
    m_gfx.set_clip(nullptr);

    // --- Right Pane Header (Breadcrumbs) ---
    const float rx = card.x + EXP_SIDE_W;
    const float rw = card.w - EXP_SIDE_W;
    const std::string crumbs = explorer_breadcrumbs(m_explorer.current_path);
    const bool show_scanned_tag = m_explorer.listing.is_custom_scan || m_explorer.listing.is_builtin_scan;
    const float tag_w = show_scanned_tag ? (m_fonts.measure(m_explorer.listing.is_builtin_scan ? "Default" : "Scanned", 13.f, true) + 32.f) : 0.f;
    m_fonts.draw_raw(crumbs, rx + 24.f, card.y + EXP_HEADER_H * 0.5f + m_fonts.cap_height(19.f, true) * 0.5f, 19.f, WHITE, Align::left, true,
        std::max(140.f, rw - 48.f - tag_w));
    if (show_scanned_tag) {
        const char *tag = m_explorer.listing.is_builtin_scan ? "Default" : "Scanned";
        const float pw = m_fonts.measure(tag, 13.f, true) + 22.f;
        const Rect b{ rx + rw - 22.f - pw, card.y + (EXP_HEADER_H - 24.f) * 0.5f, pw, 24.f };
        m_gfx.rounded_rect(b, 12.f, m_explorer.listing.is_custom_scan ? accent().color.with_alpha(0.32f) : Color{ 1, 1, 1, 0.1f });
        m_fonts.draw(tag, b.cx(), b.cy() + m_fonts.cap_height(13.f, true) * 0.5f, 13.f,
            m_explorer.listing.is_custom_scan ? accent().light : Color{ 1, 1, 1, 0.65f }, Align::center, true);
    }

    m_gfx.rect({ rx + 14.f, card.y + EXP_HEADER_H, rw - 28.f, 1.f }, SEPARATOR, SEPARATOR);

    // --- Right Pane File & Folder List ---
    const Rect list_view{ rx, card.y + EXP_HEADER_H + 4.f, rw, card.h - EXP_HEADER_H - 12.f };
    m_gfx.set_clip(&list_view);
    if (m_explorer.listing.busy) {
        m_fonts.draw("Reading folder...", rx + rw * 0.5f, list_view.cy(), 19.f, { 1, 1, 1, 0.55f }, Align::center);
    } else if (!m_explorer.listing.error.empty()) {
        m_fonts.draw_raw(m_lang("Cannot open folder ({}).", m_explorer.listing.error),
            rx + rw * 0.5f, list_view.cy(), 18.f, Color::hex(0xffa69e), Align::center, false, rw - 60.f);
    } else if (explorer_list_count() == 0) {
        m_fonts.draw("No folders or Vita installable files here.", rx + rw * 0.5f, list_view.cy(), 18.f, { 1, 1, 1, 0.48f }, Align::center);
    } else {
        const bool has_up = !explorer_at_root(m_explorer.current_path);
        const int total = explorer_list_count();
        const float list_y = card.y + EXP_HEADER_H + 8.f;
        for (int i = 0; i < total; ++i) {
            const float y = list_y + i * EXP_ROW_H - m_explorer.list_scroll;
            if (y + EXP_ROW_H < list_view.y || y > list_view.y + list_view.h)
                continue;
            const Rect r{ rx + 14.f, y + 3.f, rw - 28.f, EXP_ROW_H - 6.f };
            const bool focused = (m_explorer.pane == 1 && m_explorer.list_focus == i && !m_menu.open && !m_question.open);
            if (focused) {
                m_gfx.rounded_rect(r, 15.f, { 1, 1, 1, 0.14f }, { 1, 1, 1, 0.06f });
                m_gfx.rounded_outline(r, 15.f, 2.f, { 1, 1, 1, 0.65f + 0.3f * pulse() });
            } else if (i > 0) {
                m_gfx.rect({ r.x + 56.f, y, r.w - 72.f, 1.f }, SEPARATOR, SEPARATOR);
            }

            if (has_up && i == 0) {
                const Rect ic{ r.x + 12.f, r.cy() - 18.f, 36.f, 36.f };
                m_gfx.rounded_rect(ic, 10.f, { 1, 1, 1, 0.1f });
                draw_chevron(ic.cx(), ic.cy(), 11.f, 1, WHITE);
                m_fonts.draw("Parent folder", r.x + 62.f, r.cy() + m_fonts.cap_height(17.f, true) * 0.5f, 17.f, { 1, 1, 1, 0.8f }, Align::left, true);
                continue;
            }

            const ExplorerEntry &e = m_explorer.listing.entries[i - (has_up ? 1 : 0)];
            const Rect ic{ r.x + 12.f, r.cy() - 19.f, 38.f, 38.f };
            if (e.game_dump) {
                m_gfx.rounded_rect(ic, 19.f, Color::hex(0x3ad885), Color::hex(0x168052));
                m_gfx.rounded_outline(ic, 19.f, 1.3f, { 1, 1, 1, 0.55f });
                m_fonts.draw_raw("V", ic.cx(), ic.cy() + m_fonts.cap_height(17.f, true) * 0.5f, 17.f, WHITE, Align::center, true);
            } else if (e.directory) {
                m_gfx.rounded_rect(ic, 11.f, Color::hex(0xffbe55, 0.18f));
                m_gfx.rounded_outline(ic, 11.f, 1.f, Color::hex(0xffd08f, 0.3f));
                draw_folder_glyph(ic.cx(), ic.cy() + 1.f, 20.f, Color::hex(0xffd08f));
            } else {
                m_gfx.rounded_rect(ic, 11.f, accent().color.with_alpha(0.22f));
                m_gfx.rounded_outline(ic, 11.f, 1.f, accent().light.with_alpha(0.35f));
                m_fonts.draw_raw(e.kind.empty() ? "FILE" : e.kind, ic.cx(), ic.cy() + m_fonts.cap_height(11.f, true) * 0.5f, 11.f, accent().light, Align::center, true);
            }

            const float tx = r.x + 62.f;
            const std::string right = e.directory ? std::string() : size_text(e.size);
            const float right_w = e.directory ? 44.f : (m_fonts.measure_raw(right, 15.f) + 28.f);

            const char *badge_text = e.game_dump ? "Vita game" : (e.scanned ? "Scanned" : nullptr);
            const float badge_w = badge_text ? (m_fonts.measure(badge_text, 12.f, true) + 26.f) : 0.f;
            const float name_max = std::max(100.f, r.w - (tx - r.x) - right_w - badge_w - 14.f);
            const bool has_detail = !e.detail.empty() || e.game_dump;
            const float drawn_w = m_fonts.draw_raw(e.name, tx, has_detail ? r.cy() - 4.f : r.cy() + m_fonts.cap_height(17.f, true) * 0.5f,
                17.f, WHITE, Align::left, true, name_max);

            if (badge_text) {
                const float bw = m_fonts.measure(badge_text, 12.f, true) + 18.f;
                const Rect b{ tx + std::min(drawn_w, name_max) + 10.f, (has_detail ? r.cy() - 10.f : r.cy()) - 10.f, bw, 21.f };
                if (e.game_dump) {
                    m_gfx.rounded_rect(b, 10.5f, Color::hex(0x3ad885, 0.22f));
                    m_gfx.rounded_outline(b, 10.5f, 1.f, Color::hex(0x8ff0b4, 0.38f));
                    m_fonts.draw(badge_text, b.cx(), b.cy() + m_fonts.cap_height(12.f, true) * 0.5f, 12.f, Color::hex(0xa8f5ce), Align::center, true);
                } else {
                    m_gfx.rounded_rect(b, 10.5f, accent().color.with_alpha(0.26f));
                    m_fonts.draw(badge_text, b.cx(), b.cy() + m_fonts.cap_height(12.f, true) * 0.5f, 12.f, accent().light, Align::center, true);
                }
            }

            if (has_detail) {
                const float detail_max = r.w - (tx - r.x) - right_w - 14.f;
                if (e.game_dump) {
                    if (e.detail.empty())
                        m_fonts.draw("Vita game dump", tx, r.cy() + 18.f, 13.5f, { 1, 1, 1, 0.54f }, Align::left, false, detail_max);
                    else
                        m_fonts.draw_raw(e.detail, tx, r.cy() + 18.f, 13.5f, { 1, 1, 1, 0.54f }, Align::left, false, detail_max);
                } else {
                    m_fonts.draw(e.detail, tx, r.cy() + 18.f, 13.5f, { 1, 1, 1, 0.54f }, Align::left, false, detail_max);
                }
            }

            if (!right.empty())
                m_fonts.draw_raw(right, r.x + r.w - 18.f, r.cy() + m_fonts.cap_height(15.f) * 0.5f, 15.f, { 1, 1, 1, 0.62f }, Align::right);
            else if (e.directory)
                draw_chevron(r.x + r.w - 22.f, r.cy(), 10.f, 0, { 1, 1, 1, 0.48f });
        }
    }
    m_gfx.set_clip(nullptr);

    // Scrollbar for right file list.
    const float max_s = explorer_list_max();
    if (max_s > 0.f) {
        const float vh = list_view.h;
        const float total_h = vh + max_s;
        const float bh = std::max(36.f, vh * vh / total_h);
        const float by = list_view.y + (vh - bh) * clamp01(m_explorer.list_scroll / max_s);
        m_gfx.rounded_rect({ card.x + card.w - 10.f, by, 4.f, bh }, 2.f, { 1, 1, 1, 0.24f });
    }

    // Transient toast banner at bottom center of Explorer.
    if (m_explorer.toast_timer > 0.f && !m_explorer.toast.empty()) {
        const float ta = clamp01(m_explorer.toast_timer / 0.35f);
        const float tw = m_fonts.measure_raw(m_explorer.toast, 15.f, true) + 42.f;
        const Rect tr = Rect::centered(card.cx(), card.y + card.h - 26.f, std::min(tw, card.w - 80.f), 36.f);
        m_look.glass(tr, 18.f, ta, 0.68f);
        m_fonts.draw_raw(m_explorer.toast, tr.cx(), tr.cy() + m_fonts.cap_height(15.f, true) * 0.5f, 15.f, WHITE.with_alpha(ta), Align::center, true, tr.w - 28.f);
    }

    m_gfx.reset_transform();
}

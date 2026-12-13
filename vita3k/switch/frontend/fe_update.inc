// Software Update: Settings' first page (as the Vita's Settings start with its
// System Update). It shows this Vista's version, or the newer one GitHub has
// with its changes and its release page, and installs that one here while the
// home screen goes on; Vista starts again after. Below, Xenosphere for the
// Atmosphère this Switch runs: only said, never installed from here (it is the
// console's own system; its page picks the right zip).
//
// A new Vista or Xenosphere build is told once, as a notice at the home
// screen's start; after that only the counts say it (on the Settings icon and
// this page's row) until it is installed. Offline nothing is said at all.
// #included in frontend.cpp.

bool Frontend::on_update_page() const {
    const auto &pages = m_settings.scope.pages;
    return m_settings.level == 1 && m_settings.page >= 0 && m_settings.page < static_cast<int>(pages.size())
        && pages[m_settings.page].screen == "update";
}

int Frontend::update_badges() const {
    int count = m_update.newer ? 1 : 0;
    if (m_update.xenosphere == 2 || m_update.xenosphere == 3)
        count++;
    return count;
}

// A count on a corner (updates waiting): white on red, as the HOME menu's.
void Frontend::draw_count_badge(int count, float cx, float cy, float alpha) {
    const std::string n = std::to_string(std::min(count, 99));
    const float w = std::max(30.f, m_fonts.measure(n, 15.f, true) + 16.f);
    m_gfx.rounded_rect(Rect::centered(cx, cy + 2.f, w + 2.f, 32.f), 16.f, { 0, 0, 0, 0.4f * alpha }, 8.f);
    m_gfx.rounded_rect(Rect::centered(cx, cy, w, 30.f), 15.f, Color::hex(0xff6a5c, alpha), Color::hex(0xd8382c, alpha));
    m_gfx.rounded_outline(Rect::centered(cx, cy, w, 30.f), 15.f, 1.5f, { 1, 1, 1, 0.9f * alpha });
    m_fonts.draw(n, cx, cy + m_fonts.cap_height(15.f, true) * 0.5f, 15.f, WHITE.with_alpha(alpha), Align::center, true);
}

// Once for each new Vista, and for each new Xenosphere build (or Atmosphère
// without it), when the screen is free: "Later" is the last word on it.
void Frontend::offer_update() {
    if (m_setup.open || m_question.open || m_menu.open || m_dialog.open || m_working.active || m_settings.open || m_patches.open || m_shop.open
        || m_popover.open || m_icon_picker.open || m_support.open || m_mode != Mode::home)
        return; // later, when the screen is free
    if (m_update.newer && !m_update_job.active && !m_update_job.installed && m_host.preference("update-seen") != m_update.tag) {
        m_host.set_preference("update-seen", m_update.tag);
        m_menu.target.clear();
        m_menu.name.clear();
        ask(m_lang("Vista {} is available", m_update.name),
            m_lang("This Switch has Vista {}. See what's new and install it in Settings > Software Update.", m_update.version), "View Update",
            ACT_VIEW_UPDATE, false);
        m_question.icon = 1;
        m_question.no = "Later";
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::notice);
        return;
    }
    const bool xenosphere = m_update.xenosphere == 2 || m_update.xenosphere == 3;
    if (xenosphere && !m_update.xenosphere_key.empty() && m_host.preference("xenosphere-seen") != m_update.xenosphere_key) {
        m_host.set_preference("xenosphere-seen", m_update.xenosphere_key);
        if (m_update.xenosphere == 3 && m_setup_shown)
            return; // setup has just said what games need
        m_menu.target.clear();
        m_menu.name.clear();
        if (m_update.xenosphere == 2)
            ask("A newer Xenosphere is out",
                m_lang("This Switch runs an older Xenosphere build for Atmosphère {}. Get the newest from its download page, copy what's in its "
                       "atmosphere folder into the SD card's atmosphere folder, and restart the Switch. Never replace or "
                       "delete the SD card's atmosphere folder itself.",
                    m_update.atmosphere),
                "Get Xenosphere", ACT_KERNEL_PAGE, false);
        else
            ask("Xenosphere needed", xenosphere_text(m_update.atmosphere), "Get Xenosphere", ACT_KERNEL_PAGE, false);
        m_question.icon = 2;
        m_question.no = "Later";
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::notice);
        return;
    }
    m_update_offer = false;
}

// Settings, on Software Update (from the notice).
void Frontend::open_update_page() {
    open_settings(-1);
    if (!m_settings.open)
        return;
    const auto &pages = m_settings.scope.pages;
    for (size_t i = 0; i < pages.size(); i++)
        if (pages[i].screen == "update") {
            m_settings.page = static_cast<int>(i);
            m_settings.saved_row = static_cast<int>(i);
            m_settings.level = 1;
            m_settings.row = 0;
            m_settings.scroll = 0;
            m_update_scroll = 0.f;
            m_host.check_update();
            return;
        }
}

void Frontend::start_update() {
    if (m_update_job.active || m_update_job.installed)
        return;
    if (!m_host.start_update()) {
        show_dialog("The update could not start.");
        return;
    }
    m_update_job = {};
    m_update_job.active = true;
    m_host.log("Software Update: installing Vista " + m_update.name);
}

void Frontend::finish_update(bool ok) {
    m_update_job.active = false;
    if (ok) {
        m_update_job.installed = true;
        m_menu.target.clear();
        m_menu.name.clear();
        ask(m_lang("Vista {} is installed", m_update.name),
            "Vista starts again to finish. Your games, saved data and settings stay as they are.", "Restart Now", ACT_RESTART, false);
        m_question.icon = 1;
        m_question.no = "Later";
        if (m_host.sounds_enabled())
            m_mixer.play(Sound::notice);
        return;
    }
    const std::string why = m_host.update_message();
    show_dialog(m_lang("Vista {} was not installed.", m_update.name) + " "
        + std::string(why.empty() ? m_lang("The details are in vista.log.") : std::string_view(why)));
}

// The release's page on GitHub (or the releases, for a build that has none).
void Frontend::open_release_page() {
    const std::string page = !m_update.page.empty() && (m_update.newer || m_update.current) ? m_update.page : std::string("https://github.com/aks796/Vista/releases");
    if (!m_host.open_web_page(page))
        show_dialog(m_lang("Open {} on a computer or phone.", page.substr(page.find("://") == std::string::npos ? 0 : page.find("://") + 3)), page);
}

std::vector<std::pair<char, const char *>> Frontend::update_hints() const {
    std::vector<std::pair<char, const char *>> hints;
    if (m_update_job.installed)
        hints.push_back({ 'A', "Restart Now" });
    else if (m_update_job.active) {
        // nothing for A while it downloads
    } else if (m_update.newer && m_update.installable)
        hints.push_back({ 'A', "Update Now" });
    else if (m_update.newer)
        hints.push_back({ 'A', "Release Page" });
    else if (!m_update.checking)
        hints.push_back({ 'A', "Check Again" });
    if (!(m_update.newer && !m_update.installable))
        hints.push_back({ 'Y', "Release Page" });
    if (m_update.xenosphere == 2 || m_update.xenosphere == 3)
        hints.push_back({ 'X', "Xenosphere" });
    hints.push_back({ 'B', "Back" });
    return hints;
}

void Frontend::handle_update_page(uint32_t pressed, uint32_t repeated, const Input &input) {
    if (repeated & BUTTON_DOWN)
        m_update_scroll += 60.f;
    if (repeated & BUTTON_UP)
        m_update_scroll -= 60.f;
    m_update_scroll = std::clamp(m_update_scroll, 0.f, std::max(0.f, m_update_content - m_update_view));
    const auto press = [this](char key) {
        if (key == 'A') {
            if (m_update_job.installed)
                act(ACT_RESTART);
            else if (m_update_job.active)
                return;
            else if (m_update.newer && m_update.installable)
                start_update();
            else if (m_update.newer)
                open_release_page();
            else if (!m_update.checking)
                m_host.check_update();
        } else if (key == 'Y') {
            open_release_page();
        } else if (key == 'X') {
            show_xenosphere_code();
        }
    };
    if (pressed & BUTTON_B) {
        m_settings.level = 0;
        m_settings.row = m_settings.saved_row;
        m_settings.scroll = 0;
    } else if (pressed & BUTTON_A) {
        press('A');
    } else if (pressed & BUTTON_Y) {
        press('Y');
    } else if ((pressed & BUTTON_X) && (m_update.xenosphere == 2 || m_update.xenosphere == 3)) {
        press('X');
    } else if (tapped(input)) {
        for (const auto &[key, rect] : m_update_buttons)
            if (inside(rect, input.touch_x, input.touch_y)) {
                press(static_cast<char>(key));
                break;
            }
    }
}

void Frontend::load_update_icons() {
    if (m_update_icons)
        return;
    m_update_icons = true;
    if (const Image icon = load_image(m_options.app_icon))
        m_vista_icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
    if (const Image icon = load_image(m_options.xenosphere_icon))
        m_xeno_icon = m_gfx.create_texture(icon.width, icon.height, icon.rgba.data(), true);
}

void Frontend::draw_update_page() {
    load_update_icons();
    const SoftwareUpdate &u = m_update;
    const Rect card{ CARD_X, CARD_Y, CARD_W, CARD_BOTTOM - CARD_Y };
    draw_glass(card, 20.f, 1.f);
    m_update_buttons.clear();
    const float x = CARD_X + 36.f, right = CARD_X + CARD_W - 36.f;

    // The Vista it is about: the newer one, or this one.
    const float top = CARD_Y + 24.f, icon_d = 80.f;
    if (m_vista_icon)
        m_gfx.image(m_vista_icon, { x, top, icon_d, icon_d }, 20.f, WHITE);
    else
        m_gfx.rounded_rect({ x, top, icon_d, icon_d }, 20.f, accent().color, accent().deep);
    m_gfx.rounded_outline({ x, top, icon_d, icon_d }, 20.f, 1.2f, { 1, 1, 1, 0.35f });
    const float tx = x + icon_d + 22.f, text_w = right - tx;
    m_fonts.draw("Vista " + (u.newer ? u.name : u.version), tx, top + 30.f, 27.f, WHITE, Align::left, true, text_w - 40.f);
    std::string line;
    Color ink = TEXT_DIM;
    if (m_update_job.installed) {
        line = "Installed. Vista starts again to finish.";
        ink = WHITE;
    } else if (m_update_job.active) {
        const float p = clamp01(m_update_job.progress);
        if (m_update_job.step == "Downloading" && u.size)
            line = m_lang("Downloading… {} of {}", size_text(static_cast<uint64_t>(static_cast<double>(u.size) * std::min(1.f, p / 0.85f))),
                size_text(u.size));
        else
            line = m_update_job.step == "Installing" ? "Installing…" : m_update_job.step == "Restarting" ? "Restarting…" : "Preparing…";
        ink = WHITE;
    } else if (u.newer) {
        line = "aks796";
        if (u.size)
            line += "  ·  " + size_text(u.size);
        if (!u.published.empty())
            line += "  ·  " + u.published;
    } else if (u.checking) {
        line = "Checking for an update…";
    } else if (u.reached) {
        line = "Vista is up to date";
    } else {
        line = "Vista could not check for an update";
    }
    m_fonts.draw(line, tx, top + 62.f, 18.f, ink, Align::left, false, text_w);
    if (m_update_job.active) {
        const Rect track{ tx, top + 76.f, text_w, 6.f };
        m_gfx.rounded_rect(track, 3.f, { 1, 1, 1, 0.18f });
        if (m_update_job.progress >= 0.f)
            m_gfx.rounded_rect({ track.x, track.y, track.w * clamp01(m_update_job.progress), track.h }, 3.f, accent().light, accent().color);
    }
    if (u.checking || m_update_job.active)
        draw_spinner(right - 16.f, top + 22.f, 12.f, 1.f);

    // Below: what is new (or in this version), its page last.
    const float list_top = top + icon_d + 20.f;
    m_gfx.rect({ CARD_X + 28.f, list_top, CARD_W - 56.f, 1.f }, SEPARATOR, SEPARATOR);
    const float xeno_top = CARD_BOTTOM - 150.f;
    const Rect view{ CARD_X, list_top + 1.f, CARD_W, xeno_top - list_top - 2.f };
    std::string heading, body;
    if (u.newer) {
        heading = "What's new";
        body = u.notes;
    } else if (u.current && !u.notes.empty()) {
        heading = "In this version";
        body = u.notes;
    } else {
        body = u.reached || u.checking ? "Vista checks GitHub for a new version each time it starts, and says so when there is one."
                                       : "Connect to the internet to check for an update. Vista checks each time it starts.";
    }
    struct Line {
        std::string text;
        float size;
        bool bold;
        Color color;
        float gap; // before it
    };
    std::vector<Line> lines;
    const float body_size = 19.f, body_w = right - x - 10.f;
    if (!heading.empty())
        lines.push_back({ heading, 21.f, true, WHITE, 0.f });
    float gap = heading.empty() ? 0.f : 8.f;
    std::istringstream paragraphs(body);
    for (std::string paragraph; std::getline(paragraphs, paragraph);) {
        if (paragraph.find_first_not_of(" \t\r") == std::string::npos) {
            gap = 12.f;
            continue;
        }
        for (const std::string &wrapped : m_fonts.wrap(paragraph, body_size, body_w)) {
            lines.push_back({ wrapped, body_size, false, Color{ 1, 1, 1, 0.86f }, gap });
            gap = 0.f;
        }
    }
    const std::string page = !u.page.empty() && (u.newer || u.current) ? u.page : std::string();
    if (!page.empty())
        lines.push_back({ page.substr(page.find("://") == std::string::npos ? 0 : page.find("://") + 3), 18.f, false, accent().light, 16.f });
    float content = 18.f;
    for (const Line &l : lines)
        content += l.gap + 29.f;
    content += 10.f;
    m_update_content = content;
    m_update_view = view.h;
    m_update_scroll = std::clamp(m_update_scroll, 0.f, std::max(0.f, content - view.h));
    m_gfx.set_clip(&view);
    float y = view.y + 18.f - m_update_scroll;
    for (const Line &l : lines) {
        y += l.gap;
        if (y + 29.f >= view.y && y <= view.y + view.h)
            m_fonts.draw(l.text, x, y + 21.f, l.size, l.color, Align::left, l.bold, body_w);
        y += 29.f;
    }
    m_gfx.set_clip(nullptr);
    if (content > view.h) {
        const float bar_h = std::max(36.f, view.h * view.h / content);
        const float bar_y = view.y + (view.h - bar_h) * clamp01(m_update_scroll / (content - view.h));
        m_gfx.rounded_rect({ CARD_X + CARD_W - 12.f, bar_y, 4.f, bar_h }, 2.f, { 1, 1, 1, 0.22f });
    }

    // Xenosphere, for the Atmosphère this Switch runs: said, never installed here.
    m_gfx.rect({ CARD_X + 28.f, xeno_top, CARD_W - 56.f, 1.f }, SEPARATOR, SEPARATOR);
    const float xeno_mid = xeno_top + 37.f, xeno_d = 44.f;
    if (m_xeno_icon)
        m_gfx.image(m_xeno_icon, Rect::centered(x + xeno_d * 0.5f, xeno_mid, xeno_d, xeno_d), 11.f, WHITE);
    m_fonts.draw("Xenosphere", x + xeno_d + 16.f, xeno_mid - 3.f, 20.f, WHITE, Align::left, true, 380.f);
    m_fonts.draw(u.atmosphere.empty() ? std::string("Atmosphère's version is not known") : m_lang("For Atmosphère {}", u.atmosphere),
        x + xeno_d + 16.f, xeno_mid + 21.f, 16.f, TEXT_DIM, Align::left, false, 380.f);
    const char *state = u.xenosphere == 1 ? "The newest build"
        : u.xenosphere == 2              ? "A newer build is out"
        : u.xenosphere == 3              ? "Not running"
        : u.checking                     ? "Checking…"
                                         : "";
    float state_right = right;
    if (u.xenosphere == 2 || u.xenosphere == 3) {
        const float w = m_fonts.measure("Download Page", 18.f) + 90.f;
        const Rect button{ right - w, xeno_mid - 22.f, w, 44.f };
        m_look.pill(button, "Download Page", 'X', false, false, 1.f);
        m_update_buttons.push_back({ 'X', button });
        state_right = button.x - 18.f;
    }
    if (*state) {
        const float w = m_fonts.draw(state, state_right, xeno_mid + m_fonts.cap_height(18.f) * 0.5f, 18.f,
            u.xenosphere == 2 || u.xenosphere == 3 ? WHITE : TEXT_DIM, Align::right, false, 300.f);
        if (u.xenosphere == 1)
            m_gfx.rounded_rect(Rect::centered(state_right - w - 14.f, xeno_mid, 9.f, 9.f), 4.5f, Color::hex(0x4fd16a), Color::hex(0x2fa64a));
        else if (u.xenosphere == 2 || u.xenosphere == 3)
            draw_count_badge(1, state_right - w - 26.f, xeno_mid, 1.f);
    }

    // Last: this build, when GitHub was asked, and what A does.
    const float foot_top = CARD_BOTTOM - 76.f, foot_mid = foot_top + 38.f;
    m_gfx.rect({ CARD_X + 28.f, foot_top, CARD_W - 56.f, 1.f }, SEPARATOR, SEPARATOR);
    std::string about = m_lang("This Switch: Vista {}", u.version);
    if (!u.build.empty())
        about += "  ·  " + m_lang("core {}", u.build);
    if (u.reached && u.checked > 0) {
        const int64_t ago = std::max<int64_t>(0, static_cast<int64_t>(std::time(nullptr)) - u.checked);
        about += "  ·  "
            + (ago < 60           ? std::string(m_lang("checked just now"))
                    : ago < 3600  ? m_lang("checked {} min ago", std::to_string(ago / 60))
                    : ago < 172800 ? m_lang("checked {} h ago", std::to_string(ago / 3600))
                                   : m_lang("checked {} days ago", std::to_string(ago / 86400)));
    }
    m_fonts.draw(about, x, foot_mid + m_fonts.cap_height(16.f) * 0.5f, 16.f, TEXT_DIM, Align::left, false, CARD_W * 0.58f);
    const char *primary = m_update_job.installed            ? "Restart Now"
        : m_update_job.active                              ? nullptr
        : u.newer && u.installable                         ? "Update Now"
        : u.newer                                          ? "Release Page"
        : !u.checking                                      ? "Check Again"
                                                           : nullptr;
    if (primary) {
        const bool lit = u.newer || m_update_job.installed;
        const float w = m_fonts.measure(primary, 19.f) + 96.f;
        const Rect button{ right - w, foot_mid - 25.f, w, 50.f };
        if (lit)
            m_look.focus_ring(button, 25.f, 1.f);
        m_look.pill(button, primary, 'A', lit, false, 1.f);
        m_update_buttons.push_back({ 'A', button });
    }
}

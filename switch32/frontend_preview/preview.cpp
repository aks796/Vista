// The 32-bit Switch build's home screen (vita3k/switch/frontend) on a desktop,
// to look at it without a console: SDL2 + OpenGL 3.3 core.
//
//   preview [--shots DIR --script "wait 1; shot home; press right; ..."] [--font F]
//           [--bold F] [--focus ID] [--notice TEXT] APP_DIR...
//
// Keys: arrows, Z = A, X = B, Y = Y, Return = +, Q / W = L / R. The mouse is
// the touch screen. A script (for screenshots) runs instead of the keyboard:
// wait SECONDS, press BUTTON, hold BUTTON SECONDS, tap X Y, drag X0 Y0 X1 Y1 SECONDS,
// shot NAME.

#include "../../vita3k/switch/frontend/fe_install.h"
#include "../../vita3k/switch/frontend/fe_look.h"
#include "../../vita3k/switch/frontend/fe_settings.h"
#include "../../vita3k/switch/frontend/frontend.h"

#include <SDL.h>
#include <glad/glad.h>

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <ctime>
#include <algorithm>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

namespace {

uint32_t button_of(const std::string &name) {
    static const std::pair<const char *, uint32_t> names[] = {
        { "up", vfe::BUTTON_UP }, { "down", vfe::BUTTON_DOWN }, { "left", vfe::BUTTON_LEFT }, { "right", vfe::BUTTON_RIGHT },
        { "a", vfe::BUTTON_A }, { "b", vfe::BUTTON_B }, { "x", vfe::BUTTON_X }, { "y", vfe::BUTTON_Y },
        { "l", vfe::BUTTON_L }, { "r", vfe::BUTTON_R }, { "plus", vfe::BUTTON_PLUS }, { "minus", vfe::BUTTON_MINUS }
    };
    for (const auto &[n, bit] : names)
        if (name == n)
            return bit;
    return 0;
}

class PreviewHost final : public vfe::Host {
public:
    PreviewHost(SDL_Window *window, std::string script, std::string shots)
        : m_window(window)
        , m_shots(std::move(shots)) {
        std::stringstream in(script);
        std::string step;
        while (std::getline(in, step, ';')) {
            std::stringstream words(step);
            Step s;
            words >> s.op >> s.arg >> s.arg2 >> s.arg3 >> s.arg4 >> s.arg5;
            if (!s.op.empty())
                m_steps.push_back(s);
        }
        m_scripted = !m_steps.empty();
    }

    bool poll(vfe::Input &input) override {
        SDL_Event event;
        while (SDL_PollEvent(&event))
            if (event.type == SDL_QUIT)
                return false;
        input = {};
        if (m_scripted)
            return run_script(input);
        const Uint8 *keys = SDL_GetKeyboardState(nullptr);
        const std::pair<SDL_Scancode, uint32_t> map[] = {
            { SDL_SCANCODE_UP, vfe::BUTTON_UP }, { SDL_SCANCODE_DOWN, vfe::BUTTON_DOWN },
            { SDL_SCANCODE_LEFT, vfe::BUTTON_LEFT }, { SDL_SCANCODE_RIGHT, vfe::BUTTON_RIGHT },
            { SDL_SCANCODE_Z, vfe::BUTTON_A }, { SDL_SCANCODE_X, vfe::BUTTON_B }, { SDL_SCANCODE_Y, vfe::BUTTON_Y },
            { SDL_SCANCODE_RETURN, vfe::BUTTON_PLUS }, { SDL_SCANCODE_Q, vfe::BUTTON_L }, { SDL_SCANCODE_W, vfe::BUTTON_R },
            { SDL_SCANCODE_C, vfe::BUTTON_X }, { SDL_SCANCODE_MINUS, vfe::BUTTON_MINUS }
        };
        for (const auto &[key, bit] : map)
            if (keys[key])
                input.held |= bit;
        int mx = 0, my = 0;
        if (SDL_GetMouseState(&mx, &my) & SDL_BUTTON(SDL_BUTTON_LEFT)) {
            int w = 0, h = 0;
            SDL_GetWindowSize(m_window, &w, &h);
            input.touching = true;
            input.touch_x = mx * 1280.f / w;
            input.touch_y = my * 720.f / h;
        }
        return true;
    }

    void present() override {
        if (!m_pending_shot.empty()) {
            int w = 0, h = 0;
            drawable_size(w, h);
            std::vector<uint8_t> pixels(static_cast<size_t>(w) * h * 4);
            glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
            std::vector<uint8_t> flipped(pixels.size());
            for (int y = 0; y < h; y++)
                std::memcpy(&flipped[static_cast<size_t>(y) * w * 4], &pixels[static_cast<size_t>(h - 1 - y) * w * 4], static_cast<size_t>(w) * 4);
            for (size_t i = 3; i < flipped.size(); i += 4)
                flipped[i] = 255;
            const std::string path = m_shots + "/" + m_pending_shot + ".png";
            stbi_write_png(path.c_str(), w, h, 4, flipped.data(), w * 4);
            std::printf("shot %s\n", path.c_str());
            m_pending_shot.clear();
        }
        SDL_GL_SwapWindow(m_window);
        m_frame++;
    }

    void drawable_size(int &width, int &height) override { SDL_GL_GetDrawableSize(m_window, &width, &height); }

    vfe::Status status() override {
        const std::time_t now = std::time(nullptr);
        const std::tm *local = std::localtime(&now);
        vfe::Status status;
        status.hour = local->tm_hour;
        status.minute = local->tm_min;
        status.year = local->tm_year + 1900;
        status.month = local->tm_mon + 1;
        status.day = local->tm_mday;
        status.weekday = local->tm_wday;
        status.hours_24 = global_value("sys-time-format") == "1";
        status.date_format = std::atoi(global_value("sys-date-format").c_str());
        status.battery = 76;
        return status;
    }

    // Settings kept in memory: the global values, and each game's own.
    bool load_settings(const std::string &title_id, vfe::SettingsScope &out) override {
        out = {};
        out.title_id = title_id;
        const auto own = m_games.find(title_id);
        out.own = !title_id.empty() && own != m_games.end();
        out.pages = vfe::settings_template(!title_id.empty());
        // PREVIEW_VITA_PAGES: that theme installed, as the console lists one.
        if (const char *pages = std::getenv("PREVIEW_VITA_PAGES"); pages && title_id.empty()) {
            const std::string first = std::string(pages).substr(0, std::string(pages).find(';'));
            for (auto &page : out.pages)
                for (auto &setting : page.settings) {
                    if (setting.key == "switch-home-vita-theme")
                        setting.choices.push_back({ "Test Theme", first + "\n" });
                    else if (setting.key == "switch-home-wallpaper")
                        setting.choices.push_back({ "Test Theme", first });
                }
        }
        for (auto &page : out.pages)
            for (auto &setting : page.settings) {
                const std::string global = global_value(setting.key);
                const std::string value = out.own && own->second.contains(setting.key) ? own->second.at(setting.key) : global;
                setting.value = vfe::choice_index(setting, value);
                if (!title_id.empty())
                    setting.global = vfe::choice_index(setting, global);
            }
        return true;
    }

    void save_settings(const vfe::SettingsScope &scope) override {
        auto &store = scope.title_id.empty() ? m_global : m_games[scope.title_id];
        for (const auto &page : scope.pages)
            for (const auto &setting : page.settings)
                store[setting.key] = setting.choices[setting.value].value;
        std::printf("saved %s settings\n", scope.title_id.empty() ? "global" : scope.title_id.c_str());
    }

    void reset_settings(const std::string &title_id) override { m_games.erase(title_id); }

    // Sound through SDL when the preview is used by hand; scripted runs are silent.
    void start_audio(vfe::Mixer &mixer) override {
        if (m_scripted || SDL_InitSubSystem(SDL_INIT_AUDIO) != 0)
            return;
        SDL_AudioSpec want{};
        want.freq = vfe::Mixer::RATE;
        want.format = AUDIO_S16SYS;
        want.channels = 2;
        want.samples = 512;
        want.userdata = &mixer;
        want.callback = [](void *mixer, Uint8 *stream, int bytes) {
            static_cast<vfe::Mixer *>(mixer)->render(reinterpret_cast<int16_t *>(stream), bytes / 4);
        };
        m_audio = SDL_OpenAudioDevice(nullptr, 0, &want, nullptr, 0);
        if (m_audio)
            SDL_PauseAudioDevice(m_audio, 0);
    }

    void stop_audio() override {
        if (!m_audio)
            return;
        SDL_CloseAudioDevice(m_audio);
        m_audio = 0;
    }

    void log(const std::string &line) override { std::fprintf(stderr, "%s\n", line.c_str()); }

    std::string preference(const std::string &key) override {
        if (key == "steamgriddb-key" && m_preferences[key].empty() && !std::getenv("PREVIEW_NO_KEY"))
            return "preview";
        // The one-time support ask only with PREVIEW_SUPPORT_ASK (the stand-in library has 13 hours played).
        if (key == "support-asked" && m_preferences[key].empty() && !std::getenv("PREVIEW_SUPPORT_ASK"))
            return "1";
        return m_preferences[key];
    }
    // PREVIEW_LOSSLESS=own: Lossless.dll is in Vista's own folder; fail: and can't be moved; both: in the shared one too.
    vfe::LosslessFile lossless_file() override {
        const char *state = std::getenv("PREVIEW_LOSSLESS");
        return !state ? vfe::LosslessFile::none : std::string(state) == "both" ? vfe::LosslessFile::both : vfe::LosslessFile::own;
    }
    bool share_lossless() override {
        std::printf("Lossless.dll moves\n");
        return std::string(std::getenv("PREVIEW_LOSSLESS")) == "own";
    }
    bool delete_own_lossless() override {
        std::printf("Vista's Lossless.dll is deleted\n");
        return true;
    }
    // PREVIEW_FOUND_KEYS="sphaira=KEY;tico=KEY": keys as if other apps had them.
    std::vector<vfe::FoundKey> find_steamgriddb_keys() override {
        std::vector<vfe::FoundKey> found;
        const char *keys = std::getenv("PREVIEW_FOUND_KEYS");
        std::stringstream in(keys ? keys : "");
        std::string item;
        while (std::getline(in, item, ';')) {
            const size_t eq = item.find('=');
            if (eq != std::string::npos)
                found.push_back({ item.substr(0, eq), item.substr(eq + 1) });
        }
        return found;
    }
    bool shortcuts_available() override { return true; }
    // The Store's themes: PREVIEW_THEMES names a list (id, title, tags,
    // downloads, picture file, tab separated, as the site's pages give them),
    // served 21 to a page, each 0.6 s after it is asked for. The second is installed.
    vfe::ThemeList m_theme_list;
    std::vector<vfe::StoreTheme> m_theme_rows;
    double m_theme_at = -1;
    std::vector<vfe::StoreTheme> theme_rows() {
        if (m_theme_rows.empty() && std::getenv("PREVIEW_THEMES")) {
            std::ifstream in(std::getenv("PREVIEW_THEMES"));
            for (std::string line; std::getline(in, line);) {
                vfe::StoreTheme theme;
                if (vfe::StoreTheme::from_line(line, theme)) {
                    theme.installed = m_theme_rows.size() == 1;
                    m_theme_rows.push_back(theme);
                }
            }
        }
        std::vector<vfe::StoreTheme> rows;
        std::string want = m_theme_list.search;
        std::transform(want.begin(), want.end(), want.begin(), ::tolower);
        for (const vfe::StoreTheme &theme : m_theme_rows) {
            std::string text = theme.title + " " + theme.tags;
            std::transform(text.begin(), text.end(), text.begin(), ::tolower);
            if (want.empty() || text.find(want) != std::string::npos)
                rows.push_back(theme);
        }
        if (m_theme_list.sort == 1)
            std::stable_sort(rows.begin(), rows.end(), [](const auto &a, const auto &b) { return a.downloads > b.downloads; });
        else if (m_theme_list.sort == 2)
            std::reverse(rows.begin(), rows.end());
        return rows;
    }
    void find_themes(int sort, const std::string &search) override {
        m_theme_list = {};
        m_theme_list.sort = sort;
        m_theme_list.search = search;
        m_theme_list.busy = true;
        m_theme_at = seconds() + 0.6;
    }
    void more_themes() override {
        if (m_theme_list.pages_read >= m_theme_list.pages)
            return;
        m_theme_list.busy = true;
        m_theme_at = seconds() + 0.6;
    }
    bool take_themes(vfe::ThemeList &out) override {
        if (m_theme_at < 0 || seconds() < m_theme_at)
            return false;
        m_theme_at = -1;
        const std::vector<vfe::StoreTheme> rows = theme_rows();
        m_theme_list.pages = static_cast<int>((rows.size() + 20) / 21);
        for (size_t i = m_theme_list.pages_read * 21; i < rows.size() && i < (m_theme_list.pages_read + 1) * 21u; i++)
            m_theme_list.themes.push_back(rows[i]);
        m_theme_list.pages_read++;
        m_theme_list.busy = false;
        out = m_theme_list;
        return true;
    }
    bool use_vita_theme(const std::string &theme) override {
        std::printf("use theme %s\n", theme.c_str());
        return true;
    }
    // A few of the real catalog's ports, in each state.
    bool m_store_sent = false;
    void scan_store() override { m_store_sent = false; }
    bool take_store(vfe::Store &out) override {
        if (m_store_sent)
            return false;
        m_store_sent = true;
        const std::string icons = std::string(PREVIEW_STORE_DIR) + "/icons/";
        const auto port = [&](const char *repo, const char *title, const char *author, const char *icon, const char *kind, const char *tag,
                              bool installed, bool update, const char *about) {
            vfe::StorePort p;
            p.repo = repo;
            p.title = title;
            p.name = title;
            p.author = author;
            p.kind = kind;
            p.tag = tag;
            p.published = "2026-11-02T10:00:00Z";
            p.icon = icon[0] ? icons + icon : "";
            p.installed = installed;
            p.update = update;
            p.description = about;
            p.url = std::string("https://github.com/") + repo;
            if (std::string(kind) == "vpk")
                p.assets.push_back({ "game.vpk", "", "ABCD00001", "01.00", 42u << 20 });
            out.ports.push_back(p);
        };
        out.ports.clear();
        // The real catalog, as build.sh exports it (ports.tsv), else a few made up.
        if (FILE *f = std::fopen((std::string(PREVIEW_STORE_DIR) + "/../../switch32/frontend_preview/build/ports.tsv").c_str(), "r")) {
            char line[8192];
            const std::string dir = std::string(PREVIEW_STORE_DIR) + "/";
            while (std::fgets(line, sizeof(line), f)) {
                std::vector<std::string> v;
                std::string field;
                for (const char *c = line; *c && *c != '\n'; c++) {
                    if (*c == '\t') {
                        v.push_back(field);
                        field.clear();
                    } else
                        field += *c;
                }
                v.push_back(field);
                if (v.size() < 16)
                    continue;
                vfe::StorePort p;
                p.repo = v[0];
                p.title = v[1];
                p.name = v[2];
                p.author = v[3];
                p.kind = v[4];
                p.tag = v[5];
                p.published = v[6];
                p.icon = v[7].empty() ? "" : dir + v[7];
                p.art = v[8].empty() ? "" : dir + v[8];
                p.summary = v[9];
                p.needs = v[10];
                p.needs_size = v[11];
                p.data_folder = v[12];
                p.downloads = std::strtoull(v[13].c_str(), nullptr, 10);
                p.free = v[14] == "1";
                p.category = v.size() > 16 ? v[16] : "";
                p.showcase = v.size() > 17 ? std::atoi(v[17].c_str()) : 0;
                p.prefer_official = v.size() > 18 && v[18] == "1";
                p.url = "https://github.com/" + p.repo;
                if (p.kind == "vpk")
                    p.assets.push_back({ p.name + ".vpk", "", "ABCD00001", "01.00", std::strtoull(v[15].c_str(), nullptr, 10) });
                p.installed = p.repo == "TheOfficialFloW/gtactw_vita" || p.repo == "fgsfdsfgs/max_vita";
                p.update = p.repo == "TheOfficialFloW/gtactw_vita";
                if (p.repo == "ZenoArrows/The-Simpsons-Hit-and-Run" && std::getenv("PREVIEW_WIDE_ART")) {
                    // Official art as the console fetches it (920x430), to see it fitted.
                    p.art = std::getenv("PREVIEW_WIDE_ART");
                    p.art_whole = true;
                    p.published = "2026-11-25T00:00:00Z"; // the newest: it is featured
                }
                if (p.repo == "TheOfficialFloW/gtactw_vita") {
                    // The preview's first game stands in for it, installed without its files.
                    p.assets.front().title_id = "PCSE00001";
                    p.data_folder = "ux0:data/gtacw/";
                    p.data_missing = true;
                }
                out.ports.push_back(p);
            }
            std::fclose(f);
        }
        if (FILE *f = std::fopen((std::string(PREVIEW_STORE_DIR) + "/../../switch32/frontend_preview/build/releases.tsv").c_str(), "r")) {
            static char line[16384];
            while (std::fgets(line, sizeof(line), f)) {
                std::vector<std::string> v(1);
                for (const char *c = line; *c && *c != '\n'; c++) {
                    if (*c == '\t')
                        v.emplace_back();
                    else if (*c == '\\' && c[1] == 'n') {
                        v.back() += '\n';
                        c++;
                    } else
                        v.back() += *c;
                }
                if (v.size() < 5)
                    continue;
                for (vfe::StorePort &p : out.ports)
                    if (p.repo == v[0])
                        p.releases.push_back({ v[1], v[2], v[3], v[4] });
            }
            std::fclose(f);
        }
        if (out.ports.empty()) {
            port("TheOfficialFloW/gtactw_vita", "GTA: Chinatown Wars", "TheOfficialFloW", "TheOfficialFloW_gtactw_vita.png", "vpk", "v1.2", true, true,
                "Grand Theft Auto: Chinatown Wars, the Android version, running on the Vita through a .so loader.");
            port("fgsfdsfgs/max_vita", "Max Payne", "fgsfdsfgs", "fgsfdsfgs_max_vita.png", "vpk", "r4", true, false, "Max Payne Mobile on the Vita.");
        }
        out.checked = true;
        return true;
    }
    // --setup: the first start's setup screens, nothing installed yet.
    bool m_setup = false;
    std::string m_name = "ak";
    bool setup_wanted() override { return m_setup; }
    bool m_offline = false; // --offline: the setup's download steps without internet
    bool online() override { return !m_offline; }
    bool m_no_xenosphere = false; // --no-xenosphere: a Switch on Atmosphère's own kernel
    bool vita_layout() override { return !m_no_xenosphere; }
    // --update newer|current|unsigned|offline (and --xenosphere 0..3): Software
    // Update as the console would find it; its install takes four seconds here.
    std::string m_update_state;
    int m_update_xenosphere = 1;
    bool m_update_sent = false;
    double m_update_started = -1;
    bool take_update(vfe::SoftwareUpdate &out) override {
        if (m_update_sent || m_update_state.empty())
            return false;
        m_update_sent = true;
        out = {};
        out.version = "1.0 RC2 beta (r117)";
        out.build = "3e5cb129";
        out.atmosphere = "1.12.2";
        out.xenosphere = m_update_xenosphere;
        out.xenosphere_key = "older:1.12.2:preview";
        if (m_update_state == "offline")
            return true;
        out.reached = true;
        out.checked = static_cast<int64_t>(std::time(nullptr)) - 7 * 60;
        out.name = m_update_state == "current" ? "1.0 RC2" : "1.0 RC3";
        out.tag = m_update_state == "current" ? "v1.0.0-rc2" : "v1.0.0-rc3";
        out.page = "https://github.com/aks796/Vista/releases/tag/" + out.tag;
        out.published = "2026-12-09";
        out.size = 54019628;
        out.newer = m_update_state != "current";
        out.current = m_update_state == "current";
        out.installable = m_update_state == "newer";
        out.notes = "Shader caches now go into one file per game, so big games no longer hit the SD card's folder limit and stop "
                    "compiling the same shaders again.\n\n\u2022 Software Update: see what's new and install it from Settings\n"
                    "\u2022 Xenosphere's state for your Atmosph\u00E8re\n\u2022 Need for Speed Most Wanted: small passes by default\n"
                    "\u2022 J-Stars Victory VS+: shader cache fixes\n\u2022 Firmware downloads work with 90DNS\n\u2022 Batch installs put games before their updates\n"
                    "\u2022 Menu and shop music folders\n\u2022 Start from the Library opens the game again (it opened Xenosphere's page)";
        return true;
    }
    bool start_update() override {
        m_update_started = seconds();
        return true;
    }
    float update_progress(std::string &step) override {
        const float p = static_cast<float>((seconds() - m_update_started) / 4.0);
        step = p < 0.85f ? "Downloading" : "Installing";
        return std::min(p, 1.f);
    }
    bool update_finished(bool &ok) override {
        ok = true;
        return m_update_started >= 0 && seconds() - m_update_started >= 4.0;
    }
    std::string atmosphere_version() override { return "1.12.2"; }
    int m_language = 1;
    int system_language() override { return m_language; }
    void set_system_language(int language) override {
        m_language = language;
        std::printf("system language %d\n", language);
    }
    void setup_finished(const vfe::Theme &theme) override { std::printf("setup finished: %s %s music %d\n", theme.wallpaper.c_str(), theme.accent.c_str(), theme.music); }
    bool system_software_installed() override { return !m_setup; }
    bool shader_compiler_installed() override { return !m_setup; }
    // PREVIEW_NX=DIR: as if Vita3K-nx's games were on the card, those in DIR
    // (folders named by title ID, each with sce_sys/icon0.png), with saved data,
    // an update, ux0:data and the system software.
    vfe::BringOver find_vita3k_nx() override {
        vfe::BringOver b;
        const char *dir = std::getenv("PREVIEW_NX");
        if (!dir)
            return b;
        static const char *const NAMES[] = { "Persona 4 Golden", "Gravity Rush", "Uncharted: Golden Abyss", "Tearaway", "LittleBigPlanet",
            "Killzone Mercenary", "WipEout 2048", "Dragon's Crown", "Muramasa Rebirth", "Rayman Legends" };
        const int count = std::getenv("PREVIEW_NX_COUNT") ? std::atoi(std::getenv("PREVIEW_NX_COUNT")) : 10;
        for (int i = 0; i < count && i < 10; i++) {
            vfe::BringOverTitle t;
            char id[16];
            std::snprintf(id, sizeof(id), "VIST%05d", i);
            t.title_id = id;
            t.name = NAMES[i];
            t.icon = std::string(dir) + "/" + id + "/sce_sys/icon0.png";
            t.game = true;
            t.save = i % 3 != 2;
            t.update = i % 4 == 0;
            b.titles.push_back(t);
        }
        vfe::BringOverTitle save_only;
        save_only.title_id = "PCSB00245";
        save_only.name = "PCSB00245";
        save_only.save = true;
        b.titles.push_back(save_only);
        b.data = 4;
        b.firmware = true;
        return b;
    }
    std::string user_name() override { return m_name; }
    void set_user_name(const std::string &name) override { m_name = name; }
    float job_progress(std::string &label) override {
        label = "Downloading the system software (2 of 3)";
        return std::clamp(static_cast<float>(1.0 - (m_job_done_at - seconds()) / 1.2), 0.f, 1.f);
    }
    // Made-up SteamGridDB results: soft gradient squares.
    bool take_icon_choices(std::vector<vfe::IconChoice> &out) override {
        out.clear();
        for (int k = 0; k < 9; k++) {
            vfe::IconChoice c;
            c.width = c.height = 64;
            c.rgba.resize(64 * 64 * 4);
            for (int y = 0; y < 64; y++)
                for (int x = 0; x < 64; x++) {
                    uint8_t *p = &c.rgba[(y * 64 + x) * 4];
                    p[0] = static_cast<uint8_t>(40 + k * 22);
                    p[1] = static_cast<uint8_t>(90 + y * 2);
                    p[2] = static_cast<uint8_t>(200 - x * 2);
                    p[3] = 255;
                }
            c.url = "https://example.invalid/" + std::to_string(k);
            out.push_back(std::move(c));
        }
        return true;
    }
    void set_preference(const std::string &key, const std::string &value) override { m_preferences[key] = value; }

    void give_own_settings(const std::string &title_id, const std::string &key, const std::string &value) { m_games[title_id][key] = value; }

    vfe::Theme theme() override {
        vfe::Theme theme;
        theme.wallpaper = global_value("switch-home-wallpaper");
        theme.accent = global_value("switch-home-accent");
        theme.moving_bubbles = global_value("switch-home-bubbles") != "false";
        theme.music = global_value("switch-home-music") != "false";
        theme.square_icons = global_value("switch-home-icons") == "squares";
        theme.icon_size = global_value("switch-home-icon-size") == "small" ? 0 : global_value("switch-home-icon-size") == "large" ? 2 : 1;
        theme.flat_icons = global_value("switch-home-icon-style") == "flat";
        vita_theme_look(theme);
        return theme;
    }
    // A Vita theme's look, as the console reads it from a theme.xml:
    // PREVIEW_VITA_PAGES="a.png;b.png" (the first is the wallpaper to choose),
    // PREVIEW_VITA_COLORS="ffffff;1a1a1a" (the words on each),
    // PREVIEW_VITA_ICON=settings.png, PREVIEW_VITA_BAR="bar;indicator" (hex).
    void vita_theme_look(vfe::Theme &theme) override {
        theme.page_wallpapers.clear();
        theme.page_text_colors.clear();
        theme.settings_icon.clear();
        theme.bar_color = theme.indicator_color = -1;
        theme.vita_accent.clear();
        const auto list = [](const char *name) {
            std::vector<std::string> out;
            if (const char *value = std::getenv(name)) {
                std::string item;
                for (const char *c = value;; c++) {
                    if (*c == ';' || *c == 0) {
                        out.push_back(item);
                        item.clear();
                        if (*c == 0)
                            break;
                    } else {
                        item += *c;
                    }
                }
            }
            return out;
        };
        const std::vector<std::string> pages = list("PREVIEW_VITA_PAGES");
        if (pages.empty() || pages.front() != theme.wallpaper)
            return;
        theme.page_wallpapers = pages;
        for (const std::string &c : list("PREVIEW_VITA_COLORS"))
            theme.page_text_colors.push_back(c.empty() ? -1 : static_cast<int>(std::strtoul(c.c_str(), nullptr, 16)));
        if (const char *icon = std::getenv("PREVIEW_VITA_ICON"))
            theme.settings_icon = icon;
        const std::vector<std::string> bar = list("PREVIEW_VITA_BAR");
        if (bar.size() >= 1 && !bar[0].empty())
            theme.bar_color = static_cast<int>(std::strtoul(bar[0].c_str(), nullptr, 16));
        if (bar.size() >= 2 && !bar[1].empty())
            theme.indicator_color = static_cast<int>(std::strtoul(bar[1].c_str(), nullptr, 16));
        std::vector<int> colors{ theme.bar_color, theme.indicator_color };
        colors.insert(colors.end(), theme.page_text_colors.begin(), theme.page_text_colors.end());
        theme.vita_accent = vfe::nearest_accent(colors);
    }
    void set_global(const std::string &key, const std::string &value) { m_global[key] = value; }

    // A made-up Library: what --library gives, found a moment after asking.
    void set_library(vfe::Library library) { m_library_source = std::move(library); }
    void scan_library() override { m_library_at = seconds() + 0.3; }
    bool take_library(vfe::Library &out) override {
        if (m_library_at < 0 || seconds() < m_library_at)
            return false;
        m_library_at = -1;
        out = m_library_source;
        return true;
    }
    // Patches: a sample list for R&C (PCSA00133), Gravity Rush (PCSA00011) and Itadaki Street
    // (PCSG00932: without the update it needs), turned on and off by the jobs.
    void scan_patches() override {
        if (m_patches.games.empty()) {
            const auto patch = [](const char *id, const char *name, const char *author, const char *kind, const char *version, bool recommended,
                                   bool on, const char *summary, const char *source) {
                vfe::GamePatch p;
                p.id = id;
                p.name = name;
                p.author = author;
                p.kind = kind;
                p.version = version;
                p.recommended = recommended;
                p.on = on;
                p.summary = summary;
                p.source = source;
                return p;
            };
            m_patches.games["PCSA00133"] = {
                patch("rc-collection-fixes", "Collection Fixes", "zm2283145", "plugin", "1.3.0", true, false,
                    "Music loops and transitions, stuck weapon sounds, glass, fullscreen movies, widescreen HUD and lower input latency for Ratchet & Clank 1-3.",
                    "github.com/zm2283145/ratchet-and-clank-vita-patchs"),
            };
            m_patches.games["PCSA00011"] = {
                patch("gr544p", "GR544P", "junminlee2004", "plugin", "4.0", false, false, "Renders Gravity Rush at 960x544.", "github.com/junminlee2004/GR544P"),
            };
            m_patches.games["PCSG00932"] = {
                patch("itadaki-en", "English translation", "fishyitadaki", "files", "1.2", true, false, "The whole game in English.",
                    "github.com/fishyitadaki/itadakivitaeng"),
            };
            m_patches.games["PCSG00932"].front().needs_update = "1.02";
        }
        m_patches_sent = false;
    }
    bool take_patches(vfe::GamePatches &out) override {
        if (m_patches_sent)
            return false;
        m_patches_sent = true;
        out = m_patches;
        return true;
    }

    bool start_job(vfe::Job job, const std::string &target) override {
        std::printf("job %d %s\n", static_cast<int>(job), target.c_str());
        if (job == vfe::Job::patch_on || job == vfe::Job::patch_off) {
            const size_t split = target.find('\n');
            for (vfe::GamePatch &p : m_patches.games[target.substr(0, split)])
                if (p.id == target.substr(split + 1))
                    p.on = job == vfe::Job::patch_on;
            m_patches_sent = false;
        }
        if (job == vfe::Job::delete_file)
            std::erase_if(m_library_source.pending, [&](const vfe::LibraryItem &i) { return i.path == target; });
        m_job_done_at = seconds() + 1.2;
        return true;
    }
    bool job_finished(bool &ok) override {
        ok = true;
        return seconds() >= m_job_done_at;
    }

    // Scripted runs advance a fixed 1/60 s a frame, so shots are repeatable.
    double seconds() override { return m_scripted ? m_frame / 60.0 : SDL_GetTicks() / 1000.0; }

private:
    SDL_AudioDeviceID m_audio = 0;
    std::map<std::string, std::string> m_preferences;
    vfe::Library m_library_source;
    double m_library_at = -1, m_job_done_at = 0;
    vfe::GamePatches m_patches;
    bool m_patches_sent = true;
    struct Step {
        std::string op, arg, arg2, arg3, arg4, arg5;
    };

    bool run_script(vfe::Input &input) {
        const double now = seconds();
        while (m_step < m_steps.size()) {
            const Step &s = m_steps[m_step];
            if (s.op == "wait") {
                if (m_step_start < 0)
                    m_step_start = now;
                if (now - m_step_start < std::stod(s.arg))
                    return true;
            } else if (s.op == "press" || s.op == "hold") {
                if (m_step_start < 0)
                    m_step_start = now;
                const double length = s.op == "hold" ? std::stod(s.arg2) : 2.0 / 60.0;
                if (now - m_step_start < length) {
                    input.held = button_of(s.arg);
                    return true;
                }
            } else if (s.op == "tap") {
                if (m_step_start < 0)
                    m_step_start = now;
                if (now - m_step_start < 3.0 / 60.0) {
                    input.touching = true;
                    input.touch_x = std::stof(s.arg);
                    input.touch_y = std::stof(s.arg2);
                    return true;
                }
            } else if (s.op == "drag") {
                // drag X0 Y0 X1 Y1 SECONDS: a finger moves at an even speed, then lifts.
                if (m_step_start < 0)
                    m_step_start = now;
                const double length = std::stod(s.arg5);
                if (now - m_step_start <= length) {
                    const float t = static_cast<float>((now - m_step_start) / length);
                    input.touching = true;
                    input.touch_x = std::stof(s.arg) + (std::stof(s.arg3) - std::stof(s.arg)) * t;
                    input.touch_y = std::stof(s.arg2) + (std::stof(s.arg4) - std::stof(s.arg2)) * t;
                    return true;
                }
            } else if (s.op == "shot") {
                // This frame is the shot: the next step starts on the next one.
                m_pending_shot = s.arg;
                m_step++;
                m_step_start = -1;
                return true;
            } else if (s.op == "quit") {
                return false;
            }
            m_step++;
            m_step_start = -1;
        }
        return false;
    }

    std::string global_value(const std::string &key) const {
        if (const auto it = m_global.find(key); it != m_global.end())
            return it->second;
        static const std::map<std::string, std::string> defaults = {
            { "backend-renderer", "Vulkan" }, { "resolution-multiplier", "1.0" }, { "docked-resolution-multiplier", "1.3333334" }, { "high-accuracy", "true" },
            { "force-full-precision", "true" }, { "screen-filter", "Bilinear" }, { "v-sync", "true" },
            { "anisotropic-filtering", "1" }, { "memory-mapping", "double-buffer" }, { "texture-cache", "true" },
            { "async-pipeline-compilation", "true" }, { "shader-cache", "true" }, { "shader-prepare", "true" }, { "audio-volume", "100" },
            { "ngs-enable", "true" }, { "sys-lang", "1" }, { "sys-button", "1" }, { "sys-date-format", "2" },
            { "switch-button-a", "circle" }, { "switch-button-b", "cross" }, { "switch-button-x", "triangle" },
            { "switch-button-y", "square" }, { "controller-analog-multiplier", "1.0" }, { "switch-stick-deadzone", "15" }, { "switch-touch-mode", "rear" }, { "switch-home-shortcuts", "on" },
            { "show-compile-shaders", "true" }, { "switch-home-wallpaper", "aero" }, { "switch-home-accent", "aqua" }, { "switch-home-bubbles", "true" }, { "switch-ui-sounds", "true" },
        };
        const auto it = defaults.find(key);
        return it == defaults.end() ? "false" : it->second;
    }

    std::map<std::string, std::string> m_global;
    std::map<std::string, std::map<std::string, std::string>> m_games;
    SDL_Window *m_window;
    std::string m_shots;
    std::vector<Step> m_steps;
    size_t m_step = 0;
    double m_step_start = -1;
    bool m_scripted = false;
    std::string m_pending_shot;
    std::atomic<uint64_t> m_frame{ 0 };
};

std::string read_title(const std::string &app_dir, std::string &version) {
    // The preview reads the title from the folder name: no param.sfo parser here.
    const size_t slash = app_dir.find_last_of('/');
    version = "01.00";
    return slash == std::string::npos ? app_dir : app_dir.substr(slash + 1);
}

// The install screen with made-up work, timed by the host's clock (frames when
// scripted), so a script's shots land at the same moments every run.
// vitamin: a Vitamin dump instead, as main_switch.cpp's ScreenInstallerUI reports it.
void install_demo(vfe::Host &host, const vfe::Options &options, const std::string &app_dir, const std::string &title, bool vitamin) {
    vfe::InstallReport report;
    std::atomic<bool> gone{ false };
    std::thread worker([&] {
        // The screen may go first (a script's quit): the made-up work stops too.
        const auto until = [&](double t) {
            while (host.seconds() < t && !gone)
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
        };
        const std::string id = app_dir.substr(app_dir.find_last_of('/') + 1);
        const std::string icon = app_dir + "/sce_sys/icon0.png";
        if (vitamin) {
            report.begin("Homebrew", title, id, { icon });
            report.phase("Installing");
            until(0.6);
            report.result(vfe::Outcome::failed, title, "A Vitamin dump, which Vista can't run");
            report.finish("Nothing was installed",
                "Vitamin dumps don't run in Vista or Vita3K. Dump the game again on a Vita with NoNpDrm or FAGDec.", false);
            return;
        }
        report.begin("License", "work.bin", {}, {});
        report.phase("Adding the license");
        until(0.4);
        report.result(vfe::Outcome::installed, "work.bin", "License added");
        report.begin("Game", title, id, { "/nonexistent/sce_sys/icon0.png", icon });
        report.phase("Unpacking");
        for (int i = 0; i <= 45; i++) {
            until(0.5 + i * 0.05);
            report.progress(i / 100.f);
        }
        report.phase("Decrypting");
        for (int i = 45; i <= 100; i++) {
            until(2.75 + (i - 45) * 0.05);
            report.progress(i / 100.f);
        }
        report.result(vfe::Outcome::installed, title, "Installed");
        report.begin("Update", title, id, { icon });
        report.phase("Unpacking");
        until(5.8);
        report.result(vfe::Outcome::skipped, title, "No license. Put the game's work.bin next to the .pkg, or enter its zRIF in the launcher.");
        const bool yes = report.ask("Delete 2 source file(s) (1.8 GB) to free space?", "Delete and free space", "Keep the files");
        report.result(vfe::Outcome::info, {}, yes ? "Deleted 2 source file(s)." : "Kept source files.");
        report.finish("Partly installed", "1 installed, 1 not. 1 needs its own work.bin or zRIF.", false);
    });
    vfe::show_install(host, options, report);
    gone = true;
    worker.join();
}

} // namespace

int main(int argc, char **argv) {
    bool offline = false, no_xenosphere = false;
    std::string update_state;
    int update_xenosphere = 1;
    std::string script, shots = ".", font = "/System/Library/Fonts/Helvetica.ttc", bold;
    vfe::Options options;
    // The screen's words and the Store's descriptions in other languages (fe_lang.h).
    options.lang_dirs = { std::string(PREVIEW_STORE_DIR) + "/../home/lang", std::string(PREVIEW_STORE_DIR) + "/lang" };
    options.app_icon = std::string(PREVIEW_STORE_DIR) + "/../home/icon.jpg";
    options.xenosphere_icon = std::string(PREVIEW_STORE_DIR) + "/../home/xenosphere.png";
    options.setup_icons = std::string(PREVIEW_STORE_DIR) + "/../home/setup";
    options.support_qr = std::string(PREVIEW_STORE_DIR) + "/../home/kofi-qr.png";
    options.discord_qr = std::string(PREVIEW_STORE_DIR) + "/../home/discord-qr.png";
    options.discord_icon = std::string(PREVIEW_STORE_DIR) + "/../home/discord.png";
    options.install_dir = "sdmc:/switch/vista/install";
    std::vector<vfe::AppInfo> apps;
    std::vector<std::string> own_titles;
    bool demo = false, vitamin = false;
    std::map<std::string, std::string> globals;
    bool setup = false;
    int start_language = 1;
    vfe::Library library;
    library.total_bytes = 238ull * 1024 * 1024 * 1024;
    library.free_bytes = 112ull * 1024 * 1024 * 1024;
    library.sizes_known = true;
    // Two games played a while, for the Library's play time and orders.
    library.played["PCSE00002"] = 12 * 3600 + 4 * 60;
    library.last_played["PCSE00002"] = 1764000000;
    library.played["PCSE00005"] = 47 * 60;
    library.last_played["PCSE00005"] = 1764100000;
    for (int i = 1; i < argc; i++) {
        const std::string arg = argv[i];
        if (arg == "--script" && i + 1 < argc)
            script = argv[++i];
        else if (arg == "--shots" && i + 1 < argc)
            shots = argv[++i];
        else if (arg == "--font" && i + 1 < argc)
            font = argv[++i];
        else if (arg == "--bold" && i + 1 < argc)
            bold = argv[++i];
        else if (arg == "--focus" && i + 1 < argc)
            options.focus_title_id = argv[++i];
        else if (arg == "--notice" && i + 1 < argc)
            options.notice = argv[++i];
        else if (arg == "--install-demo")
            demo = true;
        else if (arg == "--install-vitamin")
            demo = vitamin = true;
        else if (arg == "--wallpaper" && i + 1 < argc)
            globals["switch-home-wallpaper"] = argv[++i];
        else if (arg == "--accent" && i + 1 < argc)
            globals["switch-home-accent"] = argv[++i];
        else if (arg == "--icons" && i + 1 < argc)
            globals["switch-home-icons"] = argv[++i];
        else if (arg == "--lang" && i + 1 < argc)
            start_language = std::atoi(argv[++i]); // the Vita's number (0 Japanese, 2 French...)
        else if (arg == "--icon-style" && i + 1 < argc)
            globals["switch-home-icon-style"] = argv[++i];
        else if (arg == "--system" && i + 1 < argc)
            options.system_dir = argv[++i]; // a firmware's vs0 (its Settings icon)
        else if (arg == "--offline")
            offline = true;
        else if (arg == "--no-xenosphere")
            no_xenosphere = true;
        else if (arg == "--update" && i + 1 < argc)
            update_state = argv[++i];
        else if (arg == "--xenosphere" && i + 1 < argc)
            update_xenosphere = std::atoi(argv[++i]);
        else if (arg == "--setup")
            setup = true;
        else if (arg == "--open-library")
            options.open_library = true;
        else if (arg == "--cache" && i + 1 < argc)
            options.cache_dir = argv[++i];
        else if (arg == "--pending" && i + 1 < argc) {
            // KIND|TITLE|ID|SIZE_MB|ICON|NOTE|BLOCKED|DOWNLOAD
            std::vector<std::string> f;
            std::stringstream in(argv[++i]);
            for (std::string part; std::getline(in, part, '|');)
                f.push_back(part);
            f.resize(8);
            vfe::LibraryItem item;
            item.kind = f[0];
            item.title = f[1];
            item.title_id = f[2];
            item.size = static_cast<uint64_t>(std::atof(f[3].c_str()) * 1024 * 1024);
            item.icon = f[4];
            item.note = f[5];
            item.blocked = f[6] == "1";
            item.download = f[7] == "1";
            item.path = item.download ? "download:" + item.title : "sdmc:/switch/vista/install/" + item.title + ".pkg";
            library.pending.push_back(item);
        }
        else if (arg == "--own" && i + 1 < argc)
            own_titles.push_back(argv[++i]);
        else if (arg == "--write-sound-cache" && i + 1 < argc) {
            // The sounds as the app keeps them, to ship in its assets (data/home).
            vfe::Mixer mixer;
            mixer.prepare();
            const std::string path = argv[++i];
            if (!mixer.write_cache(path)) {
                std::fprintf(stderr, "could not write %s\n", path.c_str());
                return 1;
            }
            std::printf("sounds -> %s\n", path.c_str());
            return 0;
        }
        else if (arg == "--export-sounds" && i + 1 < argc) {
            // Each sound as a WAV file, to listen to.
            const std::string dir = argv[++i];
            vfe::Mixer mixer;
            mixer.prepare();
            for (int s = 0; s < static_cast<int>(vfe::Sound::count); s++) {
                const auto sound = static_cast<vfe::Sound>(s);
                const std::string path = dir + "/" + vfe::Mixer::name(sound) + ".wav";
                if (!vfe::write_wav(path, mixer.samples(sound), vfe::Mixer::RATE))
                    std::fprintf(stderr, "could not write %s\n", path.c_str());
            }
            return 0;
        }
        else {
            // DIR or DIR=Title
            vfe::AppInfo app;
            const size_t eq = arg.find('=');
            app.app_dir = arg.substr(0, eq);
            app.title = eq == std::string::npos ? read_title(app.app_dir, app.version) : arg.substr(eq + 1);
            if (app.version.empty())
                app.version = "01.00";
            const size_t slash = app.app_dir.find_last_of('/');
            app.title_id = app.app_dir.substr(slash + 1);
            apps.push_back(app);
        }
    }
    options.regular_fonts.push_back({ font });
    // The Mac's fonts for what Helvetica lacks (Japanese, Korean, Chinese), as
    // the Switch's own shared fonts stand behind the Vita's on the console.
    for (const char *extra : { "/System/Library/Fonts/Hiragino Sans GB.ttc", "/System/Library/Fonts/AppleSDGothicNeo.ttc",
             "/System/Library/Fonts/STHeiti Light.ttc" })
        if (FILE *f = std::fopen(extra, "rb")) {
            std::fclose(f);
            options.regular_fonts.push_back({ extra });
        }
    if (!bold.empty())
        options.bold_fonts.push_back({ bold });
    else
        options.bold_fonts.push_back({ font, nullptr, 0, 1 });

    SDL_Init(SDL_INIT_VIDEO);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_FLAGS, SDL_GL_CONTEXT_FORWARD_COMPATIBLE_FLAG);
    SDL_Window *window = SDL_CreateWindow("Vita3K home screen", SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED, 1280, 720,
        SDL_WINDOW_OPENGL | (script.empty() ? 0 : SDL_WINDOW_HIDDEN));
    SDL_GLContext context = SDL_GL_CreateContext(window);
    SDL_GL_SetSwapInterval(script.empty() ? 1 : 0);
    gladLoadGLLoader(reinterpret_cast<GLADloadproc>(SDL_GL_GetProcAddress));

    PreviewHost host(window, script, shots);
    host.m_setup = setup;
    host.m_offline = offline;
    host.m_no_xenosphere = no_xenosphere;
    host.m_update_state = update_state;
    host.m_update_xenosphere = update_xenosphere;
    host.m_language = start_language;
    for (const auto &[key, value] : globals)
        host.set_global(key, value);
    for (const auto &app : apps)
        library.sizes[app.title_id] = static_cast<uint64_t>((300 + (std::hash<std::string>{}(app.title_id) % 3000)) * 1024ull * 1024);
    for (const auto &app : apps) // made-up compatibility list states
        library.compat[app.title_id] = static_cast<int>(std::hash<std::string>{}(app.title_id + "c") % 7);
    // ...and one game rated on Vista's own list, with its note: the first by name.
    if (const auto first = std::min_element(apps.begin(), apps.end(), [](const auto &a, const auto &b) { return a.title < b.title; });
        first != apps.end()) {
        library.compat[first->title_id] = 6;
        library.compat_note[first->title_id] = "60 fps handheld, 720p docked";
        library.compat_switch = true;
    }
    host.set_library(library);
    for (const std::string &title : own_titles) {
        host.give_own_settings(title, "resolution-multiplier", "1.5");
        host.give_own_settings(title, "high-accuracy", "false");
        for (auto &app : apps)
            if (app.title_id == title)
                app.own_settings = true;
    }
    if (demo) {
        install_demo(host, options, apps.empty() ? std::string("PCSB00190") : apps[0].app_dir,
            apps.empty() ? std::string("Game") : apps[0].title, vitamin);
        SDL_GL_DeleteContext(context);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 0;
    }
    const vfe::Result result = vfe::run(host, apps, options);
    std::printf("result: %s %s %s\n", result.action == vfe::Action::launch ? "launch" : result.action == vfe::Action::install ? "install" : "exit",
        result.title_id.c_str(), result.install_path.c_str());
    SDL_GL_DeleteContext(context);
    SDL_DestroyWindow(window);
    SDL_Quit();
    return 0;
}

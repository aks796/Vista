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

#include "fe_settings.h"

#include <cmath>
#include <cstdlib>

namespace vfe {

namespace {

using Choices = std::vector<SettingChoice>;

const Choices ON_OFF = { { "Off", "false" }, { "On", "true" } };

const Choices RESOLUTIONS = { { "0.5x", "0.5" }, { "0.75x", "0.75" }, { "1x (native)", "1.0" }, { "1.25x", "1.25" }, { "1.33x (720p)", "1.3333334" },
    { "1.5x", "1.5" }, { "1.75x", "1.75" }, { "2x (1080p)", "2.0" }, { "2.25x", "2.25" }, { "2.5x", "2.5" }, { "2.67x (1440p)", "2.6666667" } };

Setting option(const char *key, const char *label, Choices choices) {
    Setting setting;
    setting.key = key;
    setting.label = label;
    setting.choices = std::move(choices);
    return setting;
}

Choices steps(int from, int to, int step, const char *suffix) {
    Choices choices;
    for (int v = from; v <= to; v += step)
        choices.push_back({ std::to_string(v) + suffix, std::to_string(v) });
    return choices;
}

} // namespace

// What "Default settings" leaves as it is: the user's own choices about the
// console and the home screen (language, date and time, its look) and what
// they typed (the online ID, the SteamGridDB key).
bool default_kept(const std::string &key) {
    return key == "sys-lang" || key == "sys-date-format" || key == "sys-time-format" || key.starts_with("switch-home-")
        || key == "psn-online-id" || key == "switch-steamgriddb-key";
}

std::vector<SettingsPage> settings_template(bool game) {
    std::vector<SettingsPage> pages;
    Setting lsfg_dll = option("lsfg-dll", "Lossless.dll", { { "Missing", "missing" }, { "Installed", "installed" } });
    lsfg_dll.status = true;
    Setting lsfg_mode = option("switch-lsfg-mode", "Mode", { { "Adaptive", "adaptive" }, { "Fixed", "fixed" } });
    lsfg_mode.shown_with = "switch-lsfg-enabled";
    Setting lsfg_multiplier = option("switch-lsfg-multiplier", "Multiplier", { { "2x", "2" }, { "3x", "3" }, { "4x", "4" } });
    lsfg_multiplier.shown_with = "switch-lsfg-mode";
    lsfg_multiplier.shown_with_value = "fixed";
    Choices lsfg_targets = { { "Auto", "0" }, { "60 FPS", "60" } };
#ifdef __SWITCH2__
    lsfg_targets.push_back({ "90 FPS", "90" });
    lsfg_targets.push_back({ "120 FPS", "120" });
#endif
    Setting lsfg_target_fps = option("switch-lsfg-target-fps", "Adaptive target", std::move(lsfg_targets));
    lsfg_target_fps.shown_with = "switch-lsfg-mode";
    lsfg_target_fps.shown_with_value = "adaptive";
    Setting lsfg_flow = option("switch-lsfg-flow-scale", "Flow resolution", { { "25%", "0.25" }, { "50%", "0.5" }, { "100%", "1.0" } });
    lsfg_flow.shown_with = "switch-lsfg-enabled";
    Setting lsfg_perf = option("switch-lsfg-performance", "Performance mode", ON_OFF);
    lsfg_perf.shown_with = "switch-lsfg-enabled";
#ifdef __SWITCH2__
    Setting lsfg_fp16 = option("switch-lsfg-fp16", "Half-precision FP16", ON_OFF);
    lsfg_fp16.shown_with = "switch-lsfg-enabled";
    Setting lsfg_120hz = option("switch-lsfg-120hz", "120 Hz Docked Mode", ON_OFF);
    lsfg_120hz.shown_with = "switch-lsfg-enabled";
#endif
    Setting mako_sharpness = option("switch-mako-sharpness", "MAKO sharpness", steps(0, 100, 5, "%"));
    mako_sharpness.shown_with = "switch-mako-scaler";
    // 0 sharpens the most
    Choices sharpness;
    for (int tenths = 0; tenths <= 20; tenths++) {
        const std::string value = std::to_string(tenths / 10) + "." + std::to_string(tenths % 10);
        sharpness.push_back({ value, value });
    }
    Setting fsr_sharpness = option("fsr-sharpness", "FSR sharpness", sharpness);
    fsr_sharpness.shown_with = "screen-filter";
    fsr_sharpness.shown_with_value = "FSR";
    // With surface sync on: what goes back to the game's memory at each
    // scene's end (small passes: luminance and other reductions only).
    Setting surface_sync_covers = option("surface-sync-max-pixels", "Surface sync covers", { { "Everything", "0" }, { "Small passes (128x128)", "16384" },
        { "Medium passes (256x256)", "65536" } });
    surface_sync_covers.shown_with = "disable-surface-sync";
    surface_sync_covers.shown_with_value = "false";
    Setting frame_gen_menu = option("subpage-frame-generation", "Frame Generation", {});
    frame_gen_menu.subpage = "Frame Generation";
    // The Vulkan renderer picks how it presents by itself
    Setting v_sync = option("v-sync", "VSync", ON_OFF);
    v_sync.shown_with = "backend-renderer";
    v_sync.hidden_with_value = "Vulkan";

    // The choices NaGaa95's Vita3K-nx launcher offers, less what does not apply
    // to the 32-bit build (Zink, external-host mapping, the JIT's options).
    pages.push_back({ "Graphics", {
        option("backend-renderer", "Renderer", { { "Deko3D", "Deko3D" }, { "Vulkan (NVK)", "Vulkan" }, { "OpenGL", "OpenGL" } }),
        // Docked takes the docked one when a game starts, handheld the handheld one.
        option("resolution-multiplier", "Handheld resolution", RESOLUTIONS),
        option("docked-resolution-multiplier", "Docked resolution", RESOLUTIONS),
        option("high-accuracy", "High accuracy", ON_OFF),
        option("force-full-precision", "Full-precision shaders", ON_OFF),
        // The setting is "disable"; the screen shows what it turns on.
        option("disable-surface-sync", "Surface sync", { { "On", "false" }, { "Off", "true" } }),
        surface_sync_covers,
        option("screen-filter", "Screen filter", { { "Nearest", "Nearest" }, { "Bilinear", "Bilinear" }, { "Bicubic", "Bicubic" },
            { "FXAA", "FXAA" }, { "FSR", "FSR" } }),
        fsr_sharpness,
        frame_gen_menu,
        option("stretch_the_display_area", "Stretch to screen", ON_OFF),
        v_sync,
        option("anisotropic-filtering", "Anisotropic filtering", { { "Off", "1" }, { "2x", "2" }, { "4x", "4" }, { "8x", "8" }, { "16x", "16" } }),
        option("vblank-rate", "Vblank rate", { { "60 Hz", "60" }, { "120 Hz", "120" } }),
        option("async-pipeline-compilation", "Compile shaders in the background", ON_OFF),
        // Translate a game's shaders while it starts for the first time, so it does
        // not translate them in play (app/src/shader_prepare.cpp).
        option("shader-prepare", "Prepare shaders at first start", ON_OFF),
    } });
    std::vector<Setting> framegen = {
        option("switch-lsfg-enabled", "LSFG", ON_OFF),
        lsfg_dll,
        lsfg_mode,
        lsfg_multiplier,
        lsfg_target_fps,
        lsfg_flow,
        lsfg_perf,
#ifdef __SWITCH2__
        lsfg_fp16,
        lsfg_120hz,
#endif
        option("switch-mako-scaler", "MAKO Scaler", ON_OFF),
        mako_sharpness,
        option("switch-mako-smaa", "MAKO SMAA", ON_OFF),
    };
    SettingsPage framegen_page{ "Frame Generation", std::move(framegen) };
    framegen_page.subpage = true;
    pages.push_back(std::move(framegen_page));
    pages.push_back({ "Audio", {
        option("audio-volume", "Volume", steps(0, 100, 5, "%")), // (as the quick menu)
        option("ngs-enable", "NGS audio", ON_OFF),
        option("ngs-hw-mixer", "Hardware NGS mixing", ON_OFF),
    } });
    pages.push_back({ "System", {
        // Each language in its own words, as the Vita lists them (and setup does).
        option("sys-lang", "Language", { { "\u65E5\u672C\u8A9E", "0" }, { "English (US)", "1" }, { "Fran\u00E7ais", "2" }, { "Espa\u00F1ol", "3" },
            { "Deutsch", "4" }, { "Italiano", "5" }, { "Nederlands", "6" }, { "Portugu\u00EAs", "7" }, { "\u0420\u0443\u0441\u0441\u043A\u0438\u0439", "8" },
            { "\uD55C\uAD6D\uC5B4", "9" }, { "\u7E41\u9AD4\u4E2D\u6587", "10" }, { "\u7B80\u4F53\u4E2D\u6587", "11" }, { "Suomi", "12" },
            { "Svenska", "13" }, { "Dansk", "14" }, { "Norsk", "15" }, { "Polski", "16" }, { "Portugu\u00EAs (Brasil)", "17" },
            { "English (UK)", "18" }, { "T\u00FCrk\u00E7e", "19" } }),
        option("sys-button", "Confirm button", { { "Circle", "0" }, { "Cross", "1" } }),
        option("sys-date-format", "Date format", { { "YYYY/MM/DD", "0" }, { "DD/MM/YYYY", "1" }, { "MM/DD/YYYY", "2" } }),
        option("sys-time-format", "Time format", { { "12-hour", "0" }, { "24-hour", "1" } }),
        option("pstv-mode", "PS TV mode", ON_OFF),
        option("file-loading-delay", "File loading delay", steps(0, 30, 5, " ms")),
    } });
    if (!game) {
        // The first start's setup screens, again.
        Setting setup = option("switch-setup", "Setup", { { "Run again", "" } });
        setup.action = true;
        pages.back().settings.push_back(setup);
    }
    if (!game) {
        pages.back().settings.push_back(option("switch-ui-sounds", "Menu sounds", ON_OFF));
        // "Add to HOME Menu" for games. A shortcut is an installed title, which
        // needs signature patches: off unless turned on here (as sphaira does).
        pages.back().settings.push_back(option("switch-home-shortcuts", "HOME Menu shortcuts",
            { { "Off", "off" }, { "On (needs sigpatches)", "on" } }));
        // vista.log, boot.log and the frame timelines (trace-*.txt).
        pages.back().settings.push_back(option("file-logging", "Logs", ON_OFF));
        // Vita3K-nx's games and saved data, brought over (moved) on the install screen.
        Setting bring_over = option("switch-bring-over", "Bring games over", { { "From Vita3K-nx", "" } });
        bring_over.action = true;
        pages.back().settings.push_back(bring_over);
        // Last: every setting as Vista comes (but default_kept()'s).
        Setting defaults = option("switch-default-settings", "Default settings", { { "Restore", "" } });
        defaults.action = true;
        pages.back().settings.push_back(defaults);
    }
    if (!game) {
        // The home screen's look. The host adds the pictures in its wallpapers
        // folder to the choices.
        // First the Vita themes: one of those installed (the host adds them, and
        // takes the row away when there are none), and the Store's Themes.
        Setting get_themes = option("switch-get-themes", "Get themes", { { "Store", "" } });
        get_themes.action = true;
        pages.push_back({ "Theme", {
            option("switch-home-vita-theme", "Vita theme", { { "None", "" } }),
            get_themes,
            option("switch-home-wallpaper", "Wallpaper", { { "Aero sky", "aero" }, { "Northern lights", "aurora" }, { "Lagoon", "lagoon" },
                { "Dusk", "dusk" }, { "Graphite", "graphite" }, { "The focused game's picture", "game" } }),
            option("switch-home-accent", "Accent colour", { { "Aqua", "aqua" }, { "Leaf green", "green" }, { "Violet", "violet" },
                { "Amber", "amber" }, { "Rose", "rose" } }),
            option("switch-home-bubbles", "Floating bubbles", ON_OFF),
            option("switch-home-icons", "Icons", { { "Bubbles", "bubbles" }, { "Squares", "squares" } }),
            option("switch-home-icon-size", "Icon size", { { "Small", "small" }, { "Medium", "medium" }, { "Large", "large" } }),
            option("switch-home-icon-style", "Icon style", { { "Glossy", "glossy" }, { "Flat", "flat" } }),
            // Vista's own music ("true": the player's songs instead, when music/home has
            // some; the host lists them, each song and the themes' music before Off).
            option("switch-home-music", "Music", { { "Vista's music", "true" }, { "Off", "false" } }),
        } });
    }
    // A game whose main buttons sit wrong on the Switch can trade them (the
    // global Controls page has the same two, for every game).
    // The Vita's touchpad on its back: four spots on buttons, the touchscreen
    // while a trigger is held or all the time, or a finger the right stick drags (docked).
    const Choices rear_touchpad = { { "ZL, ZR and stick clicks", "rear" }, { "Touchscreen while ZL is held", "zl" },
        { "Touchscreen while ZR is held", "zr" }, { "Touchscreen, always", "screen" }, { "Right stick while ZL is held", "stick" } };
    if (game)
        pages.push_back({ "Controls", {
            option("switch-swap-ab", "Swap A and B", ON_OFF),
            option("switch-swap-shoulders", "Swap L/R with ZL/ZR", ON_OFF),
            option("switch-touch-mode", "Rear touchpad", rear_touchpad),
        } });
    pages.push_back({ "Network", {
        option("psn-signed-in", "PlayStation Network", { { "Signed out", "false" }, { "Signed in (offline)", "true" } }),
        option("netcheck-offline", "Connection checks", { { "Connected", "false" }, { "Offline", "true" } }),
    } });
    if (!game) {
        // The name games show for the player (leaderboards, friends).
        Setting online_id = option("psn-online-id", "Online ID", {});
        online_id.text = true;
        pages.back().settings.insert(pages.back().settings.begin() + 1, online_id);
        // Icons for games and their HOME menu shortcuts (steamgriddb.com).
        Setting griddb = option("switch-steamgriddb-key", "SteamGridDB key", {});
        griddb.text = true;
        griddb.secret = true;
        griddb.max_length = 64;
        pages.back().settings.push_back(griddb);
    }
    if (!game) {
        const Choices face = { { "Cross", "cross" }, { "Circle", "circle" }, { "Triangle", "triangle" }, { "Square", "square" } };
        pages.push_back({ "Controls", {
            option("switch-button-a", "A button", face),
            option("switch-button-b", "B button", face),
            option("switch-button-x", "X button", face),
            option("switch-button-y", "Y button", face),
            option("switch-swap-ab", "Swap A and B", ON_OFF),
            option("switch-swap-shoulders", "Swap L/R with ZL/ZR", ON_OFF),
            option("switch-touch-mode", "Rear touchpad", rear_touchpad),
            option("controller-analog-multiplier", "Stick sensitivity", { { "0.5x", "0.5" }, { "1x", "1.0" }, { "1.5x", "1.5" }, { "2x", "2.0" } }),
            option("switch-stick-deadzone", "Stick deadzone", steps(0, 40, 5, "%")),
            option("disable-motion", "Motion controls", { { "On", "false" }, { "Off", "true" } }),
        } });
        pages.push_back({ "Overlay", {
            option("performance-overlay", "Performance overlay", ON_OFF),
            option("performance-overlay-detail", "Detail", { { "Minimum", "0" }, { "Low", "1" }, { "Medium", "2" }, { "Maximum", "3" } }),
            option("performance-overlay-position", "Position", { { "Top left", "0" }, { "Top center", "1" }, { "Top right", "2" },
                { "Bottom left", "3" }, { "Bottom center", "4" }, { "Bottom right", "5" } }),
            option("show-compile-shaders", "Show shader compiling", ON_OFF),
        } });
    }
    // First, as the Vita's Settings start with its System Update: this Vista's
    // version, the newest on GitHub (its changes, installed from here) and
    // Xenosphere's state. A screen of its own (frontend.cpp draw_update_page).
    if (!game)
        pages.insert(pages.begin(), SettingsPage{ "Software Update", {}, "update" });
    return pages;
}

int choice_index(const Setting &setting, const std::string &value) {
    for (size_t i = 0; i < setting.choices.size(); i++)
        if (setting.choices[i].value == value)
            return static_cast<int>(i);
    // Numbers stored with other digits (1 vs 1.0), or between two choices.
    char *end = nullptr;
    const double number = std::strtod(value.c_str(), &end);
    if (end != value.c_str()) {
        int best = -1;
        double best_distance = 1e300;
        for (size_t i = 0; i < setting.choices.size(); i++) {
            const char *text = setting.choices[i].value.c_str();
            char *choice_end = nullptr;
            const double choice = std::strtod(text, &choice_end);
            if (choice_end == text)
                continue;
            const double distance = std::fabs(choice - number);
            if (distance < best_distance) {
                best_distance = distance;
                best = static_cast<int>(i);
            }
        }
        if (best >= 0)
            return best;
    }
    if (value == "1")
        return choice_index(setting, "true");
    if (value == "0")
        return choice_index(setting, "false");
    return 0;
}

} // namespace vfe

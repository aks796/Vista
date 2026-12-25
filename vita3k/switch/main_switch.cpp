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

// Nintendo Switch (Horizon / libnx) native frontend and entry point.
//
// A thin native shell around app::AppSessionController, after the Android port:
// it owns the input pump and watches the session while the guest CPU and the
// render thread run on their own threads. Vulkan and EGL present directly to
// libnx's default NWindow, so SDL video is not used.

#include "switch_state.h"
#include "switch_bring_over.h"
#include "switch_music.h"
#include "switch_installer.h"

#include <app/functions.h>
#include <pugixml.hpp>
#include <app/state.h>
#include <cpu/state.h>
#include <ctrl/functions.h>
#include <emuenv/state.h>
#include <ime/keyboard.h>
#include <mem/functions.h>
#include <motion/event_handler.h>
#include <motion/state.h>
#include <audio/state.h>
#include <cheat/functions.h>
#include <display/state.h>
#include <io/state.h>
#include <np/trophy/collection.h>
#include <overlay/controls.h>
#include <overlay/display_manager.h>
#include <overlay/pause_overlay.h>
#include <overlay/words.h>
#include <renderer/functions.h>
#include <renderer/lsfg_config.h>
#include <renderer/lsfg_file.h>
#include <renderer/shaders.h>
#include <renderer/vulkan/lsfg.h>
#include <renderer/deko3d/lsfg_session.h>
#include <renderer/frame_host.h>
#include <renderer/state.h>
#include <touch/functions.h>
#include <touch/state.h>
#include <util/log.h>
#include <nids/functions.h>
#include <modules/guest_code_fixes.h>
#include <modules/pvr_psp2.h>
#include <util/switch_thread.h>
#include <util/switch_vibration.h>
#include <util/switch_power.h>
#include <util/switch_overlay.h>

#include <fmt/format.h>
#include <stb_image.h>
#include <stb_image_write.h>

#include <algorithm>
#include <cctype>
#include <array>
#include <cstdlib>
#include <exception>
#include <functional>
#include <atomic>
#include <cmath>
#include <numbers>
#include <optional>
#include <ctime>
#include <cstring>
#include <malloc.h>
#include <thread>
#include <vector>

#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include <EGL/egl.h>

#include <switch.h>
#ifdef __SWITCH2__
#include <nx2_gameshare.h>
#include <nx2_platform.h>
#include <renderer/vulkan/gameshare.h>
#endif

#include <cstdio>
#include <cstdlib>
#include <cerrno>
#include <condition_variable>
#include <fstream>
#include <iterator>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <vector>

#ifdef VITA3K_SWITCH32
#include "frontend/fe_assets.h"
#include "frontend/fe_install.h"
#include "frontend/fe_lang.h"
#include "frontend/fe_look.h"
#include "frontend/fe_scroll.h"
#include "frontend/fe_settings.h"
#include "frontend/frontend.h"
#include "switch_download.h"
#include "switch_forwarder.h"
#include "switch_griddb.h"
#include "switch_patches.h"
#include "switch_storage.h"
#include "switch_store.h"
#include "switch_update.h"
#include "switch_themes.h"
#include <compat/functions.h>
#include <yaml-cpp/yaml.h>

// Icons the player chose for games (SteamGridDB): icons/<title id>.png.
#define SWITCH32_ICONS_DIR VITA3K_SWITCH_SD_DIR "icons/"
static std::string chosen_icon(const std::string &title_id) {
    const std::string path = SWITCH32_ICONS_DIR + title_id + ".png";
    std::error_code error;
    return std::filesystem::is_regular_file(path, error) ? path : std::string();
}

// The Library's row for the shader compiler, which comes from the internet.
#define SWITCH32_DOWNLOAD_SHADER_COMPILER "download:shader-compiler"

#include <pthread.h>
#include "switch32_support.h"
#include <config/functions.h>
#include <config/settings.h>
#include <miniz.h>
#include <packages/pkg.h>
#include <packages/sfo.h>
#include <util/fs.h>

#include <set>
#define SWITCH32_BOOT_NOTE(...) switch32_boot_note(__VA_ARGS__)
#define SWITCH32_BOOT_WATCH(on) switch32_boot_watch(on)
// How the last game ended, for the menu after the restart that follows it.
#define SWITCH32_LAST_SESSION_PATH VITA3K_SWITCH_SD_DIR ".last_session"
// The home screen's choice, read once by the fresh start it restarts into.
#define SWITCH32_LAUNCH_REQUEST_PATH VITA3K_SWITCH_SD_DIR ".launch_request"
// A game's LoadExec (its next program and arguments), read once by the fresh start it restarts into.
#define SWITCH32_LOAD_EXEC_PATH VITA3K_SWITCH_SD_DIR ".load_exec"
#else
#define SWITCH32_BOOT_NOTE(...) ((void)0)
#define SWITCH32_BOOT_WATCH(on) ((void)0)
#endif

static std::atomic<bool> g_exit_locked{ false };

static void release_exit_lock() {
    if (g_exit_locked.exchange(false))
        appletUnlockExit();
}

// Restarts this program into Vista. In the 32-bit build every restart of
// Vista's own goes through switch32_restart_program: over a game (started from
// the Homebrew Menu) the next start would otherwise give the game back.
static Result vista_restart_program() {
    release_exit_lock();
#ifdef VITA3K_SWITCH32
    return switch32_restart_program();
#else
    const Result rc = appletRestartProgram(nullptr, 0);
    if (R_SUCCEEDED(rc))
        while (true)
            svcSleepThread(86400000000000ULL);
    return rc;
#endif
}

#ifdef VITA3K_SWITCH32
// HOME menu shortcuts for games are installed titles: they need signature
// patches, and an installed homebrew title is what Nintendo would see. So
// making them waits for Settings > System > HOME Menu shortcuts. Never set,
// it is on only for a Vista started from its own HOME menu icon (that icon is
// such a title, so the console has the patches), off over a game.
static bool shortcuts_enabled(const Config &cfg) {
    if (cfg.switch_home_shortcuts == "on")
        return true;
    if (cfg.switch_home_shortcuts == "off")
        return false;
    return !switch32_takeover_active();
}
#endif

namespace {

// The overlay's system dialogs (message, save data, trophies) draw their text
// with the Vita firmware fonts, sa0:data/font/pvf, which come from Sony's
// separate font package. Without them the Switch's own system fonts stand in:
// written once from pl's shared memory to this folder, under the names
// overlay/src/font.cpp looks for.
#define SWITCH_FONT_DIR VITA3K_SWITCH_SD_DIR "fonts/"

void switch_write_shared_fonts() {
    static const struct {
        PlSharedFontType type;
        const char *file;
    } fonts[] = {
        { PlSharedFontType_Standard, "switch_standard.ttf" },
        { PlSharedFontType_ChineseSimplified, "switch_chinese_simplified.ttf" },
        { PlSharedFontType_ChineseTraditional, "switch_chinese_traditional.ttf" },
        { PlSharedFontType_KO, "switch_korean.ttf" },
    };
    bool missing = false;
    struct stat st;
    for (const auto &font : fonts)
        missing |= stat((std::string(SWITCH_FONT_DIR) + font.file).c_str(), &st) != 0;
    if (!missing)
        return;
    if (R_FAILED(plInitialize(PlServiceType_User))) {
        LOG_WARN("System fonts unavailable (pl); dialogs show no text without the Vita font package");
        return;
    }
    mkdir(SWITCH_FONT_DIR, 0777);
    for (const auto &font : fonts) {
        const std::string path = std::string(SWITCH_FONT_DIR) + font.file;
        PlFontData data = {};
        if (stat(path.c_str(), &st) == 0 || R_FAILED(plGetSharedFontByType(&data, font.type)) || !data.address)
            continue;
        // FS takes no buffers in shared memory, and libnx then writes them 4 KiB at a time
        const char *const shared = static_cast<const char *>(data.address);
        const std::vector<char> bytes(shared, shared + data.size);
        const std::string part = path + ".part";
        FILE *f = std::fopen(part.c_str(), "wb");
        const bool written = f && std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
        if (f && std::fclose(f) != 0)
            continue;
        if (written && std::rename(part.c_str(), path.c_str()) == 0)
            LOG_INFO("Wrote the Switch system font {} ({} KiB) for dialog text", path, data.size >> 10);
        else
            std::remove(part.c_str());
    }
    plExit();
}

// libnx NWindow-backed frame host. Vulkan creates its own surface from handle();
// OpenGL and Zink use the EGL context owned here. Vita3K's render thread takes
// ownership after renderer initialization and releases it before teardown.
class SwitchFrameHost final : public renderer::FrameHost {
public:
    explicit SwitchFrameHost(NWindow *nwindow)
        : m_nwindow(nwindow) {}

    ~SwitchFrameHost() override {
        destroy_render_context();
    }

    bool initialize_for_backend(renderer::Backend backend, const std::string &configured_backend, bool want_gl_spirv, bool gl_thread) {
        if (m_display != EGL_NO_DISPLAY || m_surface != EGL_NO_SURFACE || m_context != EGL_NO_CONTEXT)
            destroy_render_context();
#ifdef __SWITCH2__
        // (after the launcher, a previous session or the Vulkan device probe)
        // The Deko3D renderer takes the GPU from Mesa itself
        if (backend != renderer::Backend::Deko3D)
            nx2MesaGpuRecover();
#endif

        if (backend != renderer::Backend::OpenGL) {
            unsetenv("MESA_SWITCH_GLTHREAD");
            unsetenv("MESA_SWITCH_GL_DRIVER");
            unsetenv("MESA_LOADER_DRIVER_OVERRIDE");
            unsetenv("MESA_SHADER_CACHE_DISABLE");
            unsetenv("MESA_SHADER_CACHE_DIR");
            unsetenv("NOUVEAU_SWITCH_GL_SPIRV");
            return true;
        }

        const bool use_zink = configured_backend == "Zink";
        setenv("MESA_SWITCH_GLTHREAD", gl_thread ? "1" : "0", 1);
#ifdef VITA3K_SWITCH32
        // Mesa's command buffers are reused in a ring, and reusing one waits
        // until the GPU has read it: the default 4 x 512 KiB lets the CPU get
        // only that far ahead, and Vita3K's renderer emits about that much a
        // frame, which keeps CPU and GPU in lockstep (mesa32-26).
        setenv("NOUVEAU_SWITCH_PUSHBUF_COUNT", "16", 0);
        setenv("NOUVEAU_SWITCH_PUSHBUF_KB", "1024", 0);
        // Mesa's own submission statistics, into the log (bring-up).
        setenv("NOUVEAU_SWITCH_LOG", "1", 0);
        setenv("NOUVEAU_SWITCH_LOG_INTERVAL", "2000", 0);
#endif
        // Enable the extension before creating the OpenGL context.
        setenv("NOUVEAU_SWITCH_GL_SPIRV", want_gl_spirv ? "1" : "0", 1);
        setenv("MESA_SWITCH_GL_DRIVER", use_zink ? "zink" : "nvc0", 1);
        setenv("MESA_LOADER_DRIVER_OVERRIDE", use_zink ? "zink" : "nouveau", 1);
        // Mesa's global Switch cache is shared by every homebrew and its
        // serialized NIR ABI is not versioned, so keep an app-owned versioned
        // one and never delete the global cache. Without it nouveau re-runs the
        // whole nv50_ir compile for every shader on every launch.
#ifdef __SWITCH2__
        // (the Switch 2's GPU and Mesa, apart from the Switch's)
        const char *const cache_dir = use_zink
            ? "sdmc:/switch/vita3k/cache/mesa-zink-nx2-v1"
            : "sdmc:/switch/vita3k/cache/mesa-nvc0-nx2-v1";
#else
        const char *const cache_dir = use_zink
            ? VITA3K_SWITCH_SD_DIR "cache/mesa-zink-v1"
            : VITA3K_SWITCH_SD_DIR "cache/mesa-nvc0-v1";
#endif
        errno = 0;
        if (::mkdir(cache_dir, 0777) == 0 || errno == EEXIST) {
            setenv("MESA_SHADER_CACHE_DIR", cache_dir, 1);
            unsetenv("MESA_SHADER_CACHE_DISABLE");
        } else {
            const int cache_errno = errno;
            unsetenv("MESA_SHADER_CACHE_DIR");
            setenv("MESA_SHADER_CACHE_DISABLE", "true", 1);
            LOG_WARN("Could not create the isolated {} cache (errno {}); Mesa disk cache disabled",
                use_zink ? "Zink" : "nvc0", cache_errno);
        }

        m_display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
        EGLint major = 0;
        EGLint minor = 0;
        if (m_display == EGL_NO_DISPLAY || eglInitialize(m_display, &major, &minor) != EGL_TRUE) {
            LOG_ERROR("Failed to initialize EGL for {} (error {:#x})",
                use_zink ? "Zink" : "OpenGL", static_cast<unsigned>(eglGetError()));
            destroy_render_context();
            return false;
        }
        if (eglBindAPI(EGL_OPENGL_API) != EGL_TRUE) {
            LOG_ERROR("Failed to bind the desktop OpenGL EGL API (error {:#x})",
                static_cast<unsigned>(eglGetError()));
            destroy_render_context();
            return false;
        }

        const EGLint config_attributes[] = {
            EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
            EGL_RENDERABLE_TYPE, EGL_OPENGL_BIT,
            EGL_RED_SIZE, 8,
            EGL_GREEN_SIZE, 8,
            EGL_BLUE_SIZE, 8,
            EGL_ALPHA_SIZE, 8,
            EGL_DEPTH_SIZE, 24,
            EGL_STENCIL_SIZE, 8,
            EGL_NONE,
        };
        EGLConfig config = nullptr;
        EGLint config_count = 0;
        if (eglChooseConfig(m_display, config_attributes, &config, 1, &config_count) != EGL_TRUE
            || config_count < 1) {
            LOG_ERROR("No compatible Switch OpenGL EGL configuration was found (error {:#x})",
                static_cast<unsigned>(eglGetError()));
            destroy_render_context();
            return false;
        }

        m_config = config;
        if (!create_surface()) {
            LOG_ERROR("Failed to create the Switch EGL window surface (error {:#x})",
                static_cast<unsigned>(eglGetError()));
            destroy_render_context();
            return false;
        }
#ifdef __SWITCH2__
        // (Mesa set its own swap interval with the surface, which withdraws the
        // 120 Hz request)
        nx2DisplayReapply();
#endif

        const EGLint compatibility_45[] = {
            EGL_CONTEXT_MAJOR_VERSION, 4,
            EGL_CONTEXT_MINOR_VERSION, 5,
            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT,
            EGL_NONE,
        };
        const EGLint compatibility_44[] = {
            EGL_CONTEXT_MAJOR_VERSION, 4,
            EGL_CONTEXT_MINOR_VERSION, 4,
            EGL_CONTEXT_OPENGL_PROFILE_MASK, EGL_CONTEXT_OPENGL_COMPATIBILITY_PROFILE_BIT,
            EGL_NONE,
        };
        m_context = eglCreateContext(m_display, config, EGL_NO_CONTEXT, compatibility_45);
        if (m_context == EGL_NO_CONTEXT)
            m_context = eglCreateContext(m_display, config, EGL_NO_CONTEXT, compatibility_44);
        if (m_context == EGL_NO_CONTEXT)
            m_context = eglCreateContext(m_display, config, EGL_NO_CONTEXT, nullptr);
        if (m_context == EGL_NO_CONTEXT || !make_current()) {
            LOG_ERROR("Failed to create the Switch OpenGL context (error {:#x})",
                static_cast<unsigned>(eglGetError()));
            destroy_render_context();
            return false;
        }

        LOG_INFO("Initialized {} through EGL {}.{} (GL thread {})", use_zink ? "Zink" : "native OpenGL", major, minor, gl_thread ? "on" : "off");
        return true;
    }

#ifndef __SWITCH2__
    // The home screen's picture: 1080p on the TV, 720p on the console. Before the context
    // is made, then for every frame; false when the window could not be made again.
    bool follow_docking() {
        const bool docked = appletGetOperationMode() == AppletOperationMode_Console;
        if (m_docked == docked)
            return true;
        m_docked = docked;
        // A window with buffers keeps its size.
        const bool shown = m_surface != EGL_NO_SURFACE;
        if (shown) {
            done_current();
            eglDestroySurface(m_display, m_surface);
            m_surface = EGL_NO_SURFACE;
        }
        nwindowSetDimensions(m_nwindow, docked ? 1920 : 1280, docked ? 1080 : 720);
        if (!shown)
            return true;
        if (!create_surface() || !make_current()) {
            LOG_ERROR("Home screen: no window after docking (error {:#x})", static_cast<unsigned>(eglGetError()));
            return false;
        }
        set_vsync(true);
        return true;
    }
#endif

    renderer::DisplayHandle handle() const override {
        return renderer::SwitchDisplayHandle{ m_nwindow };
    }

    // The drawable is the NWindow, not the TV. Its size is whatever libnx gave
    // it (1280x720 unless nwindowSetDimensions is called: follow_docking()) and VI scales
    // that to the panel, so it does not follow the operation mode. Reporting the docked
    // mode's 1920x1080 here instead made surface_matches_window_size() false on
    // every frame while docked, which rebuilt the swapchain once per frame.
    // On the Switch 2, libounce sizes the default window per mode
    // (nx2DisplayInit): the drawable follows docking, and the renderer rebuilds
    // its swapchain once per change.
    void drawable_size(int &width, int &height) const {
        u32 w = 0, h = 0;
        if (m_nwindow && R_SUCCEEDED(nwindowGetDimensions(m_nwindow, &w, &h)) && w && h) {
            width = static_cast<int>(w);
            height = static_cast<int>(h);
            return;
        }
#ifdef __SWITCH2__
        width = 1920;
        height = 1080;
#else
        width = 1280;
        height = 720;
#endif
    }

    int drawable_width() const override {
        int width = 0, height = 0;
        drawable_size(width, height);
        return width;
    }

    int drawable_height() const override {
        int width = 0, height = 0;
        drawable_size(width, height);
        return height;
    }

    std::vector<std::string> font_dirs() const override {
        // The Vita firmware fonts live under the emulated vita fs; the
        // Switch's system fonts stand in for them (switch_write_shared_fonts).
        switch_write_shared_fonts();
        return { SWITCH_FONT_DIR };
    }

    void *get_proc_address(const char *name) const override {
        return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(eglGetProcAddress(name)));
    }

    bool make_current() override {
        if (m_display == EGL_NO_DISPLAY || m_surface == EGL_NO_SURFACE || m_context == EGL_NO_CONTEXT)
            return false;
        if (eglGetCurrentContext() == m_context)
            return true;
        return eglMakeCurrent(m_display, m_surface, m_surface, m_context) == EGL_TRUE;
    }

    void done_current() override {
        if (m_display != EGL_NO_DISPLAY && eglGetCurrentContext() == m_context)
            eglMakeCurrent(m_display, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
    }

    void swap_buffers() override {
        if (m_display != EGL_NO_DISPLAY && m_surface != EGL_NO_SURFACE)
            eglSwapBuffers(m_display, m_surface);
    }

    bool set_vsync(bool enabled) override {
        if (m_display == EGL_NO_DISPLAY)
            return false;
#ifdef __SWITCH2__
        // (eglSwapInterval withdraws the 120 Hz request)
        const bool set = eglSwapInterval(m_display, enabled ? 1 : 0) == EGL_TRUE;
        nx2DisplayApply(enabled ? 1 : 0);
        return set;
#else
        return eglSwapInterval(m_display, enabled ? 1 : 0) == EGL_TRUE;
#endif
    }

    void prepare_for_render_thread() override {
        done_current();
    }

    void destroy_render_context() override {
        // Keep the Vulkan path completely outside EGL. In the unified Mesa
        // build eglReleaseThread() also reaches shared Nouveau process state;
        // calling it for a frame host that never owned EGL could tear down
        // state immediately before NVK initialized.
        if (m_display == EGL_NO_DISPLAY && m_surface == EGL_NO_SURFACE && m_context == EGL_NO_CONTEXT)
            return;
        done_current();
        if (m_display != EGL_NO_DISPLAY && m_context != EGL_NO_CONTEXT) {
            eglDestroyContext(m_display, m_context);
            m_context = EGL_NO_CONTEXT;
        }
        if (m_display != EGL_NO_DISPLAY && m_surface != EGL_NO_SURFACE) {
            eglDestroySurface(m_display, m_surface);
            m_surface = EGL_NO_SURFACE;
        }
        if (m_display != EGL_NO_DISPLAY) {
            eglTerminate(m_display);
            m_display = EGL_NO_DISPLAY;
        }
        eglReleaseThread();
#ifndef __SWITCH2__
        // Hand NWindow back completely clean so Deko3D/Vulkan running in-process
        // never inherits stale preallocated BufferQueue slots or EGL transforms.
        if (m_nwindow && nwindowIsValid(m_nwindow)) {
            nwindowReleaseBuffers(m_nwindow);
            nwindowSetCrop(m_nwindow, 0, 0, 0, 0);
            nwindowSetTransform(m_nwindow, 0);
            for (s32 slot = 0; slot < 8; ++slot)
                bqSetPreallocatedBuffer(&m_nwindow->bq, slot, nullptr);
        }
#endif
    }

private:
    bool create_surface() {
        m_surface = eglCreateWindowSurface(m_display, m_config, static_cast<EGLNativeWindowType>(m_nwindow), nullptr);
        return m_surface != EGL_NO_SURFACE;
    }

    NWindow *m_nwindow = nullptr;
    EGLConfig m_config = nullptr;
#ifndef __SWITCH2__
    std::optional<bool> m_docked; // the mode the window's size is for
#endif
    EGLDisplay m_display = EGL_NO_DISPLAY;
    EGLSurface m_surface = EGL_NO_SURFACE;
    EGLContext m_context = EGL_NO_CONTEXT;
};

// Started from a game's own HOME menu shortcut: that game, and the HOME menu
// again when it ends (never this program's home screen).
static bool g_shortcut_mode = false;

#ifdef VITA3K_SWITCH32
// Software Update has a new Vista ready, and this one could not restart itself.
static bool g_start_through_loader = false;

// Vista's NRO as the homebrew loader takes it, or empty when there is no loader to start it.
static std::string vista_nro_for_loader() {
    char nro[FS_MAX_PATH + 16];
    if (!envHasNextLoad() || switch32_vista_nro(nro, sizeof(nro)) != 0)
        return {};
    const char *path = strncasecmp(nro, "sdmc:", 5) ? nro : nro + 5;
    return path[0] == '/' ? path : "";
}

static char g_teardown_title[32];
static int g_teardown_exit_code;
static std::atomic<bool> g_teardown_exiting{ false };

// Leaves a game's session that does not stop: the menu again (a fresh start, as at the
// end of every game), showing how the game ended, or for a HOME menu shortcut / app exit
// the HOME menu, as its games end.
static void leave_session(int exit_code, const char *note) {
    if (auto logger = spdlog::default_logger())
        logger->flush();
    const bool exiting = g_teardown_exiting.load(std::memory_order_relaxed);
    const auto exit_application_now = [exit_code]() {
        release_exit_lock();
        Service *const self_controller = appletGetServiceSession_SelfController();
        if (self_controller && R_SUCCEEDED(serviceDispatch(self_controller, 0))) {
            for (int i = 0; i < 50; ++i)
                svcSleepThread(100000000ULL);
        }
        std::_Exit(exit_code);
    };
    if (g_shortcut_mode || exiting) {
        switch32_boot_note("%s", note);
        exit_application_now();
    }
    if (FILE *f = std::fopen(SWITCH32_LAST_SESSION_PATH, "w")) {
        std::fprintf(f, "%s %d\n", g_teardown_title[0] ? g_teardown_title : "-", exit_code);
        std::fclose(f);
    }
    switch32_boot_note("%s", note);
    const Result rc = vista_restart_program();
    // vista_restart_program() never returns on success. If it returned, restarting
    // into Vista is unavailable (e.g. Title Override or Sphaira one-shot exefs override)
    // and we are in stuck-thread/watchdog teardown where returning to hbl32 is unsafe.
    // Exit cleanly instead of sleeping forever.
    switch32_boot_note("teardown: restart unavailable (0x%X), exiting", rc);
    exit_application_now();
}

// The watchdog's way out (switch32_support.c), on its thread while the main thread is
// stuck: the game closed because of an error, as far as the menu is concerned.
static void teardown_stuck() {
    leave_session(-1, g_teardown_exiting.load(std::memory_order_relaxed) ? "watchdog: exiting" : "watchdog: restarting into the menu");
}
#endif

#ifdef VITA3K_SWITCH32
// Written before a shortcut restarts itself: the game it restarts into.
#define SWITCH32_SHORTCUT_RESTART_PATH VITA3K_SWITCH_SD_DIR ".shortcut_restart"

namespace {
// The game's picture (pic0, dimmed) with its icon in the middle, drawn with
// the CPU straight into the window.
void draw_shortcut_splash(const std::string &title_id) {
    const std::string sys = VITA3K_SWITCH_SD_DIR "vita/ux0/app/" + title_id + "/sce_sys/";
    const vfe::Image picture = vfe::load_image(sys + "pic0.png");
    const vfe::Image icon = vfe::load_image(sys + "icon0.png");
    Framebuffer fb{};
    if (R_FAILED(framebufferCreate(&fb, nwindowGetDefault(), 1280, 720, PIXEL_FORMAT_RGBA_8888, 2)))
        return;
    framebufferMakeLinear(&fb);
    u32 stride = 0;
    auto *pixels = static_cast<u8 *>(framebufferBegin(&fb, &stride));
    const auto sample = [](const vfe::Image &image, float u, float v, int c) {
        const int x = std::clamp(static_cast<int>(u * image.width), 0, image.width - 1);
        const int y = std::clamp(static_cast<int>(v * image.height), 0, image.height - 1);
        return image.rgba[(static_cast<size_t>(y) * image.width + x) * 4 + c];
    };
    constexpr int ICON = 256, ICON_X = (1280 - ICON) / 2, ICON_Y = (720 - ICON) / 2;
    for (int y = 0; y < 720; y++) {
        u8 *row = pixels + static_cast<size_t>(y) * stride;
        for (int x = 0; x < 1280; x++) {
            float rgb[3];
            if (picture) {
                for (int c = 0; c < 3; c++)
                    rgb[c] = sample(picture, (x + 0.5f) / 1280.f, (y + 0.5f) / 720.f, c) * 0.45f;
            } else {
                const float t = y / 719.f; // deep blue to the home screen's aqua
                rgb[0] = 8 + 10 * t, rgb[1] = 24 + 70 * t, rgb[2] = 48 + 110 * t;
            }
            const int ix = x - ICON_X, iy = y - ICON_Y;
            if (icon && ix >= 0 && iy >= 0 && ix < ICON && iy < ICON) {
                const float a = sample(icon, (ix + 0.5f) / ICON, (iy + 0.5f) / ICON, 3) / 255.f;
                for (int c = 0; c < 3; c++)
                    rgb[c] = rgb[c] * (1.f - a) + sample(icon, (ix + 0.5f) / ICON, (iy + 0.5f) / ICON, c) * a;
            }
            row[x * 4 + 0] = static_cast<u8>(rgb[0]);
            row[x * 4 + 1] = static_cast<u8>(rgb[1]);
            row[x * 4 + 2] = static_cast<u8>(rgb[2]);
            row[x * 4 + 3] = 255;
        }
    }
    framebufferEnd(&fb);
    svcSleepThread(400'000'000ll); // long enough to be seen
    framebufferClose(&fb);
}
} // namespace

// A shortcut the HOME menu has just started shows its game's splash and
// starts again into the game. Games from the main icon always run in a process
// the home screen restarted into after drawing with the GPU; a cold-started
// shortcut that went straight to Vulkan showed only black (r15) and one hung
// in device setup, so a shortcut takes that same road (cause not confirmed).
void switch32_shortcut_first_start() {
    char title[32] = {};
    if (switch32_shortcut_title(title, sizeof(title)) != 0)
        return;
    if (FILE *f = std::fopen(SWITCH32_SHORTCUT_RESTART_PATH, "r")) {
        char marked[32] = {};
        const bool read = std::fscanf(f, "%31s", marked) == 1;
        std::fclose(f);
        std::remove(SWITCH32_SHORTCUT_RESTART_PATH);
        if (read && std::strcmp(marked, title) == 0) {
            switch32_boot_note("shortcut %s: restarted, starting the game", title);
            return;
        }
    }
    switch32_boot_note("shortcut %s: started from the HOME menu, splash then restart", title);
    draw_shortcut_splash(title);
    if (FILE *f = std::fopen(SWITCH32_SHORTCUT_RESTART_PATH, "w")) {
        std::fprintf(f, "%s\n", title);
        std::fclose(f);
    }
    const Result rc = vista_restart_program();
    switch32_boot_note("shortcut %s: restart failed (0x%X), starting here", title, rc);
    std::remove(SWITCH32_SHORTCUT_RESTART_PATH);
}
#endif

#ifdef VITA3K_SWITCH32
// A game that starts another of its programs (sceAppMgrLoadExec: Uncharted's launcher
// starts uncharted.self) gets it in a fresh start of Vista, as the Vita gives it a new
// process. In the same process the second session was handed memory the first one left
// marked in use by the kernel: its threads could not be created (2001-0106) and it did
// not start. Each field is written as its length and its bytes.
static bool write_load_exec_request(const AppLaunchRequest &request) {
    FILE *f = std::fopen(SWITCH32_LOAD_EXEC_PATH, "wb");
    if (!f)
        return false;
    const auto field = [f](const std::string &text) {
        std::fprintf(f, "%u ", static_cast<unsigned>(text.size()));
        std::fwrite(text.data(), 1, text.size(), f);
        std::fputc('\n', f);
    };
    field(request.app_path);
    field(request.self_path);
    std::fprintf(f, "%u\n", static_cast<unsigned>(request.argv.size()));
    for (const std::string &arg : request.argv)
        field(arg);
    const bool written = !std::ferror(f);
    if (std::fclose(f) != 0 || !written) {
        std::remove(SWITCH32_LOAD_EXEC_PATH);
        return false;
    }
    return true;
}

// The title the request is for, or empty, leaving the request for run_game.
static std::string load_exec_title() {
    FILE *f = std::fopen(SWITCH32_LOAD_EXEC_PATH, "rb");
    if (!f)
        return {};
    unsigned size = 0;
    char title[32] = {};
    const bool read = std::fscanf(f, "%u", &size) == 1 && std::fgetc(f) == ' ' && size > 0 && size < sizeof(title)
        && std::fread(title, 1, size, f) == size;
    std::fclose(f);
    if (!read)
        std::remove(SWITCH32_LOAD_EXEC_PATH);
    return read ? title : std::string{};
}

// Read once: a game that cannot start this way does not come back at the next start.
static std::optional<AppLaunchRequest> take_load_exec_request(const std::string &title_id) {
    FILE *f = std::fopen(SWITCH32_LOAD_EXEC_PATH, "rb");
    if (!f)
        return std::nullopt;
    const auto field = [f](std::string &text) {
        unsigned size = 0;
        if (std::fscanf(f, "%u", &size) != 1 || std::fgetc(f) != ' ' || size > 4096)
            return false;
        text.assign(size, '\0');
        return (size == 0 || std::fread(text.data(), 1, size, f) == size) && std::fgetc(f) == '\n';
    };
    AppLaunchRequest request{ .reason = AppLaunchReason::LoadExec };
    unsigned count = 0;
    bool read = field(request.app_path) && field(request.self_path) && std::fscanf(f, "%u", &count) == 1
        && std::fgetc(f) == '\n' && count <= 64;
    request.argv.resize(read ? count : 0);
    for (std::string &arg : request.argv)
        read = read && field(arg);
    std::fclose(f);
    std::remove(SWITCH32_LOAD_EXEC_PATH);
    if (!read || request.app_path != title_id || request.self_path.empty()) {
        LOG_WARN("LoadExec: the request left for {} could not be read", title_id);
        return std::nullopt;
    }
    return request;
}
#endif

// Resolve which title to boot: a HOME menu shortcut's, an explicit "-r <TITLEID>" argument's, else the one in the
// optional "sdmc:/switch/vista/autoboot.txt".
std::string resolve_title_id(int argc, char *argv[]) {
#ifdef VITA3K_SWITCH32
    // (first: a shortcut passes "-r" as well, and its game ends at the HOME menu)
    char shortcut[32] = {};
    if (switch32_shortcut_title(shortcut, sizeof(shortcut)) == 0) {
        g_shortcut_mode = true;
        SWITCH32_BOOT_NOTE("HOME menu shortcut for %s", shortcut);
        return shortcut;
    }
#endif
    for (int i = 0; i + 1 < argc; i++) {
        if (std::string(argv[i]) == "-r")
            return argv[i + 1];
    }

#ifdef VITA3K_SWITCH32
    if (FILE *f = std::fopen(SWITCH32_LAUNCH_REQUEST_PATH, "r")) {
        char title[32] = {};
        const bool read = std::fscanf(f, "%31s", title) == 1;
        std::fclose(f);
        std::remove(SWITCH32_LAUNCH_REQUEST_PATH);
        if (read)
            return title;
    }
    if (std::string title = load_exec_title(); !title.empty()) {
        SWITCH32_BOOT_NOTE("LoadExec: %s's next program", title.c_str());
        return title;
    }
#endif

    std::ifstream autoboot(VITA3K_SWITCH_SD_DIR "autoboot.txt");
    if (autoboot) {
        std::string id;
        std::getline(autoboot, id);
        while (!id.empty() && (id.back() == '\r' || id.back() == '\n' || id.back() == ' '))
            id.pop_back();
        return id;
    }

    return {};
}

// Console-based title picker, used when Vita3K is started without the SDL
// launcher. consoleExit releases the framebuffer console before the Vulkan
// renderer takes over the NWindow. Returns the chosen title id, or empty.
std::string select_title_from_console() {
    auto *emuenv = get_emuenv();
    std::vector<app::AppEntry> apps = emuenv ? app::get_apps(*emuenv) : std::vector<app::AppEntry>{};
    SWITCH32_BOOT_NOTE("menu: %d games", static_cast<int>(apps.size()));

    consoleInit(nullptr);
    PadState pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&pad);

    int selected = 0;
    std::string result;
    bool dirty = true;
#ifdef VITA3K_SWITCH32
    std::string last_session;
    if (FILE *f = std::fopen(SWITCH32_LAST_SESSION_PATH, "r")) {
        char title[32] = {};
        int code = 0;
        if (std::fscanf(f, "%31s %d", title, &code) == 2)
            last_session = fmt::format("Last run: {} {}.", title,
                code == 0 ? "ended" : "ended with an error (see " VITA3K_SWITCH_SD_DIR "vista.log)");
        std::fclose(f);
        std::remove(SWITCH32_LAST_SESSION_PATH);
    }
#endif
    while (appletMainLoop()) {
        padUpdate(&pad);
        const u64 kdown = padGetButtonsDown(&pad);
        if (kdown & HidNpadButton_Plus)
            break;
        if ((kdown & HidNpadButton_Y) && emuenv) {
            // Install pending files from sdmc:/switch/vita3k/install/, then rescan.
            consoleExit(nullptr);
            SWITCH32_BOOT_NOTE("menu: installing");
            run_switch_installer(*emuenv);
            app::init_apps_list(*emuenv);
            apps = app::get_apps(*emuenv);
            SWITCH32_BOOT_NOTE("menu: install done, %d games", static_cast<int>(apps.size()));
            selected = 0;
            consoleInit(nullptr);
            dirty = true;
        }
        if (!apps.empty()) {
            if (kdown & HidNpadButton_Down) {
                selected = (selected + 1) % static_cast<int>(apps.size());
                dirty = true;
            }
            if (kdown & HidNpadButton_Up) {
                selected = (selected + static_cast<int>(apps.size()) - 1) % static_cast<int>(apps.size());
                dirty = true;
            }
            if (kdown & HidNpadButton_A) {
                result = apps[selected].title_id;
                break;
            }
        }

        if (dirty) {
            printf("\x1b[2J\x1b[H"); // clear screen + cursor home
#ifdef VITA3K_SWITCH32
            printf("=== Vista ===\n\n");
            if (!last_session.empty())
                printf("%s\n\n", last_session.c_str());
#else
            printf("=== Vita3K (Nintendo Switch) ===\n\n");
#endif
            if (apps.empty()) {
                printf("No games installed.\n\n");
                printf("To install: put your firmware (.PUP) and/or game\n");
                printf("(.pkg + its work.bin) in:\n");
                printf("  " VITA3K_SWITCH_SD_DIR "install/\n");
                printf("then press Y to install.\n\n");
                printf("Y: install pending files    +: exit\n");
            } else {
                printf("Select a game:\n\n");
                for (int i = 0; i < static_cast<int>(apps.size()); i++) {
                    printf(" %s %s  [%s]\n", i == selected ? ">" : " ",
                        apps[i].title.c_str(), apps[i].title_id.c_str());
                }
                printf("\nD-pad: move   A: launch   Y: install   +: exit\n");
            }
            dirty = false;
        }
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    return result;
}

#ifdef VITA3K_SWITCH32
namespace {


// The home screen's settings, by config.yml key: the ones a game may have of
// its own live in Vita3K's per-game configuration (config/config_<app>.xml),
// the rest only in config.yml.
std::string bool_text(bool value) {
    return value ? "true" : "false";
}

bool text_bool(const std::string &value) {
    return value == "true" || value == "1";
}

std::string current_value(const Config::CurrentConfig &cc, const std::string &key) {
    if (key == "backend-renderer") return cc.backend_renderer;
    if (key == "resolution-multiplier") return fmt::format("{}", cc.resolution_multiplier);
    if (key == "docked-resolution-multiplier") return fmt::format("{}", cc.docked_resolution_multiplier);
    if (key == "high-accuracy") return bool_text(cc.high_accuracy);
    if (key == "force-full-precision") return bool_text(cc.force_full_precision);
    if (key == "screen-filter") return cc.screen_filter;
    if (key == "fsr-sharpness") return fmt::format("{:.1f}", cc.fsr_sharpness);
    if (key == "stretch_the_display_area") return bool_text(cc.stretch_the_display_area);
    if (key == "v-sync") return bool_text(cc.v_sync);
    if (key == "switch-lsfg-enabled") return bool_text(cc.switch_lsfg_enabled);
    if (key == "switch-lsfg-mode") return cc.switch_lsfg_mode;
    if (key == "switch-lsfg-multiplier") return std::to_string(cc.switch_lsfg_multiplier);
    if (key == "switch-lsfg-target-fps") return std::to_string(cc.switch_lsfg_target_fps);
    if (key == "switch-lsfg-flow-scale") return fmt::format("{}", cc.switch_lsfg_flow_scale);
    if (key == "switch-lsfg-performance") return bool_text(cc.switch_lsfg_performance);
    if (key == "switch-lsfg-fp16") return bool_text(cc.switch_lsfg_fp16);
    if (key == "switch-lsfg-120hz") return bool_text(cc.switch_lsfg_120hz);
    if (key == "switch-mako-scaler") return bool_text(cc.switch_mako_scaler);
    if (key == "switch-mako-sharpness") return std::to_string(cc.switch_mako_sharpness);
    if (key == "switch-mako-smaa") return bool_text(cc.switch_mako_smaa);
    if (key == "anisotropic-filtering") return std::to_string(cc.anisotropic_filtering);
    if (key == "disable-surface-sync") return bool_text(cc.disable_surface_sync);
    if (key == "surface-sync-max-pixels") return std::to_string(cc.surface_sync_max_pixels);
    if (key == "async-pipeline-compilation") return bool_text(cc.async_pipeline_compilation);
    if (key == "shader-prepare") return bool_text(cc.shader_prepare);
    if (key == "vblank-rate") return std::to_string(cc.vblank_rate);
    if (key == "audio-volume") return std::to_string(cc.audio_volume);
    if (key == "ngs-enable") return bool_text(cc.ngs_enable);
    if (key == "ngs-hw-mixer") return bool_text(cc.ngs_hw_mixer);
    if (key == "sys-lang") return std::to_string(cc.sys_lang);
    if (key == "sys-button") return std::to_string(cc.sys_button);
    if (key == "sys-date-format") return std::to_string(cc.sys_date_format);
    if (key == "sys-time-format") return std::to_string(cc.sys_time_format);
    if (key == "pstv-mode") return bool_text(cc.pstv_mode);
    if (key == "file-loading-delay") return std::to_string(cc.file_loading_delay);
    if (key == "psn-signed-in") return bool_text(cc.psn_signed_in);
    if (key == "netcheck-offline") return bool_text(cc.netcheck_offline);
    if (key == "switch-swap-ab") return bool_text(cc.switch_swap_ab);
    if (key == "switch-swap-shoulders") return bool_text(cc.switch_swap_shoulders);
    // The rear touchpad: global, and a game may have its own.
    if (key == "switch-touch-mode") return cc.switch_rear_touchpad;
    return {};
}

bool set_current_value(Config::CurrentConfig &cc, const std::string &key, const std::string &v) {
    if (key == "backend-renderer") cc.backend_renderer = v;
    else if (key == "resolution-multiplier") cc.resolution_multiplier = std::strtof(v.c_str(), nullptr);
    else if (key == "docked-resolution-multiplier") cc.docked_resolution_multiplier = std::strtof(v.c_str(), nullptr);
    else if (key == "high-accuracy") cc.high_accuracy = text_bool(v);
    else if (key == "force-full-precision") cc.force_full_precision = text_bool(v);
    else if (key == "screen-filter") cc.screen_filter = v;
    else if (key == "fsr-sharpness") cc.fsr_sharpness = std::strtof(v.c_str(), nullptr);
    else if (key == "stretch_the_display_area") cc.stretch_the_display_area = text_bool(v);
    else if (key == "v-sync") cc.v_sync = text_bool(v);
    else if (key == "switch-lsfg-enabled") cc.switch_lsfg_enabled = text_bool(v);
    else if (key == "switch-lsfg-mode") cc.switch_lsfg_mode = v == "fixed" ? "fixed" : "adaptive";
    else if (key == "switch-lsfg-multiplier") cc.switch_lsfg_multiplier = std::clamp(std::atoi(v.c_str()), 2, 4);
    else if (key == "switch-lsfg-target-fps") cc.switch_lsfg_target_fps = std::max(0, std::atoi(v.c_str()));
    else if (key == "switch-lsfg-flow-scale") cc.switch_lsfg_flow_scale = std::strtof(v.c_str(), nullptr);
    else if (key == "switch-lsfg-performance") cc.switch_lsfg_performance = text_bool(v);
    else if (key == "switch-lsfg-fp16") cc.switch_lsfg_fp16 = text_bool(v);
    else if (key == "switch-lsfg-120hz") cc.switch_lsfg_120hz = text_bool(v);
    else if (key == "switch-mako-scaler") cc.switch_mako_scaler = text_bool(v);
    else if (key == "switch-mako-sharpness") cc.switch_mako_sharpness = std::clamp(std::atoi(v.c_str()), 0, 100);
    else if (key == "switch-mako-smaa") cc.switch_mako_smaa = text_bool(v);
    else if (key == "anisotropic-filtering") cc.anisotropic_filtering = std::atoi(v.c_str());
    else if (key == "disable-surface-sync") cc.disable_surface_sync = text_bool(v);
    else if (key == "surface-sync-max-pixels") cc.surface_sync_max_pixels = std::atoi(v.c_str());
    else if (key == "async-pipeline-compilation") cc.async_pipeline_compilation = text_bool(v);
    else if (key == "shader-prepare") cc.shader_prepare = text_bool(v);
    else if (key == "vblank-rate") cc.vblank_rate = std::atoi(v.c_str());
    else if (key == "audio-volume") cc.audio_volume = std::atoi(v.c_str());
    else if (key == "ngs-enable") cc.ngs_enable = text_bool(v);
    else if (key == "ngs-hw-mixer") cc.ngs_hw_mixer = text_bool(v);
    else if (key == "sys-lang") cc.sys_lang = std::atoi(v.c_str());
    else if (key == "sys-button") cc.sys_button = std::atoi(v.c_str());
    else if (key == "sys-date-format") cc.sys_date_format = std::atoi(v.c_str());
    else if (key == "sys-time-format") cc.sys_time_format = std::atoi(v.c_str());
    else if (key == "pstv-mode") cc.pstv_mode = text_bool(v);
    else if (key == "file-loading-delay") cc.file_loading_delay = std::atoi(v.c_str());
    else if (key == "psn-signed-in") cc.psn_signed_in = text_bool(v);
    else if (key == "netcheck-offline") cc.netcheck_offline = text_bool(v);
    else if (key == "switch-swap-ab") cc.switch_swap_ab = text_bool(v);
    else if (key == "switch-swap-shoulders") cc.switch_swap_shoulders = text_bool(v);
    else if (key == "switch-touch-mode") cc.switch_rear_touchpad = v;
    else return false;
    return true;
}

std::string global_value(const Config &cfg, const std::string &key) {
    if (key == "switch-button-a") return cfg.switch_button_a;
    if (key == "switch-button-b") return cfg.switch_button_b;
    if (key == "switch-button-x") return cfg.switch_button_x;
    if (key == "switch-button-y") return cfg.switch_button_y;
    if (key == "controller-analog-multiplier") return fmt::format("{}", cfg.controller_analog_multiplier);
    if (key == "switch-stick-deadzone") return std::to_string(cfg.switch_stick_deadzone);
    if (key == "switch-home-shortcuts") return shortcuts_enabled(cfg) ? "on" : "off";
    if (key == "disable-motion") return bool_text(cfg.disable_motion);
    if (key == "performance-overlay") return bool_text(cfg.performance_overlay);
    if (key == "performance-overlay-detail") return std::to_string(cfg.performance_overlay_detail);
    if (key == "performance-overlay-position") return std::to_string(cfg.performance_overlay_position);
    if (key == "show-compile-shaders") return bool_text(cfg.show_compile_shaders);
    if (key == "switch-ui-sounds") return bool_text(cfg.switch_ui_sounds);
    if (key == "file-logging") return bool_text(cfg.file_logging);
    if (key == "switch-home-wallpaper") return cfg.switch_home_wallpaper;
    if (key == "switch-home-accent") return cfg.switch_home_accent;
    if (key == "switch-home-bubbles") return bool_text(cfg.switch_home_bubbles);
    if (key == "switch-home-music") return cfg.switch_home_music && !cfg.switch_home_music_file.empty() ? cfg.switch_home_music_file : bool_text(cfg.switch_home_music);
    if (key == "switch-home-icons") return cfg.switch_home_icons;
    if (key == "switch-home-icon-size") return cfg.switch_home_icon_size;
    if (key == "switch-home-icon-style") return cfg.switch_home_icon_style;
    if (key == "switch-steamgriddb-key") return cfg.switch_steamgriddb_key;
    return {};
}

void set_global_value(Config &cfg, const std::string &key, const std::string &v) {
    if (key == "switch-button-a") cfg.switch_button_a = v;
    else if (key == "switch-button-b") cfg.switch_button_b = v;
    else if (key == "switch-button-x") cfg.switch_button_x = v;
    else if (key == "switch-button-y") cfg.switch_button_y = v;
    else if (key == "controller-analog-multiplier") cfg.controller_analog_multiplier = std::strtof(v.c_str(), nullptr);
    else if (key == "switch-stick-deadzone") cfg.switch_stick_deadzone = std::atoi(v.c_str());
    else if (key == "disable-motion") cfg.disable_motion = text_bool(v);
    else if (key == "performance-overlay") cfg.performance_overlay = text_bool(v);
    else if (key == "performance-overlay-detail") cfg.performance_overlay_detail = std::atoi(v.c_str());
    else if (key == "performance-overlay-position") cfg.performance_overlay_position = std::atoi(v.c_str());
    else if (key == "show-compile-shaders") cfg.show_compile_shaders = text_bool(v);
    else if (key == "switch-ui-sounds") cfg.switch_ui_sounds = text_bool(v);
    else if (key == "file-logging") {
        cfg.file_logging = text_bool(v);
        switch_apply_logs(cfg);
    }
    else if (key == "switch-home-shortcuts") cfg.switch_home_shortcuts = v;
    else if (key == "switch-home-wallpaper") cfg.switch_home_wallpaper = v;
    else if (key == "switch-home-accent") cfg.switch_home_accent = v;
    else if (key == "switch-home-bubbles") cfg.switch_home_bubbles = text_bool(v);
    else if (key == "switch-home-music") {
        // On, off, Vista's own music ("vista", even with songs in music/home), or one
        // song (a Vita theme's music or one of the player's): on, with that song.
        const bool on_off = v == "true" || v == "false";
        cfg.switch_home_music = on_off ? text_bool(v) : true;
        cfg.switch_home_music_file = on_off ? std::string() : v;
    }
    else if (key == "switch-home-icons") cfg.switch_home_icons = v;
    else if (key == "switch-home-icon-size") cfg.switch_home_icon_size = v;
    else if (key == "switch-home-icon-style") cfg.switch_home_icon_style = v;
    else if (key == "switch-steamgriddb-key") cfg.switch_steamgriddb_key = v;
}

// The global values of the settings a game may override.
Config::CurrentConfig global_current(const EmuEnvState &emuenv) {
    Config copy;
    copy = emuenv.cfg;
    config::set_current_config(copy, emuenv.config_path, {});
    return copy.current_config;
}

// What a content is, by its param.sfo category, for the Library.
std::string library_kind(const std::string &category, bool homebrew) {
    if (category.contains("gp"))
        return "Update";
    if (category == "ac")
        return "Add-on";
    return homebrew ? "Homebrew" : "Game";
}

// Folder names that should never be recursively traversed when scanning custom
// user folders (OS metadata, Switch CFW/NAND trees, and Vita runtime dirs).
bool is_skipped_scan_dir(const std::string &lower_name) {
    return lower_name.empty() || lower_name.starts_with(".") || lower_name.ends_with(".installed")
        || lower_name == "$recycle.bin" || lower_name == "system volume information"
        || lower_name == "nintendo" || lower_name == "atmosphere" || lower_name == "bootloader"
        || lower_name == "emummc" || lower_name == "sce_sys" || lower_name == "sce_module"
        || lower_name == "sce_pfs" || lower_name == "ux0" || lower_name == "vita";
}

// A game dumped as its folders (NoNpDrm, FAGDec), waiting in install/ unzipped:
// the shallowest folder in it with a param.sfo (the game's own before an
// update's or add-on's at the same depth), down to `max_depth` folders; empty
// when there is none. Bounded and cancellable so huge USB/SMB trees cannot hang.
fs::path dump_content(const fs::path &root, unsigned max_depth = 3, const std::atomic<bool> *abort1 = nullptr,
    const std::atomic<bool> *abort2 = nullptr) {
    const auto stopped = [&]() {
        return (abort1 && abort1->load(std::memory_order_acquire)) || (abort2 && abort2->load(std::memory_order_acquire));
    };
    std::vector<fs::path> level{ root };
    size_t visited = 0;
    constexpr size_t MAX_DIRS = 64;
    for (unsigned depth = 0; depth <= max_depth && !level.empty(); depth++) {
        fs::path found;
        for (const fs::path &folder : level) {
            if (stopped())
                return {};
            std::error_code error;
            if (!fs::is_regular_file(folder / "sce_sys/param.sfo", error))
                continue;
            vfs::FileBuffer param;
            sfo::SfoAppInfo info;
            const bool app = fs_utils::read_data(folder / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, 0)
                && !info.app_category.contains("gp") && info.app_category != "ac";
            if (app)
                return folder;
            if (found.empty())
                found = folder;
        }
        if (!found.empty())
            return found;
        if (depth == max_depth)
            break;
        std::vector<fs::path> next;
        for (const fs::path &folder : level) {
            if (stopped())
                return {};
            if (visited >= MAX_DIRS)
                break; // what was listed so far is still looked through
            std::error_code error;
            for (fs::directory_iterator it(folder, error), end; !error && it != end; it.increment(error)) {
                if (stopped())
                    return {};
                if (visited >= MAX_DIRS)
                    break;
                std::error_code inner;
                std::string name = it->path().filename().string();
                std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (!is_skipped_scan_dir(name) && !it->is_symlink(inner) && it->is_directory(inner)) {
                    next.push_back(it->path());
                    visited++;
                }
            }
        }
        level.swap(next);
    }
    return {};
}

// A SteamGridDB icon can be 1024 pixels wide. The home screen shows it at 124, and
// decodes each chosen one before its first frame.
void shrink_icon(const std::string &path) {
    constexpr int SIDE = 256;
    int width = 0, height = 0, channels = 0;
    if (!stbi_info(path.c_str(), &width, &height, &channels) || std::max(width, height) <= SIDE)
        return;
    const vfe::Image icon = vfe::fitted(vfe::load_image(path), SIDE);
    const std::string part = path + ".part";
    if (icon && stbi_write_png(part.c_str(), icon.width, icon.height, 4, icon.rgba.data(), icon.width * 4)) {
        std::remove(path.c_str());
        std::rename(part.c_str(), path.c_str());
    } else {
        std::remove(part.c_str());
    }
}

// (Before RC14, installing the player's own copy left an empty file.)
bool compiler_installed(const fs::path &vita_fs) {
    std::error_code error;
    const uintmax_t size = fs::file_size(vita_fs / "ur0/data/libshacccg.suprx", error);
    return !error && size > 0;
}

// How much a folder holds. The sizes are in the folders' listings: asking for each
// file's is five requests, and the thousands of a few games kept the system's file
// service (on core 3) busy for a minute.
uint64_t folder_size(const fs::path &root, const std::atomic<bool> &stop) {
    FsFileSystem *card = nullptr;
    char path[FS_MAX_PATH] = {};
    if (fsdevTranslatePath(root.c_str(), &card, path) != 0)
        return 0;
    uint64_t total = 0;
    std::vector<FsDirectoryEntry> entries(64);
    std::vector<std::string> folders{ path };
    while (!folders.empty() && !stop) {
        const std::string folder = std::move(folders.back());
        folders.pop_back();
        std::snprintf(path, sizeof(path), "%s", folder.c_str()); // (a path is sent as its whole buffer)
        FsDir dir;
        if (folder.size() >= sizeof(path) || R_FAILED(fsFsOpenDirectory(card, path, FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles, &dir)))
            continue;
        s64 count = 0;
        while (!stop && R_SUCCEEDED(fsDirRead(&dir, &count, entries.size(), entries.data())) && count > 0) {
            for (s64 i = 0; i < count; i++) {
                if (entries[i].type == FsDirEntryType_File)
                    total += static_cast<uint64_t>(entries[i].file_size);
                else
                    folders.push_back(folder + '/' + entries[i].name);
            }
        }
        fsDirClose(&dir);
    }
    return total;
}

// A Vita theme installed in ux0:theme (from a theme's .pkg or a custom theme's
// .zip/.vpk): its name, its home screen pictures and its music, as the home
// screen's Wallpaper and Music settings offer them.
struct VitaThemeFiles {
    std::string dir; // its folder in ux0:theme or ux0:customtheme
    std::string title;
    std::vector<std::string> backgrounds;
    std::vector<int> text_colors; // the words on each background (0xRRGGBB, -1: none given)
    std::string music;
    std::string settings_icon; // its Settings bubble
    int bar_color = -1, indicator_color = -1; // its information bar, and what is on it
};

// A theme.xml colour: "ffRRGGBB", the alpha first. As Vita3K reads them, the
// last six digits; -1 for none.
int vita_theme_color(const pugi::xml_node &node) {
    std::string text = node.text().as_string();
    std::erase_if(text, [](unsigned char c) { return std::isspace(c); });
    if (text.size() < 6)
        return -1;
    text = text.substr(text.size() - 6);
    if (!std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isxdigit(c); }))
        return -1;
    return static_cast<int>(std::strtoul(text.c_str(), nullptr, 16));
}

std::string lower_text(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// A file its theme.xml names, in the theme's folder. The Vita's names do not
// mind case and the card's do, so each part is looked up without it too.
fs::path vita_theme_file(const fs::path &dir, std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    while (!name.empty() && name.front() == '/')
        name.erase(0, 1);
    if (name.empty() || name.find("..") != std::string::npos)
        return {};
    std::error_code error;
    if (fs::is_regular_file(dir / name, error))
        return dir / name;
    fs::path at = dir;
    for (const fs::path &part : fs::path(name)) {
        const std::string wanted = lower_text(part.string());
        fs::path found;
        error.clear();
        for (fs::directory_iterator it(at, error), end; !error && it != end; it.increment(error))
            if (lower_text(it->path().filename().string()) == wanted) {
                found = it->path();
                break;
            }
        if (found.empty())
            return {};
        at = found;
    }
    return fs::is_regular_file(at, error) ? at : fs::path();
}

std::vector<VitaThemeFiles> installed_vita_themes(const fs::path &vita_fs) {
    // ux0:theme (themes Vista installs, and official ones) and ux0:customtheme
    // (where custom themes go on a Vita, as people copy them over by hand).
    std::vector<fs::path> dirs;
    for (const char *place : { "ux0/theme", "ux0/customtheme" }) {
        std::error_code error;
        std::vector<fs::path> here;
        for (fs::directory_iterator it(vita_fs / place, error), end; !error && it != end; it.increment(error))
            if (it->is_directory(error) && !it->path().filename().string().starts_with("."))
                here.push_back(it->path());
        std::sort(here.begin(), here.end());
        dirs.insert(dirs.end(), here.begin(), here.end());
    }
    std::vector<VitaThemeFiles> themes;
    for (const fs::path &dir : dirs) {
        pugi::xml_document doc;
        if (!doc.load_file((dir / "theme.xml").string().c_str()))
            continue;
        const pugi::xml_node theme = doc.child("theme");
        const pugi::xml_node home = theme.child("HomeProperty");
        VitaThemeFiles files;
        files.dir = dir.string();
        files.title = theme.child("InfomationProperty").child("m_title").child("m_default").text().as_string();
        if (files.title.empty())
            files.title = dir.filename().string();
        // One picture for each page of the Vita's home screen, and the colour of the
        // words on it.
        for (const pugi::xml_node page : home.child("m_bgParam").children()) {
            const fs::path picture = vita_theme_file(dir, page.child("m_imageFilePath").text().as_string());
            if (!picture.empty()) {
                files.backgrounds.push_back(picture.string());
                files.text_colors.push_back(vita_theme_color(page.child("m_fontColor")));
            }
        }
        if (const fs::path music = vita_theme_file(dir, home.child("m_bgmFilePath").text().as_string()); !music.empty())
            files.music = music.string();
        if (const fs::path icon = vita_theme_file(dir, home.child("m_settings").child("m_iconFilePath").text().as_string()); !icon.empty())
            files.settings_icon = icon.string();
        const pugi::xml_node bar = theme.child("InfomationBarProperty");
        files.bar_color = vita_theme_color(bar.child("m_barColor"));
        files.indicator_color = vita_theme_color(bar.child("m_indicatorColor"));
        if (!files.backgrounds.empty() || !files.music.empty())
            themes.push_back(std::move(files));
        else
            LOG_WARN("Home screen: the theme in {} has no pictures or music Vista can use", dir.string());
    }
    return themes;
}

// A theme's value on the Vita theme row: "<its first picture>\n<its music>".
std::string vita_theme_value(const VitaThemeFiles &theme) {
    return (theme.backgrounds.empty() ? std::string() : theme.backgrounds.front()) + "\n" + theme.music;
}

bool safe_name(const std::string &value) {
    return !value.empty() && value != "." && value != ".."
        && std::all_of(value.begin(), value.end(), [](unsigned char c) { return std::isalnum(c) || c == '_' || c == '-' || c == '.'; });
}

// The Library's scan and deleting, on a thread of their own: one at a time.
// The shader compiler from the PIB Configuration Tool's release: downloaded,
// checked against its pinned SHA-256, unpacked from the tool's eboot.bin
// (checked again) and put in ur0:data. `phase` names each step, `progress`
// says how far the download is (0..1), and false stops it.
bool install_shader_compiler(const fs::path &vita_fs, const std::function<void(const char *)> &phase,
    const std::function<bool(float)> &progress, std::string &error) {
    namespace dl = switch_download;
    phase("Downloading from GitHub");
    LOG_INFO("Shader compiler: downloading {}", dl::SHADER_COMPILER_URL);
    std::vector<uint8_t> vpk, module;
    bool ok = dl::https_get(
        dl::SHADER_COMPILER_URL, vpk,
        [&](uint64_t done, uint64_t total) {
            return progress(std::min(1.f, static_cast<float>(done) / static_cast<float>(total ? total : dl::SHADER_COMPILER_VPK_SIZE)));
        },
        error, 8u * 1024 * 1024);
    if (ok) {
        LOG_INFO("Shader compiler: {} bytes downloaded", vpk.size());
        phase("Checking and unpacking");
        ok = dl::extract_shader_compiler(vpk, module, error);
    }
    const fs::path destination = vita_fs / "ur0/data/libshacccg.suprx";
    if (ok) {
        phase("Installing");
        std::error_code fs_error;
        fs::create_directories(destination.parent_path(), fs_error);
        const fs::path part = destination.string() + ".part";
        FILE *f = std::fopen(part.string().c_str(), "wb");
        ok = f && std::fwrite(module.data(), 1, module.size(), f) == module.size();
        if (f)
            ok = std::fclose(f) == 0 && ok;
        if (ok) {
            fs::remove(destination, fs_error); // the SD card's rename does not replace a file
            fs::rename(part, destination, fs_error);
            ok = !fs_error;
        }
        if (!ok) {
            fs::remove(part, fs_error);
            error = "It could not be written to the SD card.";
        }
    }
    if (ok)
        LOG_INFO("Shader compiler: installed {} ({} bytes)", destination.string(), module.size());
    else
        LOG_ERROR("Shader compiler: {}", error);
    return ok;
}

// The PS Vita system software from PlayStation's own servers (3.74: the
// pre-install image, the firmware and the system data with the fonts), as
// NaGaa95's Vita3K-nx fetches it, each file checked against its size and
// SHA-256, into the install folder (the installer installs every .PUP there).
struct FirmwareFile {
    const char *url, *name;
    uint64_t size;
    const char *sha256;
};
constexpr FirmwareFile FIRMWARE_FILES[] = {
    { "http://dus01.psp2.update.playstation.net/update/psp2/image/2022_0209/pre_efd1ef6c1cc2fe92e72e9e783e421237/PSP2UPDAT.PUP?dest=us",
        "PSP2UPDAT_preinst.PUP", 128798720, "339d1439eb329cfbd1a936f0a1563458e0555ef52975486b2844e24b6049e33e" },
    { "http://dus01.psv.update.playstation.net/update/psv/image/2022_0209/rel_f2c7b12fe85496ec88a0391b514d6e3b/PSVUPDAT.PUP",
        "PSVUPDAT.PUP", 133834240, "6ef6dc8da6db026f28647713e473486d770087a605c52a8d751bfca7478386cf" },
    { "http://dus01.psp2.update.playstation.net/update/psp2/image/2022_0209/sd_59dcf059d3328fb67be7e51f8aa33418/PSP2UPDAT.PUP?dest=us",
        "PSP2UPDAT_font.PUP", 56778752, "c3c03fc7363dd573d90e5157629bf11551f434b283cc898d9ffc71dd716b791c" },
};

bool download_firmware(const std::function<bool(float, const std::string &)> &progress, std::string &error) {
    uint64_t total = 0, before = 0;
    for (const FirmwareFile &file : FIRMWARE_FILES)
        total += file.size;
    std::error_code fs_error;
    fs::create_directories(VITA3K_SWITCH_SD_DIR "install", fs_error);
    for (size_t i = 0; i < std::size(FIRMWARE_FILES); i++) {
        const FirmwareFile &file = FIRMWARE_FILES[i];
        const std::string path = std::string(VITA3K_SWITCH_SD_DIR "install/") + file.name;
        const std::string label = fmt::format("Downloading the system software ({} of {})", i + 1, std::size(FIRMWARE_FILES));
        // Already here whole (an earlier try): kept.
        if (fs::file_size(path, fs_error) == file.size && !fs_error) {
            before += file.size;
            progress(static_cast<float>(before) / total, label);
            continue;
        }
        fs_error.clear();
        LOG_INFO("Setup: downloading {} from PlayStation", file.name);
        const bool ok = switch_download::https_download_file(
            file.url, path, file.size, file.sha256,
            [&](uint64_t done, uint64_t) {
                return progress(static_cast<float>(before + done) / total, label);
            },
            error);
        if (!ok) {
            LOG_ERROR("Setup: {}: {}", file.name, error);
            return false;
        }
        before += file.size;
    }
    LOG_INFO("Setup: the system software is in the install folder");
    return true;
}

// Names the player gave games: names.txt, a line of "<title id>=<name>" each.
static std::mutex s_names_mutex;
static std::map<std::string, std::string> &chosen_names() {
    static std::map<std::string, std::string> names = [] {
        std::map<std::string, std::string> read;
        std::ifstream in(renderer::list_to_read(VITA3K_SWITCH_SD_DIR "names.txt"));
        for (std::string line; std::getline(in, line);) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
                line.pop_back();
            if (const size_t equals = line.find('='); equals != std::string::npos && equals > 0 && equals + 1 < line.size())
                read[line.substr(0, equals)] = line.substr(equals + 1);
        }
        return read;
    }();
    return names;
}

// Empty: the game keeps its own.
static std::string chosen_name(const std::string &title_id) {
    const std::lock_guard<std::mutex> lock(s_names_mutex);
    const auto it = chosen_names().find(title_id);
    return it == chosen_names().end() ? std::string() : it->second;
}

static bool set_chosen_name(const std::string &title_id, const std::string &name) {
    const std::lock_guard<std::mutex> lock(s_names_mutex);
    std::map<std::string, std::string> names = chosen_names();
    if (name.empty())
        names.erase(title_id);
    else
        names[title_id] = name;
    std::string text;
    for (const auto &[id, given] : names)
        text += id + "=" + given + "\n";
    if (!renderer::replace_file(VITA3K_SWITCH_SD_DIR "names.txt", { { text.data(), text.size() } }))
        return false;
    chosen_names() = std::move(names);
    return true;
}

// A game's name as its param.sfo gives it (in that language), from the folder
// that holds its sce_sys.
static std::string param_sfo_name(const fs::path &app, int language, const std::string &fallback) {
    vfs::FileBuffer param;
    sfo::SfoAppInfo info;
    std::string name = fallback;
    if (fs_utils::read_data(app / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, language))
        name = !info.app_title.empty() ? info.app_title : !info.app_short_title.empty() ? info.app_short_title : fallback;
    std::replace(name.begin(), name.end(), '\n', ' ');
    return name;
}

class LibraryWorker {
public:
    LibraryWorker(EmuEnvState &emuenv, std::map<std::string, std::string> app_paths)
        : m_emuenv(emuenv)
        , m_app_paths(std::move(app_paths)) {
        m_thread = std::thread([this] { worker_loop(); });
    }

    ~LibraryWorker() {
        {
            const std::lock_guard<std::mutex> lock(m_work_mutex);
            m_stop.store(true, std::memory_order_release);
            m_abort_scan.store(true, std::memory_order_release);
        }
        m_work_cv.notify_all();
        if (m_thread.joinable())
            m_thread.join();
    }

    // Never blocks the UI thread: cancels any in-flight scan and queues a fresh one.
    void scan() {
        {
            const std::lock_guard<std::mutex> lock(m_work_mutex);
            m_abort_scan.store(true, std::memory_order_release);
            m_scan_pending = true;
        }
        m_work_cv.notify_one();
    }

    void abort_scan() {
        m_abort_scan.store(true, std::memory_order_release);
    }

    bool take(vfe::Library &out) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_published == m_taken)
            return false;
        m_taken = m_published;
        out = m_library;
        return true;
    }

    void cancel() { m_cancel = true; }

    bool start_job(vfe::Job job, const std::string &target) {
        m_job_done = false;
        m_job_ok = false;
        m_cancel = false;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_job_message.clear();
            m_progress = -1.f;
            m_progress_label.clear();
        }
        {
            const std::lock_guard<std::mutex> lock(m_work_mutex);
            m_abort_scan.store(true, std::memory_order_release);
            m_pending_job = job;
            m_pending_target = target;
            m_job_pending = true;
        }
        m_work_cv.notify_one();
        return true;
    }

    bool job_finished(bool &ok) {
        if (!m_job_done)
            return false;
        ok = m_job_ok;
        return true;
    }

    std::string job_message() {
        const std::lock_guard<std::mutex> lock(m_mutex);
        return m_job_message;
    }

    float job_progress(std::string &label) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        label = m_progress_label;
        return m_progress;
    }

    bool take_icon_choices(std::vector<vfe::IconChoice> &out) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_icon_choices.empty())
            return false;
        out = std::move(m_icon_choices);
        m_icon_choices.clear();
        return true;
    }

private:
    bool scan_cancelled() const {
        return m_stop.load(std::memory_order_acquire) || m_abort_scan.load(std::memory_order_acquire);
    }

    void worker_loop() {
        switch_use_background_storage();
        switch_clean_up_installs(m_emuenv);
        for (const auto &[title_id, path] : m_app_paths) // (chosen before RC14)
            if (const std::string icon = chosen_icon(title_id); !icon.empty())
                shrink_icon(icon);
        for (;;) {
            bool do_job = false;
            bool do_scan = false;
            vfe::Job job = vfe::Job::delete_game;
            std::string target;
            {
                std::unique_lock<std::mutex> lock(m_work_mutex);
                m_work_cv.wait(lock, [this] { return m_stop.load(std::memory_order_acquire) || m_job_pending || m_scan_pending; });
                if (m_stop.load(std::memory_order_acquire))
                    return;
                if (m_job_pending) {
                    do_job = true;
                    job = m_pending_job;
                    target = std::move(m_pending_target);
                    m_job_pending = false;
                } else if (m_scan_pending) {
                    do_scan = true;
                    m_scan_pending = false;
                    m_abort_scan.store(false, std::memory_order_release);
                }
            }
            if (do_job) {
                bool ok = false;
                try {
                    ok = run_job(job, target);
                } catch (const std::exception &error) {
                    LOG_ERROR("Library: {} failed: {}", target, error.what());
                }
                if (job == vfe::Job::delete_game && ok) {
                    m_app_paths.erase(target);
                    m_cached_sizes.erase(target);
                }
                m_job_ok = ok;
                m_job_done = true;
            } else if (do_scan) {
                run_scan();
                // Broken off for a job (and not to let a drive go): again after it.
                const std::lock_guard<std::mutex> lock(m_work_mutex);
                if (m_job_pending && m_abort_scan)
                    m_scan_pending = true;
            }
        }
    }

    void publish(const vfe::Library &library) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_library = library;
        m_published++;
    }

    // A work.bin or .rif names its content at 0x10.
    static std::string licence_content_id(const fs::path &path) {
        std::ifstream file(path, std::ios::binary);
        char head[0x40] = {};
        if (!file.read(head, sizeof(head)))
            return {};
        return std::string(head + 0x10, strnlen(head + 0x10, 0x30));
    }

    bool app_installed(const std::string &title_id) const {
        std::error_code error;
        return fs::is_regular_file(m_emuenv.vita_fs_path / "ux0/app" / title_id / "sce_sys/param.sfo", error);
    }

    std::string installed_icon(const std::string &title_id) const {
        const fs::path icon = m_emuenv.vita_fs_path / "ux0/app" / title_id / "sce_sys/icon0.png";
        std::error_code error;
        return fs::is_regular_file(icon, error) ? icon.string() : std::string();
    }

    void describe_package(const fs::path &path, const std::set<std::string> &licences, vfe::LibraryItem &item) {
        sfo::SfoAppInfo info;
        if (!peek_pkg_info(path, info, m_emuenv.cfg.sys_lang)) {
            item.note = "Not a package this can read";
            item.blocked = true;
            return;
        }
        if (!info.app_title.empty())
            item.title = info.app_title;
        item.title_id = info.app_title_id;
        item.kind = library_kind(info.app_category, false);
        item.version = info.app_version;
        item.icon = installed_icon(info.app_title_id);
        const bool base = app_installed(info.app_title_id);
        std::error_code error;
        const bool licence = licences.contains(info.app_content_id)
            || fs::exists(m_emuenv.vita_fs_path / "ux0/license" / info.app_title_id / (info.app_content_id + ".rif"), error);
        if (item.kind == "Update" && !base) {
            item.note = "Install the game first";
            item.blocked = true;
        } else if (!licence) {
            item.note = "No work.bin for it";
            item.blocked = true;
        } else if (item.kind == "Update") {
            item.note = "For the installed game";
        } else if (item.kind == "Game" && base) {
            item.note = "Installed already";
        }
    }

    void describe_archive(const fs::path &path, vfe::LibraryItem &item) {
        mz_zip_archive zip{};
        FILE *file = std::fopen(path.string().c_str(), "rb");
        if (!file)
            return;
        if (!mz_zip_reader_init_cfile(&zip, file, 0, 0)) {
            std::fclose(file);
            return;
        }
        // The shallowest param.sfo is the content's own.
        std::string prefix;
        int sfo_index = -1;
        int packages = 0;
        const mz_uint count = mz_zip_reader_get_num_files(&zip);
        for (mz_uint i = 0; i < count; i++) {
            mz_zip_archive_file_stat stat;
            if (!mz_zip_reader_file_stat(&zip, i, &stat))
                continue;
            const std::string name = stat.m_filename;
            const std::string lower = [&] {
                std::string l = name;
                std::transform(l.begin(), l.end(), l.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                return l;
            }();
            if (lower.ends_with(".pkg") || lower.ends_with(".vpk"))
                packages++;
            if (name.ends_with("sce_sys/param.sfo") && (sfo_index < 0 || name.size() < prefix.size() + 17)) {
                sfo_index = static_cast<int>(i);
                prefix = name.substr(0, name.size() - 17);
            }
        }
        if (sfo_index >= 0) {
            size_t size = 0;
            if (void *data = mz_zip_reader_extract_to_heap(&zip, sfo_index, &size, 0)) {
                const std::vector<uint8_t> buffer(static_cast<uint8_t *>(data), static_cast<uint8_t *>(data) + size);
                mz_free(data);
                sfo::SfoAppInfo info;
                if (sfo::get_param_info(info, buffer, m_emuenv.cfg.sys_lang)) {
                    if (!info.app_title.empty())
                        item.title = info.app_title;
                    item.title_id = info.app_title_id;
                    item.version = info.app_version;
                    item.kind = library_kind(info.app_category, path.extension() == ".vpk" || path.extension() == ".VPK");
                    if (item.kind == "Game" && app_installed(info.app_title_id))
                        item.note = "Installed already";
                }
            }
            // Its icon, kept in the cache for the screen to read.
            const int icon = mz_zip_reader_locate_file(&zip, (prefix + "sce_sys/icon0.png").c_str(), nullptr, 0);
            size_t icon_size = 0;
            void *data = icon >= 0 ? mz_zip_reader_extract_to_heap(&zip, icon, &icon_size, 0) : nullptr;
            if (data && icon_size > 0 && icon_size < 2 * 1024 * 1024) {
                const fs::path cache = fs::path(VITA3K_SWITCH_SD_DIR "cache/library");
                std::error_code error;
                fs::create_directories(cache, error);
                const fs::path out = cache / (path.stem().string() + ".png");
                if (FILE *png = std::fopen(out.string().c_str(), "wb")) {
                    std::fwrite(data, 1, icon_size, png);
                    std::fclose(png);
                    item.icon = out.string();
                }
            }
            if (data)
                mz_free(data);
        } else if (packages > 0) {
            item.note = packages == 1 ? "Holds a package" : "Holds " + std::to_string(packages) + " packages";
        }
        mz_zip_reader_end(&zip);
        std::fclose(file);
    }

    // Vita3K's compatibility list (the PC version's, from GitHub): read from
    // the card, and fetched again when GitHub has a newer one (asked at most
    // every 12 hours; nothing happens offline).
    static constexpr const char *COMPAT_VERSION_URL = "https://api.github.com/repos/Vita3K/compatibility/releases/latest";
    static constexpr const char *COMPAT_DB_URL = "https://github.com/Vita3K/compatibility/releases/download/compat_db/app_compat_db.xml.7z";

    // Vista's own list, from games tested on the Switch: a public file anyone
    // can read, edited on GitHub, over Vita3K's. Fetched once a start; the
    // card keeps the last copy for offline starts.
    static constexpr const char *VISTA_COMPAT_URL = "https://raw.githubusercontent.com/aks796/vista-compatibility/main/compatibility.json";

    struct SwitchCompat {
        int state = -1; // -1: no rating, only a note
        std::string note;
    };

    static int compat_state_from_name(std::string name) {
        // "Ingame −" (U+2212, as Vita3K writes it) or "Ingame -"; any case.
        for (size_t at; (at = name.find("\xe2\x88\x92")) != std::string::npos;)
            name.replace(at, 3, "-");
        std::string key;
        for (const unsigned char c : name)
            if (!std::isspace(c))
                key += static_cast<char>(std::tolower(c));
        static const char *const NAMES[] = { "nothing", "bootable", "intro", "menu", "ingame-", "ingame+", "playable" };
        for (int i = 0; i < 7; ++i)
            if (key == NAMES[i])
                return i;
        return -1;
    }

    // {"PCSE00120": {"state": "Playable", "note": "..."}, ...}; false when it
    // is not that.
    static bool parse_switch_compat(std::string text, std::map<std::string, SwitchCompat> &out) {
        if (text.starts_with("\xef\xbb\xbf"))
            text.erase(0, 3);
        std::replace(text.begin(), text.end(), '\t', ' '); // JSON has no tabs in strings; YAML wants none at all
        std::map<std::string, SwitchCompat> games;
        try {
            const YAML::Node root = YAML::Load(text);
            if (!root.IsMap())
                return false;
            for (const auto &entry : root) {
                const std::string id = entry.first.as<std::string>("");
                const YAML::Node &game = entry.second;
                if (id.empty() || id.size() > 16 || !game.IsMap())
                    continue;
                SwitchCompat info;
                if (game["state"])
                    info.state = compat_state_from_name(game["state"].as<std::string>(""));
                if (game["note"])
                    info.note = game["note"].as<std::string>("").substr(0, 200);
                if (info.state < 0 && info.note.empty()) {
                    LOG_WARN("Vista compatibility list: {} has no state Vista knows", id);
                    continue;
                }
                games[id] = std::move(info);
            }
        } catch (const std::exception &e) {
            LOG_WARN("Vista compatibility list: not read ({})", e.what());
            return false;
        }
        out = std::move(games);
        return true;
    }

    fs::path switch_compat_path() const {
        return fs::path(m_emuenv.cache_path.string()) / "vista_compat.json";
    }

    void read_switch_compat() {
        std::ifstream file(switch_compat_path(), std::ios::binary);
        if (!file)
            return;
        const std::string text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
        if (parse_switch_compat(text, m_switch_compat))
            LOG_INFO("Vista compatibility list: {} games (saved copy)", m_switch_compat.size());
    }

    // True when a different list came in.
    bool refresh_switch_compat() {
        if (m_switch_compat_fetched)
            return false;
        m_switch_compat_fetched = true;
        std::vector<uint8_t> body;
        std::string message;
        if (!switch_download::https_get(VISTA_COMPAT_URL, body, {}, message, 1u << 20)) {
            LOG_INFO("Vista compatibility list: not fetched ({})", message);
            return false;
        }
        const std::string text(body.begin(), body.end());
        std::map<std::string, SwitchCompat> games;
        if (!parse_switch_compat(text, games))
            return false;
        std::string saved;
        if (std::ifstream file(switch_compat_path(), std::ios::binary); file)
            saved.assign(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
        if (saved == text)
            return false;
        std::error_code error;
        fs::create_directories(switch_compat_path().parent_path(), error);
        if (std::ofstream file(switch_compat_path(), std::ios::binary | std::ios::trunc); file)
            file.write(text.data(), static_cast<std::streamsize>(text.size()));
        m_switch_compat = std::move(games);
        LOG_INFO("Vista compatibility list: updated, {} games", m_switch_compat.size());
        return true;
    }

    void fill_compat(vfe::Library &library) {
        library.compat.clear();
        library.compat_note.clear();
        library.compat_switch = false;
        for (const auto &[title_id, path] : m_app_paths) {
            const CompatibilityState state = compat::get_app_compat(m_compat, title_id);
            if (state != UNKNOWN)
                library.compat[title_id] = static_cast<int>(state);
            const auto own = m_switch_compat.find(title_id);
            if (own == m_switch_compat.end())
                continue;
            if (own->second.state >= 0) {
                library.compat[title_id] = own->second.state;
                library.compat_switch = true;
            }
            if (!own->second.note.empty())
                library.compat_note[title_id] = own->second.note;
        }
    }

    // True when a newer list came in.
    bool refresh_compat() {
        const fs::path cache(m_emuenv.cache_path.string());
        const fs::path stamp = cache / "compat_checked";
        std::error_code error;
        if (m_compat.compat_db_loaded && fs::exists(stamp, error)) {
            const auto age = fs::file_time_type::clock::now() - fs::last_write_time(stamp, error);
            if (!error && age < std::chrono::hours(12))
                return false;
        }
        fs::create_directories(cache, error);
        if (FILE *f = std::fopen(stamp.string().c_str(), "w"))
            std::fclose(f);
        std::vector<uint8_t> body;
        int status = 0;
        std::string message;
        if (!switch_download::https_request(COMPAT_VERSION_URL, { "Accept: application/vnd.github+json" }, true, body, status, {}, message,
                1u << 20)
            || status != 200) {
            LOG_INFO("Compatibility list: not checked ({})", message.empty() ? "HTTP " + std::to_string(status) : message);
            return false;
        }
        const auto info = compat::parse_ver_resp(m_compat, std::string(body.begin(), body.end()));
        if (!info || !info->needs_update)
            return false;
        std::vector<uint8_t> archive;
        if (m_stop || !switch_download::https_get(COMPAT_DB_URL, archive, {}, message, 32u << 20)) {
            LOG_WARN("Compatibility list: download failed ({})", message);
            return false;
        }
        const bool ok = compat::install_db(m_compat, cache, archive, info->latest_ver);
        LOG_INFO("Compatibility list: {} ({} games, {})", ok ? "updated" : "could not be installed", m_compat.app_compat_db.size(),
            info->latest_ver);
        return ok;
    }

    // How long each game was played and when last (Vita3K keeps it in
    // ux0/user/time.xml, per user, by the game's folder), and when it was
    // installed (its param.sfo's time).
    void read_play_times(vfe::Library &library) {
        std::map<std::string, std::string> by_path;
        for (const auto &[title_id, app_path] : m_app_paths)
            by_path[app_path] = title_id;
        pugi::xml_document doc;
        const fs::path times = m_emuenv.vita_fs_path / "ux0/user/time.xml";
        if (doc.load_file(times.c_str()))
            for (const auto &user : doc.child("time").children("user")) {
                if (std::string(user.attribute("id").as_string()) != m_emuenv.io.user_id)
                    continue;
                for (const auto &app : user.children("app")) {
                    const auto it = by_path.find(app.text().as_string());
                    if (it == by_path.end())
                        continue;
                    library.played[it->second] = app.attribute("time-used").as_llong();
                    library.last_played[it->second] = app.attribute("last-time-used").as_llong();
                }
            }
        for (const auto &[title_id, app_path] : m_app_paths) {
            struct stat st {};
            const fs::path sfo = m_emuenv.vita_fs_path / "ux0/app" / app_path / "sce_sys/param.sfo";
            if (stat(sfo.c_str(), &st) == 0)
                library.added[title_id] = static_cast<int64_t>(st.st_mtim.tv_sec);
        }
    }

    // HOME menu shortcuts are made again, each with the icon it was given, after the move from
    // sdmc:/switch/vita3k32 to sdmc:/switch/vista (vista_move.h: older ones read their files from there), and
    // when they still start the core of RC13 or older. The flag lists those already made, so that this goes on
    // where a game's start interrupted it.
    void remake_shortcuts() {
        const fs::path flag = VITA3K_SWITCH_SD_DIR ".remake_shortcuts";
        std::error_code error;
        // Shortcuts deleted in System Settings stay deleted: their files go.
        if (const int gone = switch_shortcut_forget_removed(); gone != 0)
            LOG_INFO("Shortcuts: {}", gone < 0 ? std::string("the HOME menu's list could not be read") : fmt::format("{} deleted from the HOME menu, their files removed", gone));
        fs::remove(VITA3K_SWITCH_SD_DIR ".shortcuts_repaired_r49", error); // r49-r50's one-time pass, gone
        if (switch_shortcut_has_old_core({}) && shortcuts_enabled(m_emuenv.cfg)) {
            std::ifstream in((m_emuenv.static_assets_path / "icon.jpg").string(), std::ios::binary);
            const std::vector<uint8_t> icon{ std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>() };
            std::string icon_error;
            const bool ok = !icon.empty() && switch_vista_icon_create(icon, icon_error);
            LOG_INFO("Shortcuts: Vista's icon made again for this version: {}", ok ? std::string("done") : icon_error);
        }
        if (!fs::exists(flag, error)) {
            if (std::none_of(m_app_paths.begin(), m_app_paths.end(), [](const auto &app) { return switch_shortcut_has_old_core(app.first); }))
                return;
            std::ofstream{ flag };
        }
        std::set<std::string> done;
        {
            std::ifstream in(flag);
            for (std::string line; std::getline(in, line);)
                if (!line.empty())
                    done.insert(line);
        }
        const fs::path ux0 = m_emuenv.vita_fs_path / "ux0";
        int made = 0, failed = 0;
        for (const auto &[title_id, app_path] : m_app_paths) {
            if (m_stop)
                return; // the flag stays, with those made so far
            if (done.contains(title_id) || !switch_shortcut_exists(title_id))
                continue;
            if (!shortcuts_enabled(m_emuenv.cfg)) {
                LOG_INFO("Shortcuts: {} not made again (HOME Menu shortcuts are off in Settings)", title_id);
                continue;
            }
            const fs::path app = ux0 / "app" / app_path;
            const std::string chosen = chosen_icon(title_id);
            std::string shortcut_error;
            const bool ok = switch_shortcut_create(title_id, game_name(app, title_id),
                chosen.empty() ? (app / "sce_sys/icon0.png").string() : chosen, shortcut_error);
            LOG_INFO("Shortcuts: {} made again: {}", title_id, ok ? std::string("done") : shortcut_error);
            (ok ? made : failed)++;
            std::ofstream(flag, std::ios::app) << title_id << '\n';
        }
        // With no games found (a Vita drive still in the old folder), it waits for a scan that finds them.
        if (!m_app_paths.empty())
            fs::remove(flag, error);
        LOG_INFO("Shortcuts: {} made again, {} could not be", made, failed);
    }

    void run_scan() {
        vfe::Library library;
        if (!m_compat_read) {
            m_compat_read = true;
            compat::load_from_disk(m_compat, fs::path(m_emuenv.cache_path.string()));
            read_switch_compat();
        }
        fill_compat(library);
        read_play_times(library);
        std::error_code error;
        const auto space = fs::space(m_emuenv.vita_fs_path, error);
        if (!error) {
            library.free_bytes = space.available;
            library.total_bytes = space.capacity;
        }

        // What waits in the install folder, its helper folders, and any
        // currently mounted user-added scan folders (SD, USB, SMB).
        // Custom scan folders recurse up to depth 2 (folder -> sub -> sub/sub)
        // with a per-folder cap so huge USB/SMB trees can never stall scanning.
        std::vector<fs::path> files;
        std::vector<fs::path> dumps;
        std::set<std::string> licences;
        std::set<std::string> seen_paths;
        const auto add_file_unique = [&](const fs::path &p) {
            if (seen_paths.insert(p.string()).second)
                files.push_back(p);
        };
        const auto add_dump_unique = [&](const fs::path &p) {
            if (seen_paths.insert(p.string()).second)
                dumps.push_back(p);
        };
        const auto is_welcome_park_licence = [](const std::string &content_id) {
            return content_id.size() >= 16 && content_id.substr(7, 9) == "NPXS10007";
        };
        const std::vector<std::string> scan_folders = switch_scan_folders();
        for (const std::string &dir : scan_folders) {
            if (scan_cancelled())
                return;
            const bool is_staging = switch_is_install_folder(dir);
            if (is_staging) {
                error.clear();
                for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
                    if (scan_cancelled())
                        return;
                    std::error_code entry_ec;
                    if (!it->is_regular_file(entry_ec) || entry_ec)
                        continue;
                    const fs::path &path = it->path();
                    std::string name = path.filename().string();
                    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    if (name.starts_with("._"))
                        continue;
                    if (name == "work.bin" || name.ends_with(".rif") || name.ends_with(".bin")) {
                        if (const std::string id = licence_content_id(path); !id.empty()) {
                            licences.insert(id);
                            if (is_welcome_park_licence(id))
                                add_file_unique(path);
                        }
                        continue;
                    }
                    if (name.ends_with(".pkg") || name.ends_with(".vpk") || name.ends_with(".zip") || name.ends_with(".7z")
                        || name.ends_with(".vci") || name.ends_with(".pup") || name == "libshacccg.suprx")
                        add_file_unique(path);
                }
                error.clear();
                for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
                    if (scan_cancelled())
                        return;
                    std::string name = it->path().filename().string();
                    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    std::error_code entry_ec, link_error;
                    if (!it->is_directory(entry_ec) || entry_ec || it->is_symlink(link_error) || is_skipped_scan_dir(name)
                        || switch_is_install_folder(it->path().string()))
                        continue;
                    bool packaged = false;
                    std::error_code inner_error;
                    for (fs::directory_iterator inner(it->path(), inner_error), inner_end; !inner_error && inner != inner_end; inner.increment(inner_error)) {
                        if (scan_cancelled())
                            return;
                        std::string leaf = inner->path().filename().string();
                        std::transform(leaf.begin(), leaf.end(), leaf.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (!inner->is_regular_file(entry_ec) || entry_ec || leaf.starts_with("._"))
                            continue;
                        if (leaf.ends_with(".vpk") || leaf.ends_with(".pkg")) {
                            add_file_unique(inner->path());
                            packaged = true;
                        } else if (leaf == "work.bin" || leaf.ends_with(".rif") || leaf.ends_with(".bin")) {
                            if (const std::string id = licence_content_id(inner->path()); !id.empty()) {
                                licences.insert(id);
                                if (is_welcome_park_licence(id))
                                    add_file_unique(inner->path());
                            }
                        }
                    }
                    if (!packaged && !dump_content(it->path(), 3, &m_stop, &m_abort_scan).empty())
                        add_dump_unique(it->path());
                }
                continue;
            }

            // Custom scan folder (SD, USB, or SMB): bounded BFS up to depth 2.
            constexpr unsigned MAX_CUSTOM_DEPTH = 2;
            constexpr size_t MAX_CUSTOM_DIRS = 256;
            constexpr size_t MAX_CUSTOM_ITEMS = 256;
            std::vector<std::pair<fs::path, unsigned>> queue;
            queue.push_back({ fs::path(dir), 0 });
            size_t visited_dirs = 0;
            size_t found_items = 0;
            for (size_t qi = 0; qi < queue.size() && visited_dirs < MAX_CUSTOM_DIRS && found_items < MAX_CUSTOM_ITEMS; ++qi) {
                if (scan_cancelled())
                    return;
                const fs::path cur = queue[qi].first;
                const unsigned depth = queue[qi].second;
                visited_dirs++;

                std::error_code sfo_ec;
                if (fs::is_regular_file(cur / "sce_sys/param.sfo", sfo_ec) && !sfo_ec) {
                    add_dump_unique(cur);
                    found_items++;
                    continue; // never recurse inside a game dump
                }

                std::error_code dir_ec;
                for (fs::directory_iterator it(cur, dir_ec), end; !dir_ec && it != end; it.increment(dir_ec)) {
                    if (scan_cancelled())
                        return;
                    if (found_items >= MAX_CUSTOM_ITEMS)
                        break; // the Library still lists what was found
                    const fs::path p = it->path();
                    std::string name = p.filename().string();
                    std::transform(name.begin(), name.end(), name.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                    std::error_code entry_ec, link_ec;
                    if (it->is_regular_file(entry_ec) && !entry_ec) {
                        if (name.starts_with("._"))
                            continue;
                        if (name == "work.bin" || name.ends_with(".rif") || name.ends_with(".bin")) {
                            if (const std::string id = licence_content_id(p); !id.empty()) {
                                licences.insert(id);
                                if (is_welcome_park_licence(id)) {
                                    add_file_unique(p);
                                    found_items++;
                                }
                            }
                        } else if (name.ends_with(".pkg") || name.ends_with(".vpk") || name.ends_with(".zip") || name.ends_with(".7z")
                            || name.ends_with(".vci") || name.ends_with(".pup") || name == "libshacccg.suprx") {
                            add_file_unique(p);
                            found_items++;
                        }
                    } else if (depth < MAX_CUSTOM_DEPTH && it->is_directory(entry_ec) && !entry_ec && !it->is_symlink(link_ec)
                        && !is_skipped_scan_dir(name) && !switch_is_install_folder(p.string())) {
                        std::error_code sub_sfo_ec;
                        if (fs::is_regular_file(p / "sce_sys/param.sfo", sub_sfo_ec) && !sub_sfo_ec) {
                            add_dump_unique(p);
                            found_items++;
                        } else if (queue.size() < MAX_CUSTOM_DIRS) {
                            queue.push_back({ p, depth + 1 });
                        }
                    }
                }
            }
        }
        error.clear();
        std::sort(files.begin(), files.end());
        for (const fs::path &path : files) {
            if (scan_cancelled())
                return;
            vfe::LibraryItem item;
            item.path = path.string();
            item.title = path.stem().string();
            item.size = fs::file_size(path, error);
            item.source = switch_storage::source_badge_for_path(item.path);
            item.can_delete = switch_is_install_folder(path.parent_path().string())
                || switch_is_install_folder(path.parent_path().parent_path().string());
            std::string extension = path.extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (extension == ".pkg") {
                item.kind = "Package";
                describe_package(path, licences, item);
            } else if (extension == ".pup") {
                item.kind = "Firmware";
                item.title = "PS Vita system software";
                item.note = path.filename().string();
            } else if (extension == ".suprx") {
                item.kind = "System";
                item.title = "Shader compiler";
                item.note = "For vitaGL homebrew";
            } else if (extension == ".bin" || extension == ".rif") {
                item.kind = "App";
                item.title = "Welcome Park";
                item.title_id = "NPXS10007";
                std::error_code wp_ec;
                const fs::path pd0_sfo = m_emuenv.vita_fs_path / "pd0/app/NPXS10007/sce_sys/param.sfo";
                const bool has_firmware = fs::is_regular_file(pd0_sfo, wp_ec) && !wp_ec;
                if (has_firmware) {
                    vfs::FileBuffer param;
                    sfo::SfoAppInfo info;
                    if (fs_utils::read_data(pd0_sfo, param) && sfo::get_param_info(info, param, m_emuenv.cfg.sys_lang)) {
                        if (!info.app_title.empty())
                            item.title = info.app_title;
                        item.version = info.app_version;
                    }
                }
                item.icon = installed_icon("NPXS10007");
                const std::string id = licence_content_id(path);
                const bool has_license = !id.empty()
                    && fs::is_regular_file(m_emuenv.vita_fs_path / "ux0/license/NPXS10007" / (id + ".rif"), wp_ec) && !wp_ec;
                if (app_installed("NPXS10007") && has_license)
                    item.note = "Installed already";
                else if (has_firmware)
                    item.note = "From PS Vita firmware (work.bin)";
                else
                    item.note = "Install PS Vita firmware to unlock";
            } else {
                item.kind = extension == ".vpk" ? "Homebrew" : "Archive";
                if (extension != ".7z")
                    describe_archive(path, item);
                // A custom theme's .zip (or .vpk): a theme, with its own name and picture.
                switch_themes::ZipTheme theme;
                if ((extension == ".zip" || extension == ".vpk") && item.title_id.empty()
                    && switch_themes::read_zip_theme(path.string(), theme, VITA3K_SWITCH_SD_DIR "cache/library/" + path.stem().string() + ".png")) {
                    item.kind = "Theme";
                    if (!theme.title.empty())
                        item.title = theme.title;
                    if (theme.icon)
                        item.icon = VITA3K_SWITCH_SD_DIR "cache/library/" + path.stem().string() + ".png";
                    // Installed already: the very same theme (its theme.xml as installed)
                    // is done with, as the installer marks what it has installed; an
                    // other version of it says so and can install over it.
                    std::string installed;
                    const fs::path xml = m_emuenv.vita_fs_path / "ux0/theme" / theme.id / "theme.xml";
                    if (FILE *file = std::fopen(xml.string().c_str(), "rb")) {
                        char buffer[4096];
                        for (size_t n; (n = std::fread(buffer, 1, sizeof(buffer), file)) > 0;)
                            installed.append(buffer, n);
                        std::fclose(file);
                        if (installed == theme.xml) {
                            if (switch_is_install_folder(path.parent_path().string())) {
                                std::error_code renamed;
                                fs::rename(path, path.string() + ".installed", renamed);
                                LOG_INFO("Library: the theme {} in {} is installed already (ux0/theme/{}){}", theme.title, path.string(), theme.id,
                                    renamed ? ", but it could not be marked: " + renamed.message() : "; marked .installed");
                                if (!renamed)
                                    continue;
                            }
                        }
                        item.note = "Installed already";
                    }
                }
                if (extension == ".vpk") {
                    const auto data = switch_port_data_folders(path.string());
                    if (!data.empty())
                        item.note = "With its game data (" + data.front() + ")";
                }
            }
            library.pending.push_back(std::move(item));
        }
        std::sort(dumps.begin(), dumps.end());
        for (const fs::path &folder : dumps) {
            if (scan_cancelled())
                return;
            const fs::path content = dump_content(folder, 3, &m_stop, &m_abort_scan);
            if (content.empty())
                continue;
            vfe::LibraryItem item;
            item.path = folder.string();
            item.title = folder.filename().string();
            item.kind = "Game";
            item.folder = true;
            item.source = switch_storage::source_badge_for_path(item.path);
            item.can_delete = switch_is_install_folder(folder.parent_path().string()) && !switch_is_install_folder(item.path);
            vfs::FileBuffer param;
            sfo::SfoAppInfo info;
            if (fs_utils::read_data(content / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, m_emuenv.cfg.sys_lang)) {
                if (!info.app_title.empty())
                    item.title = info.app_title;
                item.title_id = info.app_title_id;
                item.version = info.app_version;
                item.kind = library_kind(info.app_category, false);
            }
            std::error_code found;
            if (fs::is_regular_file(content / "sce_sys/icon0.png", found))
                item.icon = (content / "sce_sys/icon0.png").string();
            // NoNpDrm's dump is still encrypted: it decrypts with its own licence.
            const bool encrypted = fs::exists(content / "sce_pfs", found);
            if (item.kind == "Game" && encrypted && !fs::is_regular_file(content / "sce_sys/package/work.bin", found)) {
                item.note = "No work.bin for it";
                item.blocked = true;
            } else if (item.kind == "Game" && app_installed(item.title_id)) {
                item.note = "Installed already";
            }
            // Skip recursive folder_size on SMB dumps to avoid thousands of network round-trips.
            item.size = switch_storage::is_smb_path(folder.string()) ? 0 : folder_size(folder, m_abort_scan);
            library.pending.push_back(std::move(item));
        }
        // Sony's shader compiler, when it is not there and no copy waits here:
        // it comes from the PIB Configuration Tool's release on GitHub.
        error.clear();
        const bool compiler_waits = std::any_of(library.pending.begin(), library.pending.end(),
            [](const vfe::LibraryItem &i) { return i.kind == "System"; });
        if (!compiler_waits && !compiler_installed(m_emuenv.vita_fs_path)) {
            vfe::LibraryItem item;
            item.path = SWITCH32_DOWNLOAD_SHADER_COMPILER;
            item.kind = "System";
            item.title = "Shader compiler";
            item.size = switch_download::SHADER_COMPILER_VPK_SIZE;
            item.note = "Needed by vitaGL homebrew. Downloads from the PIB Configuration Tool on GitHub";
            item.download = true;
            library.pending.push_back(std::move(item));
        }
        error.clear();
        if (m_cached_sizes_known) {
            library.sizes = m_cached_sizes;
            library.sizes_known = true;
        }
        publish(library);

        // Then how much each installed game takes (computed once and reused across
        // storage rescans while installed apps stay the same).
        if (!m_cached_sizes_known) {
            for (const auto &[title_id, app_path] : m_app_paths) {
                if (scan_cancelled())
                    return;
                library.sizes[title_id] = folder_size(m_emuenv.vita_fs_path / "ux0/app" / app_path, m_abort_scan)
                    + folder_size(m_emuenv.vita_fs_path / "ux0/addcont" / title_id, m_abort_scan);
            }
            if (scan_cancelled())
                return;
            m_cached_sizes = library.sizes;
            m_cached_sizes_known = true;
            library.sizes_known = true;
            publish(library);
        }

        // Run network compatibility refresh and shortcut maintenance once per home
        // screen session, not on every USB/SMB/scan-folder update.
        if (!m_startup_tasks_done) {
            const bool pc_list = !scan_cancelled() && refresh_compat();
            const bool own_list = !scan_cancelled() && refresh_switch_compat();
            if (pc_list || own_list) {
                fill_compat(library);
                publish(library);
            }
            if (!scan_cancelled()) {
                remake_shortcuts();
                m_startup_tasks_done = true; // a scan cut short leaves them to the next one
            }
        }
    }

    // The whole tree is listed first and then deleted (files, then folders from the
    // deepest): fs::remove_all deletes while it reads each folder, and the SD card's
    // folder listing, read in batches, can fail under it once a folder holds more
    // than one batch (a game's save folder that grew). A read-only file is made
    // writable and tried again. What still cannot go is logged by path and code.
    static bool remove_tree(const fs::path &path) {
        std::error_code error;
        if (!fs::exists(path, error))
            return true;
        if (!fs::is_directory(path, error)) {
            fs::remove(path, error);
            if (error)
                LOG_ERROR("Library: could not delete {}: {} ({})", path.string(), error.message(), error.value());
            return !error;
        }
        std::vector<fs::path> files, folders;
        for (fs::recursive_directory_iterator it(path, fs::directory_options::skip_permission_denied, error), end; !error && it != end; it.increment(error)) {
            std::error_code kind;
            (it->is_directory(kind) && !it->is_symlink(kind) ? folders : files).push_back(it->path());
        }
        if (error) {
            LOG_ERROR("Library: could not list {}: {} ({})", path.string(), error.message(), error.value());
            error.clear();
        }
        // Deepest first, so each folder is empty when its turn comes.
        std::sort(folders.begin(), folders.end(), [](const fs::path &a, const fs::path &b) {
            return std::distance(a.begin(), a.end()) > std::distance(b.begin(), b.end());
        });
        folders.push_back(path);
        int failed = 0;
        const auto remove_one = [&](const fs::path &p) {
            std::error_code e;
            if (fs::remove(p, e) || !e)
                return;
            std::error_code ignored;
            fs::permissions(p, fs::perms::owner_write, fs::perm_options::add, ignored);
            e.clear();
            if (fs::remove(p, e) || !e)
                return;
            if (++failed <= 8)
                LOG_ERROR("Library: could not delete {}: {} ({})", p.string(), e.message(), e.value());
        };
        for (const fs::path &f : files)
            remove_one(f);
        for (const fs::path &f : folders)
            remove_one(f);
        const bool gone = !fs::exists(path, error);
        if (gone)
            LOG_INFO("Library: deleted {} ({} files, {} folders)", path.string(), files.size(), folders.size());
        else
            LOG_ERROR("Library: {} is still there ({} of {} entries could not be deleted)", path.string(), failed, files.size() + folders.size());
        return gone;
    }

    bool run_job(vfe::Job job, const std::string &target) {
        const fs::path ux0 = m_emuenv.vita_fs_path / "ux0";
        if (job == vfe::Job::download_firmware) {
            std::string error;
            const bool ok = download_firmware(
                [this](float done, const std::string &label) { report(done, label); return !m_stop && !m_cancel; }, error);
            if (!ok)
                fail(error);
            return ok;
        }
        if (job == vfe::Job::download_compiler) {
            std::string error, phase;
            const bool ok = install_shader_compiler(
                m_emuenv.vita_fs_path, [&](const char *name) { phase = name; report(-1.f, phase); },
                [&](float done) { report(done, phase); return !m_stop && !m_cancel; }, error);
            if (!ok)
                fail(error);
            return ok;
        }
        if (job == vfe::Job::delete_theme) {
            // An installed Vita theme, by its value on the Vita theme row: its whole folder.
            for (const VitaThemeFiles &theme : installed_vita_themes(m_emuenv.vita_fs_path))
                if (vita_theme_value(theme) == target) {
                    LOG_INFO("Library: deleting the theme {} ({})", theme.title, theme.dir);
                    return remove_tree(theme.dir);
                }
            LOG_ERROR("Library: no installed theme is {}", target);
            return false;
        }
        if (job == vfe::Job::delete_file) {
            // Only a file of the install folder, or of a folder in it.
            const fs::path path(target);
            // (install/ and its helper folders count as one: Games, Homebrew, Themes, System software.)
            const std::string folder = path.parent_path().filename().string();
            const bool in_install = switch_is_install_folder(path.parent_path().string())
                || (switch_is_install_folder(path.parent_path().parent_path().string()) && !folder.empty() && !folder.starts_with(".")
                    && !folder.ends_with(".installed"));
            std::error_code error;
            // A game dumped as its folder, waiting in install/: the folder, with everything in it
            // (never a helper folder itself).
            const std::string leaf = path.filename().string();
            if (switch_is_install_folder(path.parent_path().string()) && !switch_is_install_folder(path.string()) && !leaf.empty()
                && !leaf.starts_with(".") && !leaf.ends_with(".installed")
                && !fs::is_symlink(path, error) && fs::is_directory(path, error) && !dump_content(path).empty()) {
                return remove_tree(path); // logs what it deleted, or each path it could not
            }
            if (!in_install || !fs::is_regular_file(path, error)) {
                LOG_ERROR("Library: will not delete {}", target);
                return false;
            }
            const bool ok = fs::remove(path, error);
            LOG_INFO("Library: deleted {} ({})", target, ok ? "done" : error.message());
            return ok;
        }
        if (job == vfe::Job::set_icon) {
            // "<title id>\n<url>": the picture for the game's bubble and shortcut.
            const size_t split = target.find('\n');
            const std::string id = target.substr(0, split), url = split == std::string::npos ? std::string() : target.substr(split + 1);
            const auto app_it = m_app_paths.find(id);
            if (!safe_name(id) || app_it == m_app_paths.end())
                return false;
            std::error_code error;
            fs::create_directories(SWITCH32_ICONS_DIR, error);
            const std::string path = SWITCH32_ICONS_DIR + id + ".png";
            bool ok = true;
            if (url.empty())
                fs::remove(path, error);
            else if (!griddb_download(url, path)) {
                fail("The icon could not be downloaded.");
                return false;
            }
            if (shortcuts_enabled(m_emuenv.cfg) && switch_shortcut_exists(id)) {
                const fs::path app = ux0 / "app" / app_it->second;
                std::string shortcut_error;
                ok = switch_shortcut_create(id, game_name(app, id), url.empty() ? (app / "sce_sys/icon0.png").string() : path, shortcut_error);
                if (!ok)
                    fail("The HOME Menu shortcut kept its old icon: " + shortcut_error);
            }
            if (!url.empty())
                shrink_icon(path);
            LOG_INFO("Icons: {} uses {}", id, url.empty() ? std::string("its own icon") : url);
            return true;
        }
        if (job == vfe::Job::rename_game) {
            // "<title id>\n<name>"; its HOME Menu shortcut is made again with it.
            const size_t split = target.find('\n');
            const std::string id = target.substr(0, split), name = split == std::string::npos ? std::string() : target.substr(split + 1);
            const auto app_it = m_app_paths.find(id);
            if (!safe_name(id) || app_it == m_app_paths.end() || !set_chosen_name(id, name)) {
                LOG_ERROR("Names: {}'s could not be saved", id);
                fail("The name could not be saved.");
                return false;
            }
            LOG_INFO("Names: {} is {}", id, name.empty() ? std::string("called by its own again") : "\"" + name + "\"");
            if (shortcuts_enabled(m_emuenv.cfg) && switch_shortcut_exists(id)) {
                const fs::path app = ux0 / "app" / app_it->second;
                const std::string chosen = chosen_icon(id);
                std::string shortcut_error;
                if (!switch_shortcut_create(id, game_name(app, id), chosen.empty() ? (app / "sce_sys/icon0.png").string() : chosen, shortcut_error))
                    fail("The HOME Menu shortcut kept its old name: " + shortcut_error);
            }
            return true;
        }
        const auto it = m_app_paths.find(target);
        if (!safe_name(target) || it == m_app_paths.end() || !safe_name(it->second)) {
            LOG_ERROR("Library: no installed game {}", target);
            return false;
        }
        const fs::path app = ux0 / "app" / it->second;
        if (job == vfe::Job::find_icons)
            return find_icons(target, game_name(app, target));
        if (job == vfe::Job::add_shortcut) {
            if (!shortcuts_enabled(m_emuenv.cfg)) {
                LOG_WARN("Library: no shortcut for {}: HOME Menu shortcuts are off in Settings", target);
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_job_message = "HOME Menu shortcuts are off. Settings \u203A System turns them on (they need sigpatches).";
                return false;
            }
            // Its name as the HOME menu shows it: the player's, else its param.sfo's.
            const std::string name = game_name(app, target);
            std::string error;
            const std::string chosen = chosen_icon(target);
            const bool ok = switch_shortcut_create(target, name, chosen.empty() ? (app / "sce_sys/icon0.png").string() : chosen, error);
            LOG_INFO("Library: shortcut for {} ({}): {}", target, name, ok ? "on the HOME menu" : error);
            if (!ok) {
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_job_message = error;
            }
            return ok;
        }
        if (job == vfe::Job::delete_saves) {
            // The game names its save folder in its param.sfo.
            std::string savedata = target;
            vfs::FileBuffer param;
            sfo::SfoAppInfo info;
            if (fs_utils::read_data(app / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, m_emuenv.cfg.sys_lang)
                && safe_name(info.app_savedata))
                savedata = info.app_savedata;
            bool ok = true;
            std::error_code error;
            for (fs::directory_iterator user(ux0 / "user", error), end; !error && user != end; user.increment(error))
                ok &= remove_tree(user->path() / "savedata" / savedata);
            return ok;
        }
        bool ok = remove_tree(app);
        ok &= remove_tree(ux0 / "patch" / target);
        ok &= remove_tree(ux0 / "addcont" / target);
        // Its caches, icon, name and settings. The license stays: with it, a new install needs no work.bin.
        for (const fs::path &left : { m_emuenv.cache_path / "shaders" / target, m_emuenv.cache_path / "shaders-deko3d" / target,
                 fs::path(VITA3K_SWITCH_SD_DIR "cache/icons") / target, fs::path(SWITCH32_ICONS_DIR + target + ".png"),
                 m_emuenv.config_path / "config" / ("config_" + it->second + ".xml") })
            remove_tree(left);
        if (!chosen_name(target).empty())
            set_chosen_name(target, {});
        // Its HOME menu shortcut would start nothing now.
        if (switch_shortcut_exists(target) && !switch_shortcut_remove(target))
            LOG_WARN("Library: {}'s HOME menu shortcut could not be removed", target);
        return ok;
    }

    EmuEnvState &m_emuenv;
    std::map<std::string, std::string> m_app_paths;
    std::thread m_thread;
    std::mutex m_work_mutex;
    std::condition_variable m_work_cv;
    bool m_scan_pending = false;
    bool m_job_pending = false;
    vfe::Job m_pending_job = vfe::Job::delete_game;
    std::string m_pending_target;
    std::atomic<bool> m_stop{ false }, m_cancel{ false };
    std::atomic<bool> m_abort_scan{ false };
    std::mutex m_mutex;
    vfe::Library m_library;
    int m_published = 0, m_taken = 0;
    std::atomic<bool> m_job_done{ true }, m_job_ok{ false };
    std::string m_job_message; // why the last job failed (m_mutex)
    std::vector<vfe::IconChoice> m_icon_choices; // the last find_icons (m_mutex)
    CompatState m_compat; // this thread's own copy of the compatibility list
    std::map<std::string, SwitchCompat> m_switch_compat; // Vista's own list (over m_compat)
    bool m_switch_compat_fetched = false; // asked GitHub for it this start
    bool m_compat_read = false;
    bool m_startup_tasks_done = false;
    std::map<std::string, uint64_t> m_cached_sizes;
    bool m_cached_sizes_known = false;
    float m_progress = -1.f; // a download's share done (m_mutex)
    std::string m_progress_label;

    void report(float done, const std::string &label) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_progress = done;
        m_progress_label = label;
    }

    void fail(const std::string &message) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_job_message = message;
    }

    std::string game_name(const fs::path &app, const std::string &title_id) {
        const std::string chosen = chosen_name(title_id);
        return chosen.empty() ? param_sfo_name(app, m_emuenv.cfg.sys_lang, title_id) : chosen;
    }

    // SteamGridDB: the game by its name, then its square artwork and icons,
    // their thumbnails fetched four at a time.
    bool find_icons(const std::string &title_id, const std::string &name) {
        const std::string key = m_emuenv.cfg.switch_steamgriddb_key;
        std::vector<GridDbGame> games;
        int rc = griddb_search(key, name, games);
        std::vector<GridDbArtwork> art;
        if (rc == GRIDDB_OK)
            rc = griddb_icon_choices(key, games.front().id, art);
        if (rc != GRIDDB_OK) {
            fail(rc == GRIDDB_NO_KEY   ? "SteamGridDB did not accept the API key (Settings > Network)."
                    : rc == GRIDDB_NO_NET ? "SteamGridDB could not be reached. Is the console online?"
                    : rc == GRIDDB_NOT_FOUND ? "SteamGridDB has no square icons for it."
                                             : "SteamGridDB's answer was not understood.");
            return false;
        }
        LOG_INFO("Icons: {} is \"{}\" ({}) on SteamGridDB, {} pictures", title_id, games.front().name, games.front().id, art.size());
        art.resize(std::min<size_t>(art.size(), 14));
        const fs::path dir = fs::path(VITA3K_SWITCH_SD_DIR "cache/icons") / title_id;
        std::error_code error;
        fs::create_directories(dir, error);
        std::vector<vfe::IconChoice> choices(art.size());
        std::atomic<size_t> next{ 0 };
        const auto work = [&] {
            for (size_t i; (i = next.fetch_add(1)) < art.size() && !m_stop;) {
                const std::string path = (dir / (std::to_string(i) + ".img")).string();
                if (!griddb_download(art[i].thumbnail, path))
                    continue;
                const vfe::Image image = vfe::load_image(path);
                if (!image)
                    continue;
                choices[i].width = image.width;
                choices[i].height = image.height;
                choices[i].rgba = image.rgba;
                choices[i].url = art[i].url;
            }
        };
        std::vector<std::thread> threads;
        for (int t = 0; t < 4; t++)
            threads.emplace_back(work);
        for (std::thread &t : threads)
            t.join();
        std::erase_if(choices, [](const vfe::IconChoice &c) { return c.url.empty(); });
        if (choices.empty()) {
            fail("SteamGridDB's pictures could not be downloaded.");
            return false;
        }
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_icon_choices = std::move(choices);
        return true;
    }
};

// The menus' sounds (the home screen's and the in-game menu's) go out through
// audout, beside the games' audren, a few short buffers ahead.
class UiAudioOut {
public:
    ~UiAudioOut() { stop(); }

    bool running() const { return m_running; }

    void start(vfe::Mixer &mixer) {
        if (m_running)
            return;
        Result rc = audoutInitialize();
        if (R_SUCCEEDED(rc)) {
            rc = audoutStartAudioOut();
            if (R_FAILED(rc))
                audoutExit();
        }
        if (R_FAILED(rc)) {
            LOG_WARN("Menu sounds: no audout (0x{:X})", rc);
            return;
        }
        LOG_INFO("Menu sounds: audout at {} Hz", audoutGetSampleRate());
        m_mixer = &mixer;
        m_stop = false;
        m_running = true;
        m_thread = std::thread([this] { loop(); });
    }

    void stop() {
        if (!m_running)
            return;
        // The sound fades out rather than stopping mid-wave.
        m_mixer->fade_out();
        svcSleepThread(70'000'000);
        m_stop = true;
        m_thread.join();
        audoutExit();
        m_running = false;
        m_mixer = nullptr;
    }

private:
    void loop() {
        constexpr int FRAMES = 768; // 16 ms at 48 kHz
        constexpr size_t BYTES = 0x1000; // one page each, as audout wants
        constexpr int BUFFERS = 3;
        static_assert(FRAMES * 4 <= BYTES);
        void *memory = memalign(0x1000, BYTES * BUFFERS);
        if (!memory)
            return;
        std::memset(memory, 0, BYTES * BUFFERS);
        AudioOutBuffer buffers[BUFFERS] = {};
        for (int i = 0; i < BUFFERS; i++) {
            buffers[i].buffer = static_cast<uint8_t *>(memory) + i * BYTES;
            buffers[i].buffer_size = BYTES;
            buffers[i].data_size = FRAMES * 4;
            m_mixer->render(static_cast<int16_t *>(buffers[i].buffer), FRAMES);
            audoutAppendAudioOutBuffer(&buffers[i]);
        }
        while (!m_stop) {
            AudioOutBuffer *released = nullptr;
            u32 count = 0;
            if (R_FAILED(audoutWaitPlayFinish(&released, &count, 50'000'000ULL)))
                continue;
            while (count > 0 && released) {
                m_mixer->render(static_cast<int16_t *>(released->buffer), FRAMES);
                audoutAppendAudioOutBuffer(released);
                released = nullptr;
                if (R_FAILED(audoutGetReleasedAudioOutBuffer(&released, &count)))
                    break;
            }
        }
        // audoutStopAudioOut lets go of the buffers before they are freed.
        audoutStopAudioOut();
        std::free(memory);
    }

    vfe::Mixer *m_mixer = nullptr;
    std::thread m_thread;
    std::atomic<bool> m_stop{ false };
    bool m_running = false;
};

// Input, clock, battery and settings for the home screen; it draws on `frame`'s EGL context.
// Settings files go to the card on a thread of their own (a card write can
// take seconds), one after another.
class BackgroundWriter {
public:
    ~BackgroundWriter() { wait(); }
    void run(std::function<void()> work) {
        wait();
        m_thread = std::thread(std::move(work));
    }
    void wait() {
        if (m_thread.joinable())
            m_thread.join();
    }

private:
    std::thread m_thread;
};

// Async File Explorer & SMB worker for the Switch32 home screen:
// - enumerates SD, USB, and SMB directories without stalling the 60 fps UI
// - auto-mounts configured SMB shares in the background at startup
// - runs cancellable SMB connect / test-and-save operations
class ExplorerWorker {
public:
    explicit ExplorerWorker(int sys_lang)
        : m_sys_lang(sys_lang) {
        switch_storage::set_usb_change_callback(on_usb_change, this);
        m_browse_thread = std::thread([this] { browse_loop(); });
        m_smb_thread = std::thread([this] { smb_loop(); });
    }

    ~ExplorerWorker() {
        switch_storage::set_usb_change_callback(nullptr);
        {
            std::lock_guard lock(m_browse_mutex);
            m_stop = true;
        }
        m_browse_cv.notify_all();
        {
            std::lock_guard lock(m_smb_mutex);
            m_smb_stop = true;
            m_smb_cancel.store(true, std::memory_order_release);
        }
        m_smb_cv.notify_all();
        if (m_browse_thread.joinable())
            m_browse_thread.join();
        if (m_smb_thread.joinable())
            m_smb_thread.join();
    }

    bool consume_rescan() {
        return m_rescan_needed.exchange(false, std::memory_order_acq_rel);
    }

    uint64_t generation() const {
        return m_gen.load(std::memory_order_acquire) + switch_storage::usb_generation();
    }

    vfe::ExplorerState state() const {
        vfe::ExplorerState out;
        out.generation = generation();
        for (const switch_storage::UsbVolume &v : switch_storage::list_usb_volumes()) {
            out.usb.push_back({ v.id, v.label, v.fs_name, v.path, v.capacity });
        }
        const switch_storage::Config cfg = switch_storage::get_config();
        for (const switch_storage::SmbShare &s : cfg.smb_shares) {
            std::string err;
            const switch_storage::SmbState st = switch_storage::smb_state(s.id, &err);
            out.smb.push_back({
                s.id,
                s.name,
                s.server,
                s.share,
                s.path,
                s.user,
                s.password,
                s.domain,
                s.auto_mount,
                static_cast<int>(st),
                err,
                switch_storage::smb_root_path(s.id),
                switch_storage::smb_browse_path(s),
            });
        }
        // Built-in default scan folder first, followed by custom user folders.
        out.scan_folders.push_back({ 0, "SD Card \u203A switch \u203A vista \u203A install", VITA3K_SWITCH_SD_DIR "install", true });
        for (const switch_storage::ScanFolder &sf : cfg.scan_folders) {
            out.scan_folders.push_back({
                sf.source == switch_storage::ScanSource::Usb ? 1 : sf.source == switch_storage::ScanSource::Smb ? 2 : 0,
                sf.label.empty() ? sf.rel_path : sf.label,
                switch_storage::resolve_scan_folder(sf),
                false,
            });
        }
        return out;
    }

    void browse(const std::string &path) {
        {
            std::lock_guard lock(m_browse_mutex);
            m_browse_gen.fetch_add(1, std::memory_order_release);
            m_browse_req = path;
            m_browse_pending = true;
            m_listing_ready = false;
        }
        m_browse_cv.notify_one();
    }

    void cancel_browse() {
        m_browse_gen.fetch_add(1, std::memory_order_release);
    }

    bool take_listing(vfe::ExplorerListing &out) {
        std::lock_guard lock(m_browse_mutex);
        if (!m_listing_ready)
            return false;
        out = std::move(m_listing);
        m_listing_ready = false;
        return true;
    }

    bool toggle_scan(const std::string &path) {
        if (switch_is_install_folder(path))
            return false;
        const bool ok = switch_storage::is_custom_scan_folder(path)
            ? switch_storage::remove_scan_folder(path)
            : switch_storage::add_scan_folder(path);
        if (ok) {
            m_gen.fetch_add(1, std::memory_order_release);
            m_rescan_needed.store(true, std::memory_order_release);
        }
        return ok;
    }

    bool remove_scan(size_t custom_index) {
        if (!switch_storage::remove_scan_folder_index(custom_index))
            return false;
        m_gen.fetch_add(1, std::memory_order_release);
        m_rescan_needed.store(true, std::memory_order_release);
        return true;
    }

    bool eject_usb(const std::string &volume_id, std::string &error) {
        const bool ok = switch_storage::eject_usb(volume_id, &error);
        if (ok)
            m_gen.fetch_add(1, std::memory_order_release);
        // The Library's scan was stopped for this, so it starts again either way.
        m_rescan_needed.store(true, std::memory_order_release);
        return ok;
    }

    void connect_smb(const std::string &id) {
        {
            std::lock_guard lock(m_smb_mutex);
            m_smb_cancel.store(false, std::memory_order_release);
            m_smb_tasks.push_back({ SmbTask::Connect, id, {} });
        }
        m_smb_cv.notify_one();
    }

    bool disconnect_smb(const std::string &id, std::string &error) {
        const bool ok = switch_storage::unmount_smb(id, &error);
        if (ok) {
            m_gen.fetch_add(1, std::memory_order_release);
            m_rescan_needed.store(true, std::memory_order_release);
        }
        return ok;
    }

    void save_and_test_smb(const vfe::ExplorerSmb &draft) {
        {
            std::lock_guard lock(m_smb_mutex);
            m_smb_cancel.store(false, std::memory_order_release);
            m_test_done = false;
            m_test_ok = false;
            m_test_msg.clear();
            m_test_saved_id.clear();
            m_smb_tasks.push_back({ SmbTask::TestAndSave, {}, draft });
        }
        m_smb_cv.notify_one();
    }

    bool take_test_result(bool &ok, std::string &msg, std::string &saved_id) {
        std::lock_guard lock(m_smb_mutex);
        if (!m_test_done)
            return false;
        ok = m_test_ok;
        msg = m_test_msg;
        saved_id = m_test_saved_id;
        m_test_done = false;
        return true;
    }

    void cancel_smb() {
        m_smb_cancel.store(true, std::memory_order_release);
    }

    bool delete_smb(const std::string &id) {
        std::string ignored;
        switch_storage::unmount_smb(id, &ignored);
        switch_storage::Config cfg = switch_storage::get_config();
        const size_t before = cfg.smb_shares.size();
        cfg.smb_shares.erase(
            std::remove_if(cfg.smb_shares.begin(), cfg.smb_shares.end(),
                [&](const switch_storage::SmbShare &s) { return s.id == id; }),
            cfg.smb_shares.end());
        cfg.scan_folders.erase(
            std::remove_if(cfg.scan_folders.begin(), cfg.scan_folders.end(),
                [&](const switch_storage::ScanFolder &sf) {
                    return sf.source == switch_storage::ScanSource::Smb && sf.target_id == id;
                }),
            cfg.scan_folders.end());
        if (cfg.smb_shares.size() == before)
            return false;
        const bool ok = switch_storage::save_config(cfg);
        m_gen.fetch_add(1, std::memory_order_release);
        m_rescan_needed.store(true, std::memory_order_release);
        return ok;
    }

private:
    struct SmbTask {
        enum Kind { Connect, TestAndSave } kind = Connect;
        std::string id;
        vfe::ExplorerSmb draft;
    };

    static void on_usb_change(void *user_data) {
        auto *self = static_cast<ExplorerWorker *>(user_data);
        self->m_gen.fetch_add(1, std::memory_order_release);
        self->m_rescan_needed.store(true, std::memory_order_release);
    }

    static std::string to_lower(std::string s) {
        std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    }

    static fs::path quick_dump_content(const fs::path &folder, const std::string &lower_name,
        const std::atomic<uint64_t> &gen_atom, uint64_t gen, const bool &stop) {
        if (is_skipped_scan_dir(lower_name) || lower_name == "cache" || lower_name == "shaders")
            return {};
        std::error_code ec;
        if (fs::is_regular_file(folder / "sce_sys/param.sfo", ec) && !ec)
            return folder;
        ec.clear();
        const fs::path app_dir = folder / "app";
        if (fs::is_directory(app_dir, ec) && !ec) {
            int checked = 0;
            for (fs::directory_iterator it(app_dir, ec), end; !ec && it != end && checked < 8; it.increment(ec), ++checked) {
                if (stop || gen_atom.load(std::memory_order_acquire) != gen)
                    return {};
                std::error_code inner;
                if (it->is_directory(inner) && !inner && fs::is_regular_file(it->path() / "sce_sys/param.sfo", inner) && !inner)
                    return it->path();
            }
        }
        return {};
    }

    // Which of a listing's folders are dumped games: a few requests for each, slow on a share. False: none, or not wanted any more.
    bool find_dumps(vfe::ExplorerListing &listing, uint64_t gen) {
        bool found = false;
        for (vfe::ExplorerEntry &e : listing.entries) {
            if (m_stop || m_browse_gen.load(std::memory_order_acquire) != gen)
                return false;
            const fs::path dump = e.directory ? quick_dump_content(e.path, to_lower(e.name), m_browse_gen, gen, m_stop) : fs::path();
            if (dump.empty())
                continue;
            found = true;
            e.game_dump = true;
            e.installable = true;
            e.kind = "GAME";
            vfs::FileBuffer param;
            sfo::SfoAppInfo info;
            if (fs_utils::read_data(dump / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, m_sys_lang)) {
                e.detail = info.app_title_id;
                if (!info.app_title.empty()) {
                    std::string t = info.app_title;
                    std::replace(t.begin(), t.end(), '\n', ' ');
                    if (!e.detail.empty())
                        e.detail += " \u00B7 ";
                    e.detail += t;
                }
            }
            std::error_code ec;
            if (fs::exists(dump / "sce_pfs", ec) && !fs::is_regular_file(dump / "sce_sys/package/work.bin", ec))
                e.detail += e.detail.empty() ? "No work.bin" : " \u00B7 No work.bin";
        }
        listing.has_installables |= found;
        return found;
    }

    vfe::ExplorerListing scan_directory(const std::string &path, uint64_t gen) {
        vfe::ExplorerListing out;
        out.path = path;
        out.busy = false;
        out.is_builtin_scan = switch_is_install_folder(path);
        out.is_custom_scan = !out.is_builtin_scan && switch_storage::is_custom_scan_folder(path);
        switch_storage::ScanFolder probe;
        out.can_scan = !out.is_builtin_scan && switch_storage::make_scan_folder(path, probe);

        // Snapshot resolved custom scan folder paths once so the directory loop
        // never re-locks storage/config mutexes per subdirectory.
        std::set<std::string> custom_scan_set;
        for (std::string p : switch_storage::resolved_scan_folders()) {
            while (p.size() > 1 && p.back() == '/' && p[p.size() - 2] != ':')
                p.pop_back();
            custom_scan_set.insert(to_lower(std::move(p)));
        }

        std::error_code ec;
        fs::directory_iterator it(path, ec);
        if (ec) {
            out.error = ec.message();
            return out;
        }

        bool has_license_here = false;
        std::vector<vfe::ExplorerEntry> dirs, files;
        for (fs::directory_iterator end; !ec && it != end; it.increment(ec)) {
            if (m_stop || m_browse_gen.load(std::memory_order_acquire) != gen)
                return out;
            const fs::path p = it->path();
            const std::string name = p.filename().string();
            const std::string low = to_lower(name);
            if (name.empty() || name[0] == '.' || low.starts_with("._") || low.ends_with(".installed")
                || low == "$recycle.bin" || low == "system volume information")
                continue;

            std::error_code kind_ec;
            if (it->is_directory(kind_ec) && !kind_ec) {
                vfe::ExplorerEntry e;
                e.name = name;
                e.path = p.string();
                e.directory = true;
                std::string norm_entry = to_lower(e.path);
                while (norm_entry.size() > 1 && norm_entry.back() == '/' && norm_entry[norm_entry.size() - 2] != ':')
                    norm_entry.pop_back();
                e.scanned = switch_is_install_folder(e.path) || custom_scan_set.contains(norm_entry);
                dirs.push_back(std::move(e));
            } else if (it->is_regular_file(kind_ec) && !kind_ec) {
                const std::string ext = to_lower(p.extension().string());
                std::string kind;
                std::string detail;
                if (low == "work.bin" || ext == ".rif") {
                    has_license_here = true;
                    std::ifstream lic(p, std::ios::binary);
                    char head[0x40] = {};
                    if (lic.read(head, sizeof(head))) {
                        const std::string cid(head + 0x10, strnlen(head + 0x10, 0x30));
                        if (cid.size() >= 16 && cid.substr(7, 9) == "NPXS10007") {
                            kind = "RIF";
                            detail = "Welcome Park license";
                        }
                    }
                    if (kind.empty())
                        continue;
                } else if (ext == ".pkg")
                    kind = "PKG";
                else if (ext == ".vpk")
                    kind = "VPK";
                else if (ext == ".zip")
                    kind = "ZIP";
                else if (ext == ".7z")
                    kind = "7Z";
                else if (ext == ".vci")
                    kind = "VCI";
                else if (ext == ".pup")
                    kind = "PUP";
                else if (low == "libshacccg.suprx")
                    kind = "SYS";
                else
                    continue;

                vfe::ExplorerEntry e;
                e.name = name;
                e.path = p.string();
                e.kind = kind;
                e.installable = true;
                std::error_code sz_ec;
                e.size = fs::file_size(p, sz_ec);
                if (sz_ec)
                    e.size = 0;
                if (!detail.empty())
                    e.detail = std::move(detail);
                else if (kind == "PUP")
                    e.detail = "PS Vita system software";
                else if (kind == "SYS")
                    e.detail = "Shader compiler";
                files.push_back(std::move(e));
            }
        }

        if (has_license_here) {
            for (vfe::ExplorerEntry &f : files)
                if (f.kind == "PKG")
                    f.detail = "work.bin / .rif found in folder";
        }
        out.has_installables = !files.empty();

        const auto cmp = [](const vfe::ExplorerEntry &a, const vfe::ExplorerEntry &b) {
            return to_lower(a.name) < to_lower(b.name);
        };
        std::sort(dirs.begin(), dirs.end(), cmp);
        std::sort(files.begin(), files.end(), cmp);
        out.entries.reserve(dirs.size() + files.size());
        for (auto &d : dirs)
            out.entries.push_back(std::move(d));
        for (auto &f : files)
            out.entries.push_back(std::move(f));
        return out;
    }

    void browse_loop() {
        for (;;) {
            std::string req;
            uint64_t gen = 0;
            {
                std::unique_lock lock(m_browse_mutex);
                m_browse_cv.wait(lock, [this] { return m_stop || m_browse_pending; });
                if (m_stop)
                    return;
                req = std::move(m_browse_req);
                gen = m_browse_gen.load(std::memory_order_acquire);
                m_browse_pending = false;
            }
            const auto show = [&](const vfe::ExplorerListing &listing) {
                std::lock_guard lock(m_browse_mutex);
                if (!m_browse_pending && m_browse_gen.load(std::memory_order_acquire) == gen) {
                    m_listing = listing;
                    m_listing_ready = true;
                }
            };
            vfe::ExplorerListing result = scan_directory(req, gen);
            show(result);
            if (find_dumps(result, gen))
                show(result);
        }
    }

    // A connection that drops (the console slept, the server restarted) is made
    // again by itself: at once, then a few more times as the Wi-Fi comes back.
    void keep_smb_connected() {
        using clock = std::chrono::steady_clock;
        const auto now = clock::now();
        const bool ping = now >= m_smb_next_ping;
        for (const std::string &id : switch_storage::lost_smb_shares(ping))
            m_smb_retries.try_emplace(id);
        if (ping)
            m_smb_next_ping = clock::now() + std::chrono::seconds(30);

        for (auto it = m_smb_retries.begin(); it != m_smb_retries.end();) {
            auto &[id, retry] = *it;
            const bool failed = switch_storage::smb_state(id) == switch_storage::SmbState::Failed;
            if (failed && clock::now() < retry.next) {
                ++it;
                continue;
            }
            // Connected, disconnected or deleted by the user in the meantime.
            const switch_storage::Config cfg = switch_storage::get_config();
            const auto share = std::find_if(cfg.smb_shares.begin(), cfg.smb_shares.end(),
                [&id = id](const switch_storage::SmbShare &s) { return s.id == id; });
            if (share == cfg.smb_shares.end() || !failed) {
                it = m_smb_retries.erase(it);
                continue;
            }
            {
                std::lock_guard lock(m_smb_mutex);
                if (m_smb_stop || !m_smb_tasks.empty())
                    return;
                m_smb_cancel.store(false, std::memory_order_release);
            }
            std::string err;
            const bool ok = switch_storage::mount_smb(*share, &err, &m_smb_cancel);
            LOG_INFO("Storage: SMB '{}' lost its connection; connecting again -> {} ({})", switch_storage::smb_display_name(*share), ok ? "OK" : "FAIL", err);
            if (ok || retry.tries == 0)
                m_rescan_needed.store(true, std::memory_order_release);
            m_gen.fetch_add(1, std::memory_order_release);
            static constexpr int DELAYS[] = { 5, 10, 20, 40, 60 };
            if (ok) {
                it = m_smb_retries.erase(it);
                continue;
            }
            // (given up, until its state changes)
            retry.next = retry.tries < static_cast<int>(std::size(DELAYS)) ? clock::now() + std::chrono::seconds(DELAYS[retry.tries++])
                                                                          : clock::time_point::max();
            ++it;
        }
    }

    void smb_loop() {
        switch_use_background_storage();
        // Auto-mount configured SMB shares asynchronously at startup without
        // blocking the home screen.
        {
            const switch_storage::Config cfg = switch_storage::get_config();
            bool any_mounted = false;
            for (const switch_storage::SmbShare &s : cfg.smb_shares) {
                if (m_smb_stop || m_smb_cancel.load(std::memory_order_acquire))
                    break;
                if (!s.auto_mount || switch_storage::is_smb_mounted(s.id))
                    continue;
                std::string err;
                if (switch_storage::mount_smb(s, &err, &m_smb_cancel)) {
                    LOG_INFO("Storage: auto-mounted SMB share '{}' ({}/{})", switch_storage::smb_display_name(s), s.server, s.share);
                    any_mounted = true;
                } else {
                    LOG_WARN("Storage: auto-mount SMB '{}' failed: {}", switch_storage::smb_display_name(s), err);
                    // The Wi-Fi or the server may not be up yet. A login that was refused is not tried
                    // again: that can lock the account.
                    const bool refused = err.find("STATUS_LOGON") != std::string::npos || err.find("STATUS_ACC") != std::string::npos;
                    if (!refused && !m_smb_cancel)
                        m_smb_retries.try_emplace(s.id, SmbRetry{ 0, std::chrono::steady_clock::now() + std::chrono::seconds(5) });
                }
                m_gen.fetch_add(1, std::memory_order_release);
            }
            if (any_mounted)
                m_rescan_needed.store(true, std::memory_order_release);
        }

        for (;;) {
            SmbTask task;
            {
                std::unique_lock lock(m_smb_mutex);
                if (!m_smb_cv.wait_for(lock, std::chrono::seconds(2), [this] { return m_smb_stop || !m_smb_tasks.empty(); })) {
                    lock.unlock();
                    keep_smb_connected();
                    continue;
                }
                if (m_smb_stop)
                    return;
                task = std::move(m_smb_tasks.front());
                m_smb_tasks.erase(m_smb_tasks.begin());
            }

            if (task.kind == SmbTask::Connect) {
                const switch_storage::Config cfg = switch_storage::get_config();
                for (const switch_storage::SmbShare &s : cfg.smb_shares) {
                    if (s.id != task.id)
                        continue;
                    std::string err;
                    const bool ok = switch_storage::mount_smb(s, &err, &m_smb_cancel);
                    LOG_INFO("Storage: SMB connect '{}' -> {} ({})", switch_storage::smb_display_name(s), ok ? "OK" : "FAIL", err);
                    m_gen.fetch_add(1, std::memory_order_release);
                    if (ok)
                        m_rescan_needed.store(true, std::memory_order_release);
                    break;
                }
            } else if (task.kind == SmbTask::TestAndSave) {
                switch_storage::Config cfg = switch_storage::get_config();
                switch_storage::SmbShare share;
                share.id = task.draft.id.empty()
                    ? switch_storage::make_smb_id(task.draft.name.empty() ? task.draft.share : task.draft.name, cfg.smb_shares)
                    : task.draft.id;
                share.name = task.draft.name;
                share.server = task.draft.server;
                share.share = task.draft.share;
                share.path = task.draft.path;
                share.user = task.draft.user;
                share.password = task.draft.password;
                share.domain = task.draft.domain;
                share.auto_mount = task.draft.auto_mount;

                if (switch_storage::is_smb_mounted(share.id)) {
                    std::string ignored;
                    switch_storage::unmount_smb(share.id, &ignored);
                }

                std::string err;
                bool ok = switch_storage::mount_smb(share, &err, &m_smb_cancel);
                if (ok) {
                    cfg = switch_storage::get_config(); // a scan folder may have changed while it connected
                    auto it = std::find_if(cfg.smb_shares.begin(), cfg.smb_shares.end(),
                        [&](const switch_storage::SmbShare &existing) { return existing.id == share.id; });
                    if (it != cfg.smb_shares.end())
                        *it = share;
                    else
                        cfg.smb_shares.push_back(share);
                    ok = switch_storage::save_config(cfg);
                    if (!ok)
                        err = "It could not be written to the SD card.";
                    m_rescan_needed.store(true, std::memory_order_release);
                }
                m_gen.fetch_add(1, std::memory_order_release);
                {
                    std::lock_guard lock(m_smb_mutex);
                    m_test_ok = ok;
                    m_test_msg = ok ? switch_storage::smb_display_name(share) : err;
                    m_test_saved_id = ok ? share.id : std::string{};
                    m_test_done = true;
                }
            }
        }
    }

    int m_sys_lang = 1;
    std::atomic<uint64_t> m_gen{ 1 };
    std::atomic<bool> m_rescan_needed{ false };

    std::mutex m_browse_mutex;
    std::condition_variable m_browse_cv;
    bool m_stop = false;
    bool m_browse_pending = false;
    std::atomic<uint64_t> m_browse_gen{ 0 };
    std::string m_browse_req;
    vfe::ExplorerListing m_listing;
    bool m_listing_ready = false;
    std::thread m_browse_thread;

    std::mutex m_smb_mutex;
    std::condition_variable m_smb_cv;
    bool m_smb_stop = false;
    std::atomic_bool m_smb_cancel{ false };
    std::vector<SmbTask> m_smb_tasks;
    struct SmbRetry {
        int tries = 0;
        std::chrono::steady_clock::time_point next{};
    };
    std::map<std::string, SmbRetry> m_smb_retries; // the worker's own
    std::chrono::steady_clock::time_point m_smb_next_ping{};
    bool m_test_done = false;
    bool m_test_ok = false;
    std::string m_test_msg;
    std::string m_test_saved_id;
    std::thread m_smb_thread;
};

class SwitchHomeHost final : public vfe::Host {
    // The order of the Games page's icons, and its folders (frontend/fe_home.inc).
    static constexpr const char *HOME_LAYOUT = VITA3K_SWITCH_SD_DIR "home-layout.txt";

public:
    SwitchHomeHost(SwitchFrameHost &frame, EmuEnvState &emuenv, std::map<std::string, std::string> app_paths,
        const std::map<std::string, std::string> &app_versions)
        : m_frame(frame)
        , m_emuenv(emuenv)
        , m_app_paths(std::move(app_paths)) {
        switch_download::allow_all(); // a home screen before this one may have closed in this process
        m_library = std::make_unique<LibraryWorker>(emuenv, m_app_paths);
        m_explorer = std::make_unique<ExplorerWorker>(emuenv.cfg.sys_lang);
        std::map<std::string, std::string> app_dirs;
        for (const auto &[title_id, path] : m_app_paths)
            app_dirs[title_id] = (emuenv.vita_fs_path / "ux0/app" / path).string();
        const std::string store = (emuenv.static_assets_path / "data/store/").string();
        m_store = std::make_unique<StoreWorker>(store, VITA3K_SWITCH_SD_DIR "store/",
            VITA3K_SWITCH_SD_DIR "install/", emuenv.vita_fs_path.string(), std::move(app_dirs));
        m_themes = std::make_unique<ThemeWorker>(store + "themes.txt", VITA3K_SWITCH_SD_DIR "cache/themes/",
            VITA3K_SWITCH_SD_DIR "install/");
        std::map<std::string, PatchWorker::Game> patch_games;
        for (const auto &[title_id, path] : m_app_paths) {
            const auto version = app_versions.find(title_id);
            patch_games[title_id] = { path, version == app_versions.end() ? std::string() : version->second };
        }
        m_patches = std::make_unique<PatchWorker>((emuenv.static_assets_path / "data/patches/patches.json").string(), VITA3K_SWITCH_SD_DIR "patches/",
            emuenv.vita_fs_path.string(), emuenv.patch_path.string(), std::move(patch_games));
        std::vector<std::string> installed;
        for (const VitaThemeFiles &theme : vita_themes())
            installed.push_back(theme.title);
        m_themes->set_installed(installed);
        padConfigureInput(8, HidNpadStyleSet_NpadStandard);
        padInitializeAny(&m_pad);
        hidInitializeTouchScreen();
        m_psm = R_SUCCEEDED(psmInitialize());
        // Software Update: this Vista, and GitHub asked on a thread (not again
        // within ten minutes: the home screen starts after every game).
        m_update_info.version = switch_update::current_name();
        char build[16] = {};
        if (switch32_core_build(build, sizeof(build)) == 0)
            m_update_info.build = build;
        m_update_info.atmosphere = atmosphere_version();
        check_updates(600);
        // Old shader folders a game's start set aside (renderer::tidy_shader_cache).
        renderer::remove_old_shader_folders(VITA3K_SWITCH_SD_DIR "cache/shaders");
    }

    void check_updates(int fresh) {
        if (m_vita_layout < 0)
            m_vita_layout = vita_layout() ? 1 : 0;
        m_update_checker.start(VITA3K_SWITCH_SD_DIR "cache/home", online(), m_vita_layout == 1, m_update_info.atmosphere, fresh);
    }

    bool take_update(vfe::SoftwareUpdate &out) override {
        bool changed = !m_update_sent;
        switch_update::Status status;
        if (m_update_checker.take(status)) {
            m_update_status = status;
            vfe::SoftwareUpdate &u = m_update_info;
            u.reached = status.reached;
            u.checked = status.checked;
            u.newer = status.newer;
            u.installable = status.installable;
            u.current = status.current;
            u.name = status.release.name;
            u.tag = status.release.tag;
            u.notes = status.release.notes;
            u.page = status.release.page;
            u.published = status.release.published;
            u.size = status.release.size;
            u.xenosphere = static_cast<int>(status.xenosphere);
            u.xenosphere_key = status.xenosphere_key;
            if (!status.atmosphere.empty())
                u.atmosphere = status.atmosphere;
            changed = true;
        }
        const bool checking = m_update_checker.busy();
        if (checking != m_update_info.checking) {
            m_update_info.checking = checking;
            changed = true;
        }
        if (!changed)
            return false;
        m_update_sent = true;
        out = m_update_info;
        return true;
    }
    // Its page opened: GitHub again, unless it answered in the last minute.
    void check_update() override { check_updates(60); }
    bool start_update() override {
        if (!m_update_status.newer || !m_update_status.installable)
            return false;
        LOG_INFO("Software update: installing Vista {} over {}", m_update_status.release.name, switch_update::current_name());
        return m_updater.start(m_update_status.release);
    }
    float update_progress(std::string &step) override { return m_updater.progress(step); }
    bool update_finished(bool &ok) override { return m_updater.finished(ok); }
    std::string update_message() override { return m_updater.message(); }

    ~SwitchHomeHost() override {
        // Its workers are joined after this (members): their web requests end at once
        // instead of holding a black screen until they finish.
        switch_download::cancel_all();
        m_audio.stop();
        if (m_psm)
            psmExit();
    }

    void start_audio(vfe::Mixer &mixer) override { m_audio.start(mixer); }
    std::vector<std::string> music_files(int place) override { return switch_music_files(place); }
    std::unique_ptr<vfe::MusicSource> open_music(const std::string &path) override { return switch_open_music(path); }
    void stop_audio() override { m_audio.stop(); }

    bool sounds_enabled() override { return m_emuenv.cfg.switch_ui_sounds; }

    vfe::Theme theme() override {
        vfe::Theme theme;
        theme.wallpaper = m_emuenv.cfg.switch_home_wallpaper;
        theme.accent = m_emuenv.cfg.switch_home_accent;
        theme.moving_bubbles = m_emuenv.cfg.switch_home_bubbles;
        theme.music = m_emuenv.cfg.switch_home_music;
        theme.music_file = m_emuenv.cfg.switch_home_music_file;
        theme.square_icons = m_emuenv.cfg.switch_home_icons == "squares";
        theme.icon_size = m_emuenv.cfg.switch_home_icon_size == "small" ? 0 : m_emuenv.cfg.switch_home_icon_size == "large" ? 2 : 1;
        theme.flat_icons = m_emuenv.cfg.switch_home_icon_style == "flat";
        std::error_code error;
        if (theme.wallpaper != "game" && !vfe::is_builtin_wallpaper(theme.wallpaper) && !fs::is_regular_file(theme.wallpaper, error))
            theme.wallpaper = "aero"; // a picture that has gone
        if (!theme.music_file.empty() && theme.music_file != "vista" && !fs::is_regular_file(theme.music_file, error))
            theme.music_file.clear(); // a theme or a song that has been deleted
        vita_theme_look(theme);
        return theme;
    }
    // Read once: a theme that is installed starts Vista again, and deleting one clears this.
    const std::vector<VitaThemeFiles> &vita_themes() {
        if (!m_vita_themes)
            m_vita_themes = installed_vita_themes(m_emuenv.vita_fs_path);
        return *m_vita_themes;
    }
    void vita_theme_look(vfe::Theme &theme) override {
        theme.page_wallpapers.clear();
        theme.page_text_colors.clear();
        theme.settings_icon.clear();
        theme.bar_color = theme.indicator_color = -1;
        theme.vita_accent.clear();
        if (theme.wallpaper == "game" || vfe::is_builtin_wallpaper(theme.wallpaper))
            return;
        for (const VitaThemeFiles &files : vita_themes())
            if (!files.backgrounds.empty() && files.backgrounds.front() == theme.wallpaper) {
                theme.page_wallpapers = files.backgrounds;
                theme.page_text_colors = files.text_colors;
                theme.settings_icon = files.settings_icon;
                theme.bar_color = files.bar_color;
                theme.indicator_color = files.indicator_color;
                theme.vita_accent = theme_accent(files);
                return;
            }
    }
    // The home screen's accent nearest a Vita theme's colours: its information bar,
    // else what is on it, else its pages' words.
    static std::string theme_accent(const VitaThemeFiles &files) {
        std::vector<int> colors{ files.bar_color, files.indicator_color };
        colors.insert(colors.end(), files.text_colors.begin(), files.text_colors.end());
        return vfe::nearest_accent(colors);
    }

    void scan_library() override { m_library->scan(); }
    bool take_library(vfe::Library &out) override {
        if (m_explorer && m_explorer->consume_rescan())
            m_library->scan();
        return m_library->take(out);
    }

    // File Explorer (SD, USB, SMB) and Library scan folders.
    bool explorer_available() override { return true; }
    uint64_t explorer_generation() override { return m_explorer ? m_explorer->generation() : 0; }
    vfe::ExplorerState explorer_state() override { return m_explorer ? m_explorer->state() : vfe::ExplorerState{}; }
    void explorer_browse(const std::string &path) override {
        if (m_explorer)
            m_explorer->browse(path);
    }
    bool explorer_take_listing(vfe::ExplorerListing &out) override { return m_explorer && m_explorer->take_listing(out); }
    bool explorer_toggle_scan(const std::string &path) override { return m_explorer && m_explorer->toggle_scan(path); }
    bool explorer_remove_scan(size_t custom_index) override { return m_explorer && m_explorer->remove_scan(custom_index); }
    bool explorer_eject_usb(const std::string &volume_id, std::string &error) override {
        if (m_library)
            m_library->abort_scan();
        if (m_explorer)
            m_explorer->cancel_browse();
        return m_explorer && m_explorer->eject_usb(volume_id, error);
    }
    void explorer_smb_connect(const std::string &id) override {
        if (m_explorer)
            m_explorer->connect_smb(id);
    }
    bool explorer_smb_disconnect(const std::string &id, std::string &error) override {
        return m_explorer && m_explorer->disconnect_smb(id, error);
    }
    void explorer_smb_save_and_test(const vfe::ExplorerSmb &share) override {
        if (m_explorer)
            m_explorer->save_and_test_smb(share);
    }
    bool explorer_smb_test_done(bool &ok, std::string &message, std::string &saved_id) override {
        return m_explorer && m_explorer->take_test_result(ok, message, saved_id);
    }
    void explorer_smb_cancel() override {
        if (m_explorer)
            m_explorer->cancel_smb();
    }
    bool explorer_smb_delete(const std::string &id) override { return m_explorer && m_explorer->delete_smb(id); }
    bool start_job(vfe::Job job, const std::string &target) override {
        m_store_job = job == vfe::Job::store_download;
        m_theme_job = job == vfe::Job::theme_download;
        m_patch_job = job == vfe::Job::patch_on || job == vfe::Job::patch_off;
        if (m_patch_job) {
            const size_t split = target.find('\n');
            if (split == std::string::npos)
                return false;
            const std::string title_id = target.substr(0, split), patch_id = target.substr(split + 1);
            const bool on = job == vfe::Job::patch_on;
            LOG_INFO("Patches: {} {} for {}", on ? "putting on" : "taking off", patch_id, title_id);
            return m_patches->start(title_id, patch_id, on);
        }
        if (m_theme_job)
            return m_themes->start_download(target);
        if (m_store_job) {
            const size_t split = target.find('\n');
            LOG_INFO("Store: downloading {}", target.substr(0, split));
            return split != std::string::npos && m_store->start_download(target.substr(0, split), target.substr(split + 1));
        }
        m_theme_delete = job == vfe::Job::delete_theme;
        LOG_INFO("Library: {} {}",
            job == vfe::Job::delete_game        ? "deleting the game"
                : job == vfe::Job::delete_saves ? "deleting the saved data of"
                : job == vfe::Job::add_shortcut ? "making a HOME menu shortcut for"
                : job == vfe::Job::find_icons   ? "finding icons for"
                : job == vfe::Job::set_icon     ? "setting the icon of"
                : job == vfe::Job::rename_game  ? "renaming"
                : job == vfe::Job::download_firmware ? "downloading the system software"
                : job == vfe::Job::download_compiler ? "downloading the shader compiler"
                : job == vfe::Job::delete_theme      ? "deleting the theme"
                                                : "deleting the file",
            target);
        return m_library->start_job(job, target);
    }
    bool job_finished(bool &ok) override {
        if (m_patch_job)
            return m_patches->finished(ok);
        const bool done = m_theme_job ? m_themes->download_finished(ok) : m_store_job ? m_store->download_finished(ok) : m_library->job_finished(ok);
        if (done && m_theme_delete) {
            // The Store's Themes no longer mark it installed.
            m_theme_delete = false;
            m_vita_themes.reset();
            std::vector<std::string> installed;
            for (const VitaThemeFiles &theme : vita_themes())
                installed.push_back(theme.title);
            m_themes->set_installed(installed);
        }
        return done;
    }
    void cancel_job() override {
        if (m_patch_job)
            m_patches->cancel();
        else if (m_theme_job)
            m_themes->cancel();
        else if (m_store_job)
            m_store->cancel();
        else
            m_library->cancel();
    }
    std::string job_message() override {
        return m_patch_job ? m_patches->message() : m_theme_job ? m_themes->message() : m_store_job ? m_store->message() : m_library->job_message();
    }
    void scan_patches() override { m_patches->scan(); }
    bool take_patches(vfe::GamePatches &out) override { return m_patches->take(out); }
    std::string job_output() override { return m_theme_job ? m_themes->output() : m_store_job ? m_store->output() : std::string(); }
    void find_themes(int sort, const std::string &search) override { m_themes->find(sort, search); }
    void more_themes() override { m_themes->more(); }
    bool take_themes(vfe::ThemeList &out) override { return m_themes->take(out); }
    // A theme from the Store on the home screen: its first picture, its music
    // when it has some; saved at once. Found by its theme.xml's name (what its
    // download turned out to be called), else by the site's.
    bool use_vita_theme(const std::string &theme_line) override {
        vfe::StoreTheme wanted;
        if (!vfe::StoreTheme::from_line(theme_line, wanted))
            return false;
        const auto low = [](std::string t) {
            std::transform(t.begin(), t.end(), t.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            return t;
        };
        const std::string known = low(m_themes->known_title(wanted.id)), site = low(wanted.title);
        const std::vector<VitaThemeFiles> &themes = vita_themes();
        auto it = std::find_if(themes.begin(), themes.end(), [&](const VitaThemeFiles &t) { return !known.empty() && low(t.title) == known; });
        if (it == themes.end())
            it = std::find_if(themes.begin(), themes.end(), [&](const VitaThemeFiles &t) { return low(t.title) == site; });
        if (it == themes.end()) {
            LOG_WARN("Home screen: no installed theme is called \"{}\"", wanted.title);
            return false;
        }
        if (!it->backgrounds.empty())
            m_emuenv.cfg.switch_home_wallpaper = it->backgrounds.front();
        if (!it->music.empty()) {
            m_emuenv.cfg.switch_home_music = true;
            m_emuenv.cfg.switch_home_music_file = it->music;
        }
        // The accent nearest its colours (Settings can change it after).
        if (const std::string accent = theme_accent(*it); !accent.empty())
            m_emuenv.cfg.switch_home_accent = accent;
        auto copy = std::make_shared<Config>();
        *copy = m_emuenv.cfg;
        m_writer.run([copy, path = m_emuenv.config_path] { config::serialize_config(*copy, path); });
        LOG_INFO("Home screen: the theme \"{}\" is on ({} pictures{})", it->title, it->backgrounds.size(), it->music.empty() ? "" : ", music");
        return true;
    }
    void scan_store() override {
        // A key put in steamgriddb.txt (setup names it) is taken whenever none is set.
        if (m_emuenv.cfg.switch_steamgriddb_key.empty()) {
            for (const vfe::FoundKey &found : find_steamgriddb_keys()) {
                if (found.source.find("steamgriddb.txt") != std::string::npos) {
                    set_preference("steamgriddb-key", found.key);
                    LOG_INFO("Home screen: the SteamGridDB key in steamgriddb.txt is in use");
                    break;
                }
            }
        }
        m_store->set_griddb_key(m_emuenv.cfg.switch_steamgriddb_key);
        m_store->scan();
    }
    bool take_store(vfe::Store &out) override { return m_store->take(out); }
    void follow_port(const std::string &repo, bool follow) override { m_store->follow(repo, follow); }
    // The console's web browser (a library applet), for a port's own page.
    bool open_web_page(const std::string &url) override {
        WebCommonConfig config{};
        if (R_FAILED(webPageCreate(&config, url.c_str())))
            return false;
        webConfigSetWhitelist(&config, "^http");
        WebCommonReply reply{};
        const Result rc = webConfigShow(&config, &reply);
        // After the page closes libnx reads why from the reply; on this 32-bit
        // build that read fails (BadInput) though the page was shown.
        const bool shown = R_SUCCEEDED(rc) || rc == MAKERESULT(Module_Libnx, LibnxError_BadInput);
        LOG_INFO("Store: web page {} (0x{:X}{})", url, rc, shown && R_FAILED(rc) ? ", its reply unread" : "");
        return shown;
    }
    bool shortcuts_available() override { return shortcuts_enabled(m_emuenv.cfg); }
    bool started_over_game() override { return switch32_takeover_active() != 0; }
    bool take_icon_choices(std::vector<vfe::IconChoice> &out) override { return m_library->take_icon_choices(out); }
    float job_progress(std::string &label) override {
        if (m_patch_job)
            return m_patches->progress(label);
        return m_theme_job ? m_themes->progress(label) : m_store_job ? m_store->progress(label) : m_library->job_progress(label);
    }

    // The setup screens.
    bool setup_wanted() override { return !m_emuenv.cfg.switch_setup_done; }
    void setup_finished(const vfe::Theme &theme) override {
        m_emuenv.cfg.switch_setup_done = true;
        m_emuenv.cfg.switch_home_wallpaper = theme.wallpaper;
        m_emuenv.cfg.switch_home_accent = theme.accent;
        m_emuenv.cfg.switch_home_music = theme.music;
        m_emuenv.cfg.switch_home_music_file = theme.music_file;
        m_emuenv.cfg.switch_home_icons = theme.square_icons ? "squares" : "bubbles";
        m_emuenv.cfg.switch_home_icon_size = theme.icon_size == 0 ? "small" : theme.icon_size == 2 ? "large" : "medium";
        m_emuenv.cfg.switch_home_icon_style = theme.flat_icons ? "flat" : "glossy";
        auto copy = std::make_shared<Config>();
        *copy = m_emuenv.cfg;
        m_writer.run([copy, path = m_emuenv.config_path] { config::serialize_config(*copy, path); });
        LOG_INFO("Home screen: setup finished");
    }
    bool online() override {
        NifmInternetConnectionStatus status{};
        bool up = false;
        if (R_SUCCEEDED(nifmInitialize(NifmServiceType_User))) {
            up = R_SUCCEEDED(nifmGetInternetConnectionStatus(nullptr, nullptr, &status)) && status == NifmInternetConnectionStatus_Connected;
            nifmExit();
        }
        return up;
    }
    int system_language() override {
        if (m_emuenv.cfg.switch_setup_done)
            return m_emuenv.cfg.sys_lang;
        // The first start: the console's own language, as the Vita's.
        u64 code = 0;
        SetLanguage language = SetLanguage_ENUS;
        if (R_SUCCEEDED(setInitialize())) {
            if (R_SUCCEEDED(setGetSystemLanguage(&code)))
                setMakeLanguage(code, &language);
            setExit();
        }
        switch (language) {
        case SetLanguage_JA: return SCE_SYSTEM_PARAM_LANG_JAPANESE;
        case SetLanguage_ENGB: return SCE_SYSTEM_PARAM_LANG_ENGLISH_GB;
        case SetLanguage_FR:
        case SetLanguage_FRCA: return SCE_SYSTEM_PARAM_LANG_FRENCH;
        case SetLanguage_DE: return SCE_SYSTEM_PARAM_LANG_GERMAN;
        case SetLanguage_IT: return SCE_SYSTEM_PARAM_LANG_ITALIAN;
        case SetLanguage_ES:
        case SetLanguage_ES419: return SCE_SYSTEM_PARAM_LANG_SPANISH;
        case SetLanguage_NL: return SCE_SYSTEM_PARAM_LANG_DUTCH;
        case SetLanguage_PT: return SCE_SYSTEM_PARAM_LANG_PORTUGUESE_PT;
        case SetLanguage_PTBR: return SCE_SYSTEM_PARAM_LANG_PORTUGUESE_BR;
        case SetLanguage_RU: return SCE_SYSTEM_PARAM_LANG_RUSSIAN;
        case SetLanguage_KO: return SCE_SYSTEM_PARAM_LANG_KOREAN;
        case SetLanguage_ZHTW:
        case SetLanguage_ZHHANT: return SCE_SYSTEM_PARAM_LANG_CHINESE_T;
        case SetLanguage_ZHCN:
        case SetLanguage_ZHHANS: return SCE_SYSTEM_PARAM_LANG_CHINESE_S;
        default: return SCE_SYSTEM_PARAM_LANG_ENGLISH_US;
        }
    }
    void set_system_language(int language) override {
        m_emuenv.cfg.sys_lang = language;
        LOG_INFO("Home screen: the Vita's language is now {}", language);
    }
    bool system_software_installed() override {
        std::error_code error;
        return fs::is_directory(m_emuenv.vita_fs_path / "vs0/app", error);
    }
    // Xenosphere's kernel leaves the guest window (0x80000000-0xC0000000) free for
    // 32-bit processes named vita32; Atmosphère's own puts its regions there.
    bool vita_layout() override { return switch_reserve_guest_region(); }
    std::string atmosphere_version() override {
        u64 raw = 0;
        if (R_FAILED(splInitialize()))
            return {};
        const Result rc = splGetConfig(static_cast<SplConfigItem>(65000) /* ExosphereApiVersion */, &raw);
        splExit();
        if (R_FAILED(rc))
            return {};
        return fmt::format("{}.{}.{}", (raw >> 56) & 0xFF, (raw >> 48) & 0xFF, (raw >> 40) & 0xFF);
    }
    std::string system_line() override {
        const std::string atmosphere = atmosphere_version();
        const u32 version = hosversionGet();
        if (atmosphere.empty() || !version)
            return {};
        u64 emummc = 0;
        bool known = false;
        if (R_SUCCEEDED(splInitialize())) {
            known = R_SUCCEEDED(splGetConfig(static_cast<SplConfigItem>(65007) /* ExosphereEmummcType */, &emummc));
            splExit();
        }
        std::string line = fmt::format("{}.{}.{}|AMS {}", HOSVER_MAJOR(version), HOSVER_MINOR(version), HOSVER_MICRO(version), atmosphere);
        if (known)
            line += emummc ? "|E" : "|S";
        return line;
    }
    // Two ways a copied game is still encrypted: the dump as it came off the Vita
    // (NoNpDrm) is encrypted file by file (PFS), so eboot.bin's own header is
    // unreadable and the folder has sce_pfs; or eboot.bin is a SELF whose first
    // segment's encryption is 1 rather than 2 (plain), as the loader checks
    // (load_self.cpp). The SCE header's section info offset is at 0x58; each
    // segment info is 32 bytes, its encryption the last 8 (vita-toolchain's self.h).
    int app_encryption(const std::string &title_id, std::string &folder) override {
        if (title_id.empty() || title_id.find_first_of("/\\.") != std::string::npos)
            return 0;
        const fs::path app = m_emuenv.vita_fs_path / "ux0/app" / title_id;
        std::ifstream eboot(app / "eboot.bin", std::ios::binary);
        uint8_t header[0x60]{};
        if (!eboot.read(reinterpret_cast<char *>(header), sizeof(header)))
            return 0;
        uint32_t magic = 0;
        uint64_t section_info = 0;
        std::memcpy(&magic, header, sizeof(magic));
        std::memcpy(&section_info, header + 0x58, sizeof(section_info));
        std::error_code error;
        if (magic == 0x464C457F /* "\x7FELF" */)
            return 0;
        if (magic == 0x00454353 /* "SCE\0" */) {
            if (section_info == 0 || section_info > (1u << 20))
                return 0;
            uint64_t encryption = 0;
            eboot.seekg(static_cast<std::streamoff>(section_info + 24));
            if (!eboot.read(reinterpret_cast<char *>(&encryption), sizeof(encryption)) || encryption != 1)
                return 0;
            // An installed game (.pkg, NoNpDrm, cartridge) keeps an encrypted
            // eboot.bin: the loader decrypts it as it loads, with the game's
            // licence in ux0:license/<title id>/ (get_license, decrypt_fself).
            // Only without a licence there can it not start.
            for (fs::directory_iterator it(m_emuenv.vita_fs_path / "ux0/license" / title_id, error), end; !error && it != end; it.increment(error)) {
                std::error_code size_error;
                if (it->path().extension() == ".rif" && fs::file_size(it->path(), size_error) >= 512 && !size_error)
                    return 0;
            }
            error.clear();
        } else if (!fs::is_directory(app / "sce_pfs", error)) {
            return 0; // not a header the loader knows, but not a PFS dump either
        }
        const bool licence = fs::is_regular_file(app / "sce_sys/package/work.bin", error);
        LOG_INFO("Home screen: {} in ux0:app is still encrypted ({})", title_id, licence ? "its work.bin is there" : "no work.bin");
        folder = app.string();
        return licence ? 1 : 2;
    }
    bool system_software_waiting() override {
        std::error_code error;
        for (const FirmwareFile &file : FIRMWARE_FILES)
            if (fs::file_size(std::string(VITA3K_SWITCH_SD_DIR "install/") + file.name, error) != file.size || error)
                return false;
        return true;
    }
    bool shader_compiler_installed() override { return compiler_installed(m_emuenv.vita_fs_path); }
    std::string user_name() override { return m_emuenv.io.user_name; }
    void set_user_name(const std::string &name) override { rename_user(name); }
    std::string app_icon(const std::string &title_id) override { return chosen_icon(title_id); }

    void log(const std::string &line) override { LOG_INFO("{}", line); }

    bool poll(vfe::Input &input) override {
        if (!appletMainLoop())
            return false;
#ifndef __SWITCH2__
        if (!m_frame.follow_docking())
            return false;
#endif
        trace_lifecycle();
        padUpdate(&m_pad);
        input = {};
        const u64 held = padGetButtons(&m_pad);
        static constexpr std::pair<u64, uint32_t> buttons[] = {
            { HidNpadButton_Up, vfe::BUTTON_UP }, { HidNpadButton_Down, vfe::BUTTON_DOWN },
            { HidNpadButton_Left, vfe::BUTTON_LEFT }, { HidNpadButton_Right, vfe::BUTTON_RIGHT },
            { HidNpadButton_A, vfe::BUTTON_A }, { HidNpadButton_B, vfe::BUTTON_B },
            { HidNpadButton_X, vfe::BUTTON_X }, { HidNpadButton_Y, vfe::BUTTON_Y },
            { HidNpadButton_L | HidNpadButton_ZL, vfe::BUTTON_L }, { HidNpadButton_R | HidNpadButton_ZR, vfe::BUTTON_R },
            { HidNpadButton_Plus, vfe::BUTTON_PLUS }, { HidNpadButton_Minus, vfe::BUTTON_MINUS },
        };
        for (const auto &[bits, button] : buttons)
            if (held & bits)
                input.held |= button;
        const HidAnalogStickState stick = padGetStickPos(&m_pad, 0);
        input.stick_x = stick.x / 32767.f;
        input.stick_y = stick.y / 32767.f;
        HidTouchScreenState touch{};
        if (hidGetTouchScreenStates(&touch, 1) && touch.count > 0) {
            input.touching = true;
            input.touch_x = static_cast<float>(touch.touches[0].x);
            input.touch_y = static_cast<float>(touch.touches[0].y);
        }
        return true;
    }

    void present() override { m_frame.swap_buffers(); }

    // A freeze after sleep took the whole console (HOME did not answer either):
    // a gap in the frames (sleep, or the HOME menu) and focus and dock changes are
    // logged, each line written to the card at once. (r79 also logged every step
    // of the 600 frames after a gap, flushed: too many card writes to ship.)
    void trace_lifecycle() {
        const uint64_t now = armGetSystemTick();
        if (m_last_poll_tick != 0) {
            const uint64_t gap_ms = armTicksToNs(now - m_last_poll_tick) / 1000000ULL;
            if (gap_ms > 2000) {
                LOG_INFO("Home screen: {:.1f} s since the last frame (asleep or in the HOME menu)", gap_ms / 1000.0);
                if (auto logger = spdlog::default_logger())
                    logger->flush();
            }
        }
        m_last_poll_tick = now;
        const int focus = static_cast<int>(appletGetFocusState());
        const int mode = static_cast<int>(appletGetOperationMode());
        if (focus != m_last_focus || mode != m_last_mode) {
            LOG_INFO("Home screen: focus {} (was {}), {} ", focus == AppletFocusState_InFocus ? "in focus" : focus == AppletFocusState_OutOfFocus ? "out of focus" : "in the background",
                m_last_focus, mode == AppletOperationMode_Console ? "docked" : "handheld");
            m_last_focus = focus;
            m_last_mode = mode;
            if (auto logger = spdlog::default_logger())
                logger->flush();
        }
    }

    void drawable_size(int &width, int &height) override { m_frame.drawable_size(width, height); }

    vfe::Status status() override {
        vfe::Status status;
        u64 now = 0;
        TimeCalendarTime calendar{};
        TimeCalendarAdditionalInfo info{};
        if (R_SUCCEEDED(timeGetCurrentTime(TimeType_LocalSystemClock, &now))
            && R_SUCCEEDED(timeToCalendarTimeWithMyRule(now, &calendar, &info))) {
            status.hour = calendar.hour;
            status.minute = calendar.minute;
            status.year = calendar.year;
            status.month = calendar.month;
            status.day = calendar.day;
            status.weekday = static_cast<int>(info.wday);
        }
        status.hours_24 = m_emuenv.cfg.sys_time_format == static_cast<int>(SCE_SYSTEM_PARAM_TIME_FORMAT_24HOUR);
        status.date_format = m_emuenv.cfg.sys_date_format;
        u32 percent = 0;
        if (m_psm && R_SUCCEEDED(psmGetBatteryChargePercentage(&percent))) {
            status.battery = static_cast<int>(percent);
            PsmChargerType charger = PsmChargerType_Unconnected;
            status.charging = R_SUCCEEDED(psmGetChargerType(&charger)) && charger != PsmChargerType_Unconnected;
        }
        return status;
    }

    double seconds() override {
        return static_cast<double>(armGetSystemTick()) / static_cast<double>(armGetSystemTickFreq());
    }

    void finish_saving() { m_writer.wait(); }

    bool load_settings(const std::string &title_id, vfe::SettingsScope &out) override {
        m_writer.wait(); // a save still going to the card
        const bool game = !title_id.empty();
        const std::string app_path = game ? app_path_of(title_id) : std::string();
        const Config::CurrentConfig global = global_current(m_emuenv);
        Config::CurrentConfig values = global;
        out = {};
        out.title_id = title_id;
        out.own = game && config::has_custom_config(m_emuenv.config_path, app_path);
        if (out.own)
            config::load_custom_config(values, m_emuenv.config_path, app_path);
        else if (game)
            config::apply_game_defaults(values, app_path);
        if (game)
            LOG_INFO("Home screen: {}'s settings opened ({}): swap A/B {}, swap L/R with ZL/ZR {}", title_id,
                out.own ? "its own, config/config_" + app_path + ".xml" : "the global ones", values.switch_swap_ab, values.switch_swap_shoulders);
        out.pages = vfe::settings_template(game);
        const bool lsfg_installed = renderer::lsfg_file::is_installed();
        if (!lsfg_installed) {
            for (vfe::SettingsPage &page : out.pages)
                for (vfe::Setting &setting : page.settings)
                    if (setting.key == "switch-lsfg-enabled" || setting.key == "lsfg-dll")
                        setting.locked = "Frame generation needs Lossless.dll from your own copy of Lossless Scaling. Put it in SD card \u203A config/lsfg.";
        }
        if (!game) {
            add_vita_theme_choices(out.pages);
            add_music_choices(out.pages);
            add_wallpaper_files(out.pages, m_emuenv.cfg.switch_home_wallpaper);
        }
        for (vfe::SettingsPage &page : out.pages)
            for (vfe::Setting &setting : page.settings) {
                if (!setting.subpage.empty())
                    continue;
                if (setting.status) {
                    if (setting.key == "lsfg-dll")
                        setting.value = lsfg_installed ? 1 : 0;
                    continue;
                }
                if (setting.text) {
                    // The PSN online ID is the Vita user's name.
                    if (setting.key == "psn-online-id")
                        setting.choices = { { m_emuenv.io.user_name, m_emuenv.io.user_name } };
                    if (setting.key == "switch-steamgriddb-key" && !m_emuenv.cfg.switch_steamgriddb_key.empty())
                        setting.choices = { { vfe::secret_label(m_emuenv.cfg.switch_steamgriddb_key), m_emuenv.cfg.switch_steamgriddb_key } };
                    setting.value = 0;
                    continue;
                }
                if (setting.key == "switch-home-vita-theme") {
                    setting.value = vfe::choice_index(setting, m_vita_theme_value);
                    continue;
                }
                std::string value = current_value(values, setting.key);
                const bool per_game = !value.empty();
                if (!per_game)
                    value = global_value(m_emuenv.cfg, setting.key);
                setting.value = vfe::choice_index(setting, value);
                if (game && per_game)
                    setting.global = vfe::choice_index(setting, current_value(global, setting.key));
            }
        return true;
    }

    void save_settings(const vfe::SettingsScope &scope) override {
        const bool game = !scope.title_id.empty();
        for (const vfe::SettingsPage &page : scope.pages)
            for (const vfe::Setting &setting : page.settings)
                if (setting.text && setting.key == "psn-online-id" && !setting.choices.empty())
                    rename_user(setting.choices[0].value);
        Config::CurrentConfig values = global_current(m_emuenv);
        for (const vfe::SettingsPage &page : scope.pages)
            for (const vfe::Setting &setting : page.settings) {
                if (setting.status || setting.choices.empty())
                    continue;
                const std::string &value = setting.choices[std::clamp<size_t>(setting.value, 0, setting.choices.size() - 1)].value;
                // (one that stays is not written: HOME Menu shortcuts, never set, go on following how Vista was started)
                if (!set_current_value(values, setting.key, value) && !game && value != global_value(m_emuenv.cfg, setting.key))
                    set_global_value(m_emuenv.cfg, setting.key, value);
            }
        // Written on the writer's thread: the screen goes on at once.
        if (game) {
            // Read back once written, for the log: what the game will find.
            m_writer.run([values, path = m_emuenv.config_path, app = app_path_of(scope.title_id)] {
                const bool saved = config::save_custom_config(values, path, app);
                Config::CurrentConfig back{};
                const bool read = saved && config::load_custom_config(back, path, app);
                LOG_INFO("Home screen: {}'s own settings {} (config/config_{}.xml): swap A/B {}, swap L/R with ZL/ZR {}", app,
                    !saved ? "could not be written" : !read ? "were written but do not read back" : "written and read back", app,
                    read ? back.switch_swap_ab : values.switch_swap_ab, read ? back.switch_swap_shoulders : values.switch_swap_shoulders);
            });
            LOG_INFO("Home screen: {} has its own settings now", scope.title_id);
        } else {
            m_emuenv.cfg.current_config = values;
            config::copy_current_config_to_global(m_emuenv.cfg);
            auto copy = std::make_shared<Config>();
            *copy = m_emuenv.cfg;
            m_writer.run([copy, path = m_emuenv.config_path] { config::serialize_config(*copy, path); });
            LOG_INFO("Home screen: global settings saved");
        }
    }

    bool edit_text(const std::string &title, std::string &text, int max_length, const std::string &hint, bool any_script) override {
        SwkbdConfig keyboard{};
        if (R_FAILED(swkbdCreate(&keyboard, 0)))
            return false;
        swkbdConfigMakePresetDefault(&keyboard);
        swkbdConfigSetHeaderText(&keyboard, title.c_str());
        swkbdConfigSetInitialText(&keyboard, text.c_str());
        if (!hint.empty())
            swkbdConfigSetGuideText(&keyboard, hint.c_str());
        swkbdConfigSetStringLenMax(&keyboard, static_cast<u32>(max_length));
        swkbdConfigSetType(&keyboard, any_script ? SwkbdType_Normal : SwkbdType_Latin);
        std::vector<char> output(static_cast<size_t>(max_length) * 4 + 1, 0);
        const Result rc = swkbdShow(&keyboard, output.data(), output.size());
        swkbdClose(&keyboard);
        if (R_FAILED(rc))
            return false;
        text = output.data();
        return true;
    }

    std::string preference(const std::string &key) override {
        if (key == "library-sort")
            return m_emuenv.cfg.switch_library_sort;
        if (key == "store-sort")
            return m_emuenv.cfg.switch_store_sort;
        if (key == "store-kind")
            return m_emuenv.cfg.switch_store_kind;
        if (key == "store-unreleased")
            return m_emuenv.cfg.switch_store_unreleased;
        if (key == "offers-seen")
            return m_emuenv.cfg.switch_offers_seen;
        if (key == "support-asked")
            return m_emuenv.cfg.switch_support_asked;
        if (key == "lossless-notice")
            return m_emuenv.cfg.switch_lossless_notice;
        if (key == "update-seen")
            return m_emuenv.cfg.switch_update_seen;
        if (key == "xenosphere-seen")
            return m_emuenv.cfg.switch_xenosphere_seen;
        if (key == "steamgriddb-key")
            return m_emuenv.cfg.switch_steamgriddb_key;
        if (key == "home-layout") {
            std::ifstream in(renderer::list_to_read(HOME_LAYOUT), std::ios::binary);
            return { std::istreambuf_iterator<char>(in), {} };
        }
        return {};
    }

    // Keys other homebrew keeps on the card: sphaira's config.ini ([steamgriddb]
    // api_key), tico's accounts.jsonc ("steamgriddb_api_key") or the accounts.ini it
    // reads once (newer tico keeps its keys in an encrypted vault, which is left
    // alone), and the steamgriddb.txt setup names (the key on its own).
    std::vector<vfe::FoundKey> find_steamgriddb_keys() override {
        std::vector<vfe::FoundKey> found;
        const auto add = [&](const std::string &source, std::string key) {
            const auto space = [](unsigned char c) { return std::isspace(c) != 0; };
            key.erase(key.begin(), std::find_if_not(key.begin(), key.end(), space));
            key = key.substr(0, key.find_first_of("\r\n")); // a file's first line
            while (!key.empty() && space(key.back()))
                key.pop_back();
            const bool plausible = key.size() >= 16 && key.size() <= 128
                && std::all_of(key.begin(), key.end(), [](unsigned char c) { return std::isalnum(c) || c == '-' || c == '_'; });
            if (!plausible)
                return;
            for (vfe::FoundKey &f : found) {
                if (f.key == key) {
                    if (f.source.find(source) == std::string::npos)
                        f.source += ", " + source;
                    return;
                }
            }
            found.push_back({ source, key });
            LOG_INFO("Home screen: a SteamGridDB key is in {}'s settings", source);
        };
        const auto read = [](const char *path) {
            std::string text;
            if (FILE *f = std::fopen(path, "rb")) {
                char buffer[4096];
                size_t got;
                while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0 && text.size() < (64u << 10))
                    text.append(buffer, got);
                std::fclose(f);
            }
            return text;
        };
        // name = value under [section] (an empty section: anywhere).
        const auto ini_value = [](const std::string &text, const std::string &section, const std::string &name) {
            std::string current;
            size_t at = 0;
            while (at < text.size()) {
                size_t end = text.find('\n', at);
                if (end == std::string::npos)
                    end = text.size();
                std::string line = text.substr(at, end - at);
                at = end + 1;
                const size_t first = line.find_first_not_of(" \t\r");
                if (first == std::string::npos)
                    continue;
                line = line.substr(first);
                if (line[0] == '[') {
                    current = line.substr(1, line.find(']') - 1);
                    continue;
                }
                const size_t eq = line.find('=');
                if (eq == std::string::npos || (!section.empty() && current != section))
                    continue;
                std::string key = line.substr(0, eq);
                while (!key.empty() && (key.back() == ' ' || key.back() == '\t'))
                    key.pop_back();
                if (key != name)
                    continue;
                std::string value = line.substr(eq + 1);
                value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '"' || c == '\r'; }), value.end());
                return value;
            }
            return std::string();
        };
        // "name": "value" in a JSON (with comments) file.
        const auto json_value = [](const std::string &text, const std::string &name) {
            const size_t key = text.find('"' + name + '"');
            const size_t colon = key == std::string::npos ? key : text.find(':', key);
            const size_t open = colon == std::string::npos ? colon : text.find('"', colon);
            const size_t close = open == std::string::npos ? open : text.find('"', open + 1);
            return close == std::string::npos ? std::string() : text.substr(open + 1, close - open - 1);
        };
        const std::string txt = read(VITA3K_SWITCH_SD_DIR "steamgriddb.txt"), sphaira = read("sdmc:/config/sphaira/config.ini"),
                          tico = read("sdmc:/tico/config/accounts.jsonc"), tico_ini = read("sdmc:/tico/accounts.ini");
        add("steamgriddb.txt", txt);
        add("sphaira", ini_value(sphaira, "steamgriddb", "api_key"));
        const std::string vita3k_nx = read("sdmc:/switch/vita3k/launcher.ini");
        add("Vita3K-nx", ini_value(vita3k_nx, "", "Wrapper/SteamGridDBKey"));
        add("tico", json_value(tico, "steamgriddb_api_key"));
        add("tico", ini_value(tico_ini, "", "steamgriddb_api_key"));
        // What each place held, for the log (newer tico keeps its keys in tico/tico.vault, encrypted).
        const auto state = [](const std::string &text, const std::string &value) {
            return text.empty() ? "no file" : value.empty() ? "no key in it" : "a key";
        };
        std::error_code vault_error;
        LOG_INFO("Home screen: SteamGridDB keys on the card: steamgriddb.txt {}, sphaira's config.ini {}, tico's accounts.jsonc {}, "
                 "tico's accounts.ini {}{}",
            txt.empty() ? "no file" : "read", state(sphaira, ini_value(sphaira, "steamgriddb", "api_key")),
            state(tico, json_value(tico, "steamgriddb_api_key")), state(tico_ini, ini_value(tico_ini, "", "steamgriddb_api_key")),
            fs::exists("sdmc:/tico/tico.vault", vault_error) || fs::exists("sdmc:/tico/config/tico.vault", vault_error)
                ? " (tico's vault is encrypted: its keys cannot be read)"
                : "");
        return found;
    }

    void set_preference(const std::string &key, const std::string &value) override {
        if (key == "home-layout") {
            m_writer.run([value] {
                if (!renderer::replace_file(HOME_LAYOUT, { { value.data(), value.size() } }))
                    LOG_WARN("Home screen: the order of the icons could not be saved ({})", HOME_LAYOUT);
            });
            return;
        }
        std::string *setting = key == "library-sort" ? &m_emuenv.cfg.switch_library_sort
            : key == "store-sort"                    ? &m_emuenv.cfg.switch_store_sort
            : key == "store-kind"                    ? &m_emuenv.cfg.switch_store_kind
            : key == "store-unreleased"              ? &m_emuenv.cfg.switch_store_unreleased
            : key == "offers-seen"                   ? &m_emuenv.cfg.switch_offers_seen
            : key == "support-asked"                 ? &m_emuenv.cfg.switch_support_asked
            : key == "lossless-notice"               ? &m_emuenv.cfg.switch_lossless_notice
            : key == "update-seen"                   ? &m_emuenv.cfg.switch_update_seen
            : key == "xenosphere-seen"               ? &m_emuenv.cfg.switch_xenosphere_seen
            : key == "steamgriddb-key"               ? &m_emuenv.cfg.switch_steamgriddb_key
                                                     : nullptr;
        if (setting && *setting != value) {
            *setting = value;
            config::serialize_config(m_emuenv.cfg, m_emuenv.config_path);
        }
    }

    vfe::LosslessFile lossless_file() override {
        namespace file = renderer::lsfg_file;
        return !file::exists(file::OWN_PATH) ? vfe::LosslessFile::none
            : file::exists(file::SHARED_PATH) ? vfe::LosslessFile::both
                                              : vfe::LosslessFile::own;
    }

    bool delete_own_lossless() override {
        const bool deleted = renderer::lsfg_file::delete_own();
        LOG_INFO("Home screen: {} {}", renderer::lsfg_file::OWN_PATH, deleted ? "deleted, the shared one is used" : "could not be deleted");
        return deleted;
    }

    bool share_lossless() override {
        const bool moved = renderer::lsfg_file::share();
        if (moved)
            LOG_INFO("Home screen: Lossless.dll moved to {}", renderer::lsfg_file::SHARED_PATH);
        else
            LOG_WARN("Home screen: Lossless.dll could not be moved to {}", renderer::lsfg_file::SHARED_PATH);
        return moved;
    }

    vfe::BringOver find_vita3k_nx() override {
        const BringOverPlan plan = vita3k_nx_plan(m_emuenv.vita_fs_path);
        vfe::BringOver out;
        int games = 0;
        for (const BringOverTitle &t : plan.titles) {
            vfe::BringOverTitle title;
            title.title_id = t.id;
            title.name = t.sfo_dir.empty() ? t.id : param_sfo_name(t.sfo_dir, m_emuenv.cfg.sys_lang, t.id);
            std::error_code ec;
            if (!t.sfo_dir.empty() && fs::is_regular_file(t.sfo_dir / "sce_sys/icon0.png", ec))
                title.icon = (t.sfo_dir / "sce_sys/icon0.png").string();
            title.game = t.game;
            title.update = t.update;
            title.addons = t.addons;
            title.save = t.save;
            title.licences = t.licences;
            title.trophies = t.trophies;
            games += t.game ? 1 : 0;
            out.titles.push_back(title);
        }
        out.data = plan.data + plan.loose_trophies;
        out.firmware = plan.firmware;
        out.compiler = plan.compiler;
        if (out.any())
            LOG_INFO("Home screen: Vita3K-nx has {} titles Vista lacks something of ({} games), {} ux0:data folders, {} loose trophy sets{}{}",
                plan.titles.size(), games, plan.data, plan.loose_trophies, plan.firmware ? ", the system software" : "",
                plan.compiler ? ", the shader compiler" : "");
        return out;
    }

    bool default_settings(vfe::SettingsScope &scope) override {
        Config defaults; // Vita3K's (config.h)...
        switch_vista_defaults(defaults); // ...and Vista's own
        config::set_current_config(defaults, m_emuenv.config_path, {});
        for (vfe::SettingsPage &page : scope.pages)
            for (vfe::Setting &setting : page.settings) {
                if (setting.text || setting.action || setting.choices.empty() || vfe::default_kept(setting.key))
                    continue;
                std::string value = current_value(defaults.current_config, setting.key);
                if (value.empty())
                    value = global_value(defaults, setting.key);
                setting.value = vfe::choice_index(setting, value);
            }
        LOG_INFO("Home screen: default settings restored (saved when Settings closes)");
        return true;
    }

    void reset_settings(const std::string &title_id) override {
        m_writer.wait(); // a save still going to the card
        config::delete_custom_config(m_emuenv.config_path, app_path_of(title_id));
        LOG_INFO("Home screen: {} follows the global settings again", title_id);
    }

private:
    // An online ID of up to 16 letters, digits, '-' or '_' (others are dropped;
    // PSN asked for 3 at least, games do not care).
    void rename_user(const std::string &wanted) {
        std::string name;
        for (const char c : wanted)
            if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_')
                name += c;
        if (name.size() > 16)
            name.resize(16);
        auto &users = m_emuenv.app.user_list.users;
        const auto it = users.find(m_emuenv.io.user_id);
        if (name.empty() || it == users.end() || it->second.name == name) {
            if (name.empty())
                LOG_WARN("Home screen: '{}' has no letters or digits an online ID can use", wanted);
            return;
        }
        it->second.name = name;
        app::save_user(m_emuenv, it->first);
        m_emuenv.io.user_name = name;
        LOG_INFO("Home screen: the online ID is {} now", name);
    }

    // Installed Vita themes: their home screen pictures as wallpapers (a theme
    // with several pages: its name, then "2", "3"...), their music as music.
    void add_vita_theme_choices(std::vector<vfe::SettingsPage> &pages) {
        const std::vector<VitaThemeFiles> &themes = vita_themes();
        m_vita_theme_value.clear();
        if (themes.empty()) {
            // No Vita theme to choose: no row for them (the Store's Themes stay).
            for (vfe::SettingsPage &page : pages)
                std::erase_if(page.settings, [](const vfe::Setting &s) { return s.key == "switch-home-vita-theme"; });
            return;
        }
        // The Vita theme row: a whole theme at once ("<first picture>\n<music>",
        // which the Wallpaper and Music rows take); the one in use is the one the
        // wallpaper is from.
        std::vector<vfe::SettingChoice> pictures, songs, whole;
        for (const VitaThemeFiles &theme : themes) {
            for (size_t i = 0; i < theme.backgrounds.size(); i++)
                pictures.push_back({ i == 0 ? theme.title : theme.title + " " + std::to_string(i + 1), theme.backgrounds[i] });
            if (!theme.music.empty())
                songs.push_back({ theme.title, theme.music });
            const std::string value = vita_theme_value(theme);
            whole.push_back({ theme.title, value });
            if (std::find(theme.backgrounds.begin(), theme.backgrounds.end(), m_emuenv.cfg.switch_home_wallpaper) != theme.backgrounds.end()
                || (theme.backgrounds.empty() && !theme.music.empty() && theme.music == m_emuenv.cfg.switch_home_music_file))
                m_vita_theme_value = value;
        }
        for (vfe::SettingsPage &page : pages)
            for (vfe::Setting &setting : page.settings)
                if (setting.key == "switch-home-vita-theme")
                    setting.choices.insert(setting.choices.end(), whole.begin(), whole.end());
        LOG_INFO("Home screen: {} Vita themes ({} pictures, {} songs)", themes.size(), pictures.size(), songs.size());
        for (vfe::SettingsPage &page : pages)
            for (vfe::Setting &setting : page.settings) {
                if (setting.key == "switch-home-wallpaper")
                    setting.choices.insert(setting.choices.end(), pictures.begin(), pictures.end());
                else if (setting.key == "switch-home-music")
                    setting.choices.insert(setting.choices.end(), songs.begin(), songs.end());
            }
    }

    // The Music row with the player's songs (music/home): "Your songs" plays them all
    // shuffled, each by name plays that one, and Vista's music is a choice of its own
    // ("vista"); then the themes' music (add_vita_theme_choices), and Off last.
    static void add_music_choices(std::vector<vfe::SettingsPage> &pages) {
        const std::vector<std::string> files = switch_music_files(0);
        for (vfe::SettingsPage &page : pages)
            for (vfe::Setting &setting : page.settings) {
                if (setting.key != "switch-home-music")
                    continue;
                std::vector<vfe::SettingChoice> mine, rest;
                vfe::SettingChoice off{ "Off", "false" };
                for (const vfe::SettingChoice &choice : setting.choices) {
                    if (choice.value == "false")
                        off = choice;
                    else if (choice.value != "true")
                        rest.push_back(choice); // a theme's music
                }
                if (files.empty()) {
                    mine.push_back({ "Vista's music", "true" });
                } else {
                    mine.push_back({ "Your songs", "true" });
                    std::vector<std::string> sorted = files;
                    std::sort(sorted.begin(), sorted.end());
                    for (const std::string &file : sorted)
                        mine.push_back({ fs::path(file).stem().string(), file });
                    mine.push_back({ "Vista's music", "vista" });
                }
                mine.insert(mine.end(), rest.begin(), rest.end());
                mine.push_back(off);
                setting.choices = std::move(mine);
            }
    }

    // Pictures in the wallpapers folder join the built-in wallpapers.
    static void add_wallpaper_files(std::vector<vfe::SettingsPage> &pages, const std::string &chosen) {
        std::vector<fs::path> files;
        std::error_code error;
        for (fs::directory_iterator it(VITA3K_SWITCH_SD_DIR "wallpapers", error), end; !error && it != end; it.increment(error)) {
            std::string extension = it->path().extension().string();
            std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (it->is_regular_file(error) && !it->path().filename().string().starts_with("._")
                && (extension == ".png" || extension == ".jpg" || extension == ".jpeg"))
                files.push_back(it->path());
        }
        std::sort(files.begin(), files.end());
        std::vector<vfe::SettingChoice> choices;
        for (const fs::path &file : files)
            choices.push_back({ file.stem().string(), file.string() });
        // The console's own screenshots on the card, the newest first: any
        // picture on the Switch can become the wallpaper.
        for (const auto &[label, path] : album_screenshots(40))
            choices.push_back({ label, path });
        // The one that is chosen, when it is an older screenshot: missing here, it would be given up for the first choice.
        if (chosen.starts_with("sdmc:/Nintendo/") && fs::is_regular_file(chosen, error)
            && std::none_of(choices.begin(), choices.end(), [&](const vfe::SettingChoice &choice) { return choice.value == chosen; }))
            choices.push_back({ fs::path(chosen).stem().string(), chosen });
        for (vfe::SettingsPage &page : pages)
            for (vfe::Setting &setting : page.settings)
                if (setting.key == "switch-home-wallpaper")
                    setting.choices.insert(setting.choices.end(), choices.begin(), choices.end());
    }

    // sdmc:/Nintendo/Album/YYYY/MM/DD/YYYYMMDDHHMMSSii-<id>.jpg, newest first
    // (only the folders needed are read), as "Screenshot, Nov 24 10:43 PM".
    static std::vector<std::pair<std::string, std::string>> album_screenshots(size_t most) {
        std::vector<std::pair<std::string, std::string>> out;
        const auto numbered = [](const fs::path &dir) {
            std::vector<fs::path> list;
            std::error_code error;
            for (fs::directory_iterator it(dir, error), end; !error && it != end; it.increment(error)) {
                const std::string name = it->path().filename().string();
                if (it->is_directory(error) && !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c) { return std::isdigit(c); }))
                    list.push_back(it->path());
            }
            std::sort(list.rbegin(), list.rend());
            return list;
        };
        static const char *const MONTHS[] = { "Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec" };
        for (const fs::path &year : numbered("sdmc:/Nintendo/Album"))
            for (const fs::path &month : numbered(year))
                for (const fs::path &day : numbered(month)) {
                    std::vector<fs::path> shots;
                    std::error_code error;
                    for (fs::directory_iterator it(day, error), end; !error && it != end; it.increment(error)) {
                        std::string extension = it->path().extension().string();
                        std::transform(extension.begin(), extension.end(), extension.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (extension == ".jpg" && it->path().filename().string().size() >= 14)
                            shots.push_back(it->path());
                    }
                    std::sort(shots.rbegin(), shots.rend());
                    for (const fs::path &shot : shots) {
                        const std::string n = shot.filename().string();
                        const int mo = std::atoi(n.substr(4, 2).c_str()), d = std::atoi(n.substr(6, 2).c_str());
                        const int h = std::atoi(n.substr(8, 2).c_str()), mi = std::atoi(n.substr(10, 2).c_str());
                        std::string label = "Screenshot";
                        if (mo >= 1 && mo <= 12)
                            label = fmt::format("Screenshot, {} {} {}:{:02} {}", MONTHS[mo - 1], d, h % 12 == 0 ? 12 : h % 12, mi, h < 12 ? "AM" : "PM");
                        out.emplace_back(label, shot.string());
                        if (out.size() >= most)
                            return out;
                    }
                }
        return out;
    }

    std::string app_path_of(const std::string &title_id) const {
        const auto it = m_app_paths.find(title_id);
        return it == m_app_paths.end() ? title_id : it->second;
    }

    SwitchFrameHost &m_frame;
    EmuEnvState &m_emuenv;
    std::map<std::string, std::string> m_app_paths;
    BackgroundWriter m_writer;
    std::unique_ptr<LibraryWorker> m_library;
    std::unique_ptr<ExplorerWorker> m_explorer;
    std::unique_ptr<StoreWorker> m_store;
    std::unique_ptr<ThemeWorker> m_themes;
    std::unique_ptr<PatchWorker> m_patches;
    bool m_store_job = false; // the running job is the Store's download
    bool m_theme_job = false; // ...or a theme's
    bool m_patch_job = false; // ...or a patch's
    bool m_theme_delete = false; // the Library worker is deleting a Vita theme
    std::optional<std::vector<VitaThemeFiles>> m_vita_themes;
    std::string m_vita_theme_value; // the Vita theme row's current choice (add_vita_theme_choices)
    PadState m_pad{};
    // trace_lifecycle's state: the last frame's tick, focus and dock mode.
    uint64_t m_last_poll_tick = 0;
    int m_last_focus = -1;
    int m_last_mode = -1;
    bool m_psm = false;
    UiAudioOut m_audio;
    // Software Update: the check at the start (and when its page opens), what it
    // found, and the update while it installs.
    switch_update::Checker m_update_checker;
    switch_update::Updater m_updater;
    switch_update::Status m_update_status;
    vfe::SoftwareUpdate m_update_info;
    bool m_update_sent = false;
    int m_vita_layout = -1; // -1: not asked yet
};

struct LastSession {
    std::string title_id;
    int code = 0;
    bool present = false;
};

// How the last game ended (run_game's caller writes it before restarting here).
LastSession take_last_session() {
    LastSession last;
    if (FILE *f = std::fopen(SWITCH32_LAST_SESSION_PATH, "r")) {
        char title[32] = {};
        last.present = std::fscanf(f, "%31s %d", title, &last.code) == 2;
        last.title_id = title;
        std::fclose(f);
        std::remove(SWITCH32_LAST_SESSION_PATH);
    }
    return last;
}

enum class HomeOutcome { launch, install, installed, exit, restart, unavailable };

// Written before an install from the home screen, so the next start opens on the Library.
#define SWITCH32_HOME_LIBRARY_PATH VITA3K_SWITCH_SD_DIR "home_library.txt"
// The same after an install from the Store: the next start opens on the Store.
#define SWITCH32_HOME_STORE_PATH VITA3K_SWITCH_SD_DIR "home_store.txt"

// The installer's reports, as the install screen shows them: an item per
// thing to install, its steps as phases, and its "OK" / "FAILED: ..." notes as
// rows of outcomes.
class ScreenInstallerUI final : public SwitchInstallerUI {
public:
    explicit ScreenInstallerUI(vfe::InstallReport &report)
        : m_report(report) {}

    void item(const std::string &kind, const std::string &title, const std::string &detail,
        const std::vector<std::string> &icons) override {
        LOG_INFO("[installer] {}: {} ({})", kind, title, detail);
        m_kind = kind;
        m_title = title;
        m_detail = detail;
        m_report.begin(kind, title, detail, icons);
    }

    void step(const std::string &label) override {
        LOG_INFO("[installer] {}", label);
        m_report.phase(label);
    }

    void progress(int pct) override { m_report.progress(static_cast<float>(pct) / 100.f); }

    void note(const std::string &line) override {
        LOG_WARN("[installer] {}", line);
        if (line.starts_with("Nothing to install.")) {
            m_nothing = tidy(line.substr(19));
            return;
        }
        if (line.starts_with("OK")) {
            std::string rest = trim(line.substr(2));
            std::string name = m_title, text = m_kind == "License" ? "License added" : "Installed";
            if (rest.starts_with("(") && rest.ends_with(")"))
                text = "Version " + rest.substr(1, rest.size() - 2) + " installed";
            else if (!rest.empty() && rest != m_detail) {
                // An archive names each content it installed: "Title [gp]".
                const size_t bracket = rest.rfind(" [");
                if (bracket != std::string::npos && rest.ends_with("]")) {
                    const std::string category = rest.substr(bracket + 2, rest.size() - bracket - 3);
                    rest.erase(bracket);
                    text = category.contains("gp") ? "Update installed" : category == "ac" ? "Add-on installed" : "Installed";
                }
                name = rest;
            }
            add(vfe::Outcome::installed, name, text);
        } else if (line.starts_with("Nothing to do:")) {
            add(vfe::Outcome::skipped, m_title, "Already installed");
        } else if (line == SWITCH_INSTALL_VITAMIN_NOTE) {
            m_vitamin++;
            add(vfe::Outcome::failed, m_title, "A Vitamin dump, which Vista can't run");
        } else if (line.starts_with("FAILED")) {
            add(vfe::Outcome::failed, m_title, tidy(line.substr(6)));
        } else if (line.starts_with("ERROR:")) {
            add(vfe::Outcome::failed, m_title, tidy(line.substr(6)));
        } else if (line.starts_with("SKIPPED:")) {
            add(vfe::Outcome::skipped, m_title, tidy(line.substr(8)));
        } else {
            add(vfe::Outcome::info, {}, tidy(line));
        }
    }

    void done(const std::string &summary) override {
        LOG_INFO("[installer] {}", summary);
        m_done = true;
        std::string text = summary;
        for (const char *lead : { "Done. ", "Failed. " })
            if (text.starts_with(lead))
                text.erase(0, std::strlen(lead));
        text = tidy(text);
        if (m_installed == 0 && m_problems == 0) {
            m_report.finish("Nothing to install", m_nothing.empty() ? text : m_nothing, false);
        } else if (m_problems == 0) {
            m_report.finish("Installation complete", text, true);
        } else if (m_installed > 0) {
            m_report.finish("Partly installed", text, false);
        } else if (m_vitamin == m_problems) {
            m_report.finish("Nothing was installed",
                "Vitamin dumps don't run in Vista or Vita3K. Dump the game again on a Vita with NoNpDrm or FAGDec.", false);
        } else {
            m_report.finish("Nothing was installed", "The reasons are below. The details are in sdmc:/switch/vista/vista.log.", false);
        }
    }

    bool confirm(const std::string &prompt, const char *yes_label, const char *no_label) override {
        LOG_INFO("[installer] asks: {}", prompt);
        const bool yes = m_report.ask(prompt, yes_label, no_label);
        LOG_INFO("[installer] answer: {}", yes ? yes_label : no_label);
        return yes;
    }

    // The installer always ends on its summary; this covers a way out without one.
    void ensure_done() {
        if (!m_done)
            done("The installer stopped. The details are in sdmc:/switch/vista/vista.log.");
    }

private:
    static std::string trim(std::string text) {
        while (!text.empty() && (text.front() == ' ' || text.front() == ':' || text.front() == '-'))
            text.erase(0, 1);
        while (!text.empty() && (text.back() == ' ' || text.back() == '\n'))
            text.pop_back();
        return text;
    }
    // "(decryption error - see the log)" -> "Decryption error - see vista.log"
    static std::string tidy(std::string text) {
        text = trim(text);
        if (text.starts_with("(") && text.ends_with(")"))
            text = text.substr(1, text.size() - 2);
        for (size_t at; (at = text.find("see the log")) != std::string::npos;)
            text.replace(at, 11, "see vista.log");
        if (!text.empty() && text[0] >= 'a' && text[0] <= 'z')
            text[0] = static_cast<char>(text[0] - 'a' + 'A');
        return text;
    }
    void add(vfe::Outcome outcome, const std::string &name, const std::string &text) {
        if (outcome == vfe::Outcome::installed)
            m_installed++;
        else if (outcome != vfe::Outcome::info)
            m_problems++;
        m_report.result(outcome, name, text);
    }

    vfe::InstallReport &m_report;
    std::string m_kind, m_title, m_detail, m_nothing;
    int m_installed = 0, m_problems = 0, m_vitamin = 0;
    bool m_done = false;
};

struct InstallJob {
    EmuEnvState *emuenv;
    ScreenInstallerUI *ui;
};

void *install_thread(void *argument) {
    InstallJob &job = *static_cast<InstallJob *>(argument);
    try {
        run_switch_installer(*job.emuenv, *job.ui);
    } catch (const std::exception &error) {
        LOG_ERROR("Installer stopped: {}", error.what());
    }
    job.ui->ensure_done();
    if (auto logger = spdlog::default_logger())
        logger->flush();
    return nullptr;
}

// The shader compiler from the PIB Configuration Tool's release: downloaded,
// checked against its pinned SHA-256, unpacked from the tool's eboot.bin
// (checked again) and put in ur0:data, reported on the install screen.
struct DownloadJob {
    EmuEnvState *emuenv;
    vfe::InstallReport *report;
};

void *download_thread(void *argument) {
    DownloadJob &job = *static_cast<DownloadJob *>(argument);
    vfe::InstallReport &report = *job.report;
    report.begin("System", "Shader compiler", switch_download::SHADER_COMPILER_SOURCE, {});
    std::string error;
    const bool ok = install_shader_compiler(
        job.emuenv->vita_fs_path, [&](const char *phase) { report.phase(phase); }, [&](float done) { report.progress(done); return true; }, error);
    if (ok) {
        report.result(vfe::Outcome::installed, "Shader compiler", "Installed in ur0:data");
        report.finish("Installation complete", "Homebrew made with vitaGL can compile its shaders now.", true);
    } else {
        report.result(vfe::Outcome::failed, "Shader compiler", error);
        report.finish("Nothing was installed", "The reason is below. You can try again from the Library.", false);
    }
    if (auto logger = spdlog::default_logger())
        logger->flush();
    return nullptr;
}

bool download_with_screen(vfe::Host &host, const vfe::Options &options, EmuEnvState &emuenv) {
    vfe::InstallReport report;
    DownloadJob job{ &emuenv, &report };
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 0x100000);
    pthread_t thread;
    const int error = pthread_create(&thread, &attributes, download_thread, &job);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        LOG_ERROR("Shader compiler: no thread for the download ({})", error);
        return false;
    }
    vfe::show_install(host, options, report);
    pthread_join(thread, nullptr);
    return true;
}

// Vita3K-nx's games, saved data and the rest, moved into Vista on the install
// screen: a row for each kind that came over (switch_bring_over.cpp).
struct BringOverJob {
    EmuEnvState *emuenv;
    vfe::InstallReport *report;
    BringOverChoice choice;
    std::string icon; // Vita3K-nx's
};

void *bring_over_thread(void *argument) {
    const SwitchStayAwake awake;
    BringOverJob &job = *static_cast<BringOverJob *>(argument);
    vfe::InstallReport &report = *job.report;
    report.begin("Vita3K-nx", "Your games and saved data", "sdmc:/switch/vita3k", { job.icon });
    report.phase("Moving");
    const BringOverCounts c = vita3k_nx_move(job.emuenv->vita_fs_path, job.choice,
        [&](BringOverPhase phase) { report.phase(phase == BringOverPhase::copying_system ? "Copying the system software" : "Moving"); });
    const auto row = [&](const char *name, int count) {
        if (count > 0)
            report.result(vfe::Outcome::installed, name, std::to_string(count));
    };
    if (c.firmware)
        report.result(vfe::Outcome::installed, "System software", c.copied ? "Copied" : "");
    if (c.compiler)
        report.result(vfe::Outcome::installed, "Shader compiler", c.copied ? "Copied" : "");
    row("Games", c.games);
    row("Updates", c.updates);
    row("Add-ons", c.addons);
    row("Licences", c.licences);
    row("Saved data", c.saves);
    row("Trophies", c.trophies);
    row("Game data", c.data);
    if (c.failed > 0)
        report.result(vfe::Outcome::failed, "Not moved", std::to_string(c.failed));
    if (!c.any() && c.failed == 0)
        report.finish("Nothing to bring over", "Vita3K-nx has nothing that Vista does not have already.", true);
    else if (c.failed > 0)
        report.finish("Partly moved", "The reasons are below. The details are in sdmc:/switch/vista/vista.log.", false);
    else if (!job.choice.left.empty() || !job.choice.data)
        report.finish("Moved to Vista", "What you did not choose stays in Vita3K-nx, with its own settings, covers and caches.", true);
    else
        report.finish("Moved to Vista", "Vita3K-nx's own settings, covers and caches stay in its folder.", true);
    if (auto logger = spdlog::default_logger())
        logger->flush();
    return nullptr;
}

bool bring_over_with_screen(vfe::Host &host, const vfe::Options &options, EmuEnvState &emuenv, const std::vector<std::string> &left) {
    vfe::InstallReport report;
    BringOverJob job{ &emuenv, &report };
    for (const std::string &key : left) {
        if (key == vfe::BRING_OVER_DATA)
            job.choice.data = false;
        else if (key == vfe::BRING_OVER_FIRMWARE)
            job.choice.firmware = false;
        else if (key == vfe::BRING_OVER_COMPILER)
            job.choice.compiler = false;
        else
            job.choice.left.insert(key);
    }
    job.icon = options.setup_icons + "/vita3k-nx.jpg";
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    pthread_attr_setstacksize(&attributes, 0x100000);
    pthread_t thread;
    const int error = pthread_create(&thread, &attributes, bring_over_thread, &job);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        LOG_ERROR("Bring over: no thread for the move ({})", error);
        return false;
    }
    vfe::show_install(host, options, report);
    pthread_join(thread, nullptr);
    return true;
}

// Installs on a thread of its own while the install screen draws on this one.
// False when the thread cannot start (the caller installs without the screen).
bool install_with_screen(vfe::Host &host, const vfe::Options &options, EmuEnvState &emuenv) {
    vfe::InstallReport report;
    ScreenInstallerUI ui(report);
    InstallJob job{ &emuenv, &ui };
    pthread_attr_t attributes;
    pthread_attr_init(&attributes);
    // As much stack as the main thread, which ran the installer before.
    pthread_attr_setstacksize(&attributes, 0x400000);
    pthread_t thread;
    const int error = pthread_create(&thread, &attributes, install_thread, &job);
    pthread_attr_destroy(&attributes);
    if (error != 0) {
        LOG_ERROR("Installer: no thread for it ({}), installing without the install screen", error);
        return false;
    }
    SWITCH32_BOOT_NOTE("home: installing on the install screen");
    vfe::show_install(host, options, report);
    pthread_join(thread, nullptr);
    return true;
}

// The home screen: the games as bubbles and their LiveAreas. The choice comes
// back in `title_id`. Everything it made on the GPU is gone when it returns.
HomeOutcome run_home_screen(EmuEnvState &emuenv, std::string &title_id) {
    std::vector<vfe::AppInfo> apps;
    std::map<std::string, std::string> app_paths, app_versions;
    for (const app::AppEntry &entry : app::get_apps(emuenv)) {
        vfe::AppInfo app;
        const std::string path = entry.path.empty() ? entry.title_id : entry.path;
        app.title_id = entry.title_id;
        app.own_title = entry.title.empty() ? entry.title_id : entry.title;
        app.title = chosen_name(entry.title_id);
        if (app.title.empty())
            app.title = app.own_title;
        app.version = entry.app_ver;
        app.app_dir = (emuenv.vita_fs_path / "ux0" / "app" / path).string();
        app.icon = chosen_icon(entry.title_id);
        app.own_settings = config::has_custom_config(emuenv.config_path, path);
        app_paths[entry.title_id] = path;
        app_versions[entry.title_id] = entry.app_ver;
        apps.push_back(std::move(app));
    }

    vfe::Options options;
    options.install_dir = VITA3K_SWITCH_SD_DIR "install";
    options.cache_dir = VITA3K_SWITCH_SD_DIR "cache/home";
    // The sounds made with the app (data/home), for a first start with them at once.
    options.sounds_file = (emuenv.static_assets_path / "data/home/sounds.bin").string();
    options.app_icon = (emuenv.static_assets_path / "data/home/icon.jpg").string();
    options.xenosphere_icon = (emuenv.static_assets_path / "data/home/xenosphere.png").string();
    options.setup_icons = (emuenv.static_assets_path / "data/home/setup").string();
    options.support_qr = (emuenv.static_assets_path / "data/home/kofi-qr.png").string();
    options.discord_qr = (emuenv.static_assets_path / "data/home/discord-qr.png").string();
    options.discord_icon = (emuenv.static_assets_path / "data/home/discord.png").string();
    options.lang_dirs = { (emuenv.static_assets_path / "data/home/lang").string(), (emuenv.static_assets_path / "data/store/lang").string() };
    // Back from an install: the Library again.
    if (FILE *f = std::fopen(SWITCH32_HOME_LIBRARY_PATH, "r")) {
        std::fclose(f);
        std::remove(SWITCH32_HOME_LIBRARY_PATH);
        options.open_library = true;
    }
    if (FILE *f = std::fopen(SWITCH32_HOME_STORE_PATH, "r")) {
        char line[2048] = {};
        if (std::fgets(line, sizeof(line), f)) {
            options.store_theme = line;
            while (!options.store_theme.empty() && (options.store_theme.back() == '\n' || options.store_theme.back() == '\r'))
                options.store_theme.pop_back();
        }
        std::fclose(f);
        std::remove(SWITCH32_HOME_STORE_PATH);
        options.open_store = true;
    }
    {
        std::error_code error;
        const fs::path vs0 = emuenv.vita_fs_path / "vs0";
        if (fs::is_directory(vs0 / "app", error))
            options.system_dir = vs0.string();
    }
    const LastSession last = take_last_session();
    if (last.present) {
        options.focus_title_id = last.title_id;
        if (last.code != 0) {
            std::string name = last.title_id;
            for (const vfe::AppInfo &app : apps)
                if (app.title_id == last.title_id)
                    name = app.title;
            options.notice = name + " closed because of an error. The details are in " VITA3K_SWITCH_SD_DIR "vista.log.";
        }
    }

    // The Vita's own font when the firmware fonts are installed, then the
    // Switch's system fonts for everything else.
    const fs::path pvf = emuenv.vita_fs_path / "sa0" / "data" / "font" / "pvf";
    const auto add_file = [](std::vector<vfe::FontSource> &list, const fs::path &path) {
        std::error_code error;
        if (fs::exists(path, error))
            list.push_back({ path.string() });
    };
    add_file(options.regular_fonts, pvf / "ltn0.pvf");
    add_file(options.bold_fonts, pvf / "ltn4.pvf");
    const bool pl = R_SUCCEEDED(plInitialize(PlServiceType_User));
    const auto add_shared = [pl](std::vector<vfe::FontSource> &list, PlSharedFontType type) {
        PlFontData font{};
        if (pl && R_SUCCEEDED(plGetSharedFontByType(&font, type)) && font.address && font.size)
            list.push_back({ {}, static_cast<const uint8_t *>(font.address), font.size });
    };
    add_shared(options.regular_fonts, PlSharedFontType_Standard);
    add_file(options.regular_fonts, pvf / "jpn0.pvf");
    add_shared(options.regular_fonts, PlSharedFontType_ChineseSimplified);
    add_shared(options.regular_fonts, PlSharedFontType_ChineseTraditional);
    add_shared(options.regular_fonts, PlSharedFontType_KO);

    HomeOutcome outcome = HomeOutcome::unavailable;
    {
        SwitchFrameHost frame(nwindowGetDefault());
#ifndef __SWITCH2__
        frame.follow_docking();
#endif
        if (frame.initialize_for_backend(renderer::Backend::OpenGL, "OpenGL", false, false) && frame.make_current()
            && vfe::load_gl([](const char *name) { return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(eglGetProcAddress(name))); })) {
            frame.set_vsync(true);
            SwitchHomeHost host(frame, emuenv, std::move(app_paths), app_versions);
            SWITCH32_BOOT_NOTE("home: %d games", static_cast<int>(apps.size()));
            // Closed from the HOME menu, a program ends where it is. With the lock, appletMainLoop() says so first and
            // what was changed in Settings is saved.
            appletLockExit();
            const vfe::Result result = vfe::run(host, apps, options);
            host.finish_saving();
            appletUnlockExit();
            switch (result.action) {
            case vfe::Action::launch:
                title_id = result.title_id;
                outcome = HomeOutcome::launch;
                break;
            case vfe::Action::install:
                if (std::vector<std::string> left; vfe::parse_bring_over_path(result.install_path, left)) {
                    // Back on the games after (setup's end or Settings): what came
                    // over shows there, not in the Library's install list.
                    bring_over_with_screen(host, options, emuenv, left);
                    // System software downloaded during setup, when none came over.
                    if (!host.system_software_installed() && host.system_software_waiting())
                        install_with_screen(host, options, emuenv);
                    outcome = HomeOutcome::installed;
                    break;
                }
                if (result.install_path == SWITCH32_DOWNLOAD_SHADER_COMPILER) {
                    if (FILE *f = std::fopen(SWITCH32_HOME_LIBRARY_PATH, "w"))
                        std::fclose(f);
                    download_with_screen(host, options, emuenv);
                    outcome = HomeOutcome::installed;
                    break;
                }
                if (!result.install_path.empty()) {
                    // run_switch_installer installs just this file or folder (and its licence beside it).
                    if (FILE *f = std::fopen(VITA3K_SWITCH_SD_DIR "install_target.txt", "w")) {
                        std::fprintf(f, "%s\n", result.install_path.c_str());
                        std::fclose(f);
                    }
                }
                if (!result.install_zrif.empty()) {
                    if (FILE *f = std::fopen(VITA3K_SWITCH_SD_DIR "install_zrif.txt", "w")) {
                        std::fprintf(f, "%s\n", result.install_zrif.c_str());
                        std::fclose(f);
                    }
                }
                // Back to the Store or the Library after; setup's end (the system
                // software it downloaded) goes back to the games.
                if (!result.from_setup)
                    if (FILE *f = std::fopen(result.from_store ? SWITCH32_HOME_STORE_PATH : SWITCH32_HOME_LIBRARY_PATH, "w")) {
                        // A theme's install: its page again after (with what puts it on).
                        if (result.from_store && !result.store_theme.empty())
                            std::fprintf(f, "%s\n", result.store_theme.c_str());
                        std::fclose(f);
                    }
                outcome = install_with_screen(host, options, emuenv) ? HomeOutcome::installed : HomeOutcome::install;
                break;
            case vfe::Action::exit:
                outcome = HomeOutcome::exit;
                break;
            case vfe::Action::restart:
                outcome = HomeOutcome::restart;
                break;
            }
        } else {
            LOG_ERROR("Home screen: no OpenGL context, using the text menu");
        }
    }
    if (pl)
        plExit();
    return outcome;
}

} // namespace

// The home screen, and what it chose: a game starts in a fresh start of this
// program (SWITCH32_LAUNCH_REQUEST_PATH), so the game never shares the process
// with the home screen's OpenGL context or the memory it used.
std::string select_title_from_menu() {
    EmuEnvState *const emuenv = get_emuenv();
    if (!emuenv)
        return select_title_from_console();
    {
        std::string usb_err;
        if (!switch_storage::init(&usb_err))
            LOG_WARN("Storage: {}", usb_err);
    }
    std::string title_id;
    const HomeOutcome outcome = run_home_screen(*emuenv, title_id);
    // The install screen has installed already; the text menu's way has not.
    const bool outcome_needs_install = outcome == HomeOutcome::install;
    switch (outcome) {
    case HomeOutcome::launch: {
        switch_storage::shutdown();
        if (FILE *f = std::fopen(SWITCH32_LAUNCH_REQUEST_PATH, "w")) {
            std::fprintf(f, "%s\n", title_id.c_str());
            std::fclose(f);
            SWITCH32_BOOT_NOTE("home: starting %s in a fresh start", title_id.c_str());
            if (auto logger = spdlog::default_logger())
                logger->flush();
            vista_restart_program();
            // Still here: start it in this process after all.
            std::remove(SWITCH32_LAUNCH_REQUEST_PATH);
        }
        return title_id;
    }
    case HomeOutcome::install:
    case HomeOutcome::installed:
        if (outcome_needs_install) {
            SWITCH32_BOOT_NOTE("home: installing");
            run_switch_installer(*emuenv);
        }
        switch_storage::shutdown();
        if (auto logger = spdlog::default_logger())
            logger->flush();
        // A fresh start lists what was installed (and picks up a new firmware's fonts).
        vista_restart_program();
        app::init_apps_list(*emuenv);
        return select_title_from_menu();
    case HomeOutcome::exit:
        switch_storage::shutdown();
        return {};
    case HomeOutcome::restart:
        // Software Update downloaded a new Vista: the next start puts it in place.
        switch_storage::shutdown();
        SWITCH32_BOOT_NOTE("home: restarting into the new Vista");
        if (auto logger = spdlog::default_logger())
            logger->flush();
        vista_restart_program();
        g_start_through_loader = true;
        return {};
    case HomeOutcome::unavailable:
        switch_storage::shutdown();
        break;
    }
    return select_title_from_console();
}
#else
std::string select_title_from_menu() {
    return select_title_from_console();
}
#endif

// Poll the Switch touchscreen (libnx HID) and inject front-touch events into the
// guest. The minimal SDL3 Switch backend does not emit SDL_EVENT_FINGER, so we
// synthesize the SDL_TouchFingerEvents that Vita3K's touch layer expects: x/y are
// normalised to the 1280x720 panel and handle_touch_event maps them through the
// render viewport to the Vita's front touchscreen. (The guest must actually read
// touch, e.g. via libsystemgesture from the installed firmware.)

// Stick-driven pointer for games whose menus only answer the front
// touchscreen. Drawn in the overlay's 960x544 Vita-screen space, which is the
// same space the normalized touch coordinates address, so one position serves
// both. Three stacked ellipses keep it readable over any scene.
class PointerCursor : public ::overlay::overlay {
public:
    explicit PointerCursor(::overlay::color4f idle = { 1.f, 1.f, 1.f, 0.95f })
        : m_idle(idle) {
        visible = true;
        m_halo.back_color = { 0.f, 0.f, 0.f, 0.45f };
        m_body.back_color = m_idle;
        m_dot.back_color = { 0.f, 0.f, 0.f, 0.85f };
        m_halo.set_size(k_halo, k_halo);
        m_body.set_size(k_body, k_body);
        m_dot.set_size(k_dot, k_dot);
        set_position(0.5f, 0.5f);
    }

    void set_position(float nx, float ny) {
        const float px = nx * static_cast<float>(virtual_width);
        const float py = ny * static_cast<float>(virtual_height);
        centre(m_halo, px, py, k_halo);
        centre(m_body, px, py, k_body);
        centre(m_dot, px, py, k_dot);
    }

    void set_pressed(bool pressed) {
        if (pressed == m_pressed)
            return;
        m_pressed = pressed;
        m_body.back_color = pressed ? k_pressed : m_idle;
        m_body.refresh();
    }

    ::overlay::compiled_resource get_compiled() override {
        ::overlay::compiled_resource result;
        if (!visible)
            return result;
        result.add(m_halo.get_compiled());
        result.add(m_body.get_compiled());
        result.add(m_dot.get_compiled());
        return result;
    }

private:
    static constexpr uint16_t k_halo = 22;
    static constexpr uint16_t k_body = 14;
    static constexpr uint16_t k_dot = 5;
    static constexpr ::overlay::color4f k_pressed{ 0.25f, 0.72f, 1.f, 0.95f };
    ::overlay::color4f m_idle;

    static void centre(::overlay::ellipse &shape, float px, float py, uint16_t size) {
        shape.set_pos(static_cast<int16_t>(px - size / 2.0f),
            static_cast<int16_t>(py - size / 2.0f));
    }

    ::overlay::ellipse m_halo;
    ::overlay::ellipse m_body;
    ::overlay::ellipse m_dot;
    bool m_pressed = false;
};

// The front touchscreen's pointer (the left stick).
class VirtualMouseCursor final : public PointerCursor {};

// The finger on the rear touchpad that the right stick drags while ZL is held
// ("Right stick while ZL is held"): amber, as the back is not the screen. Its
// own type, so removing one cursor leaves the other.
class RearTouchCursor final : public PointerCursor {
public:
    RearTouchCursor()
        : PointerCursor({ 1.f, 0.72f, 0.25f, 0.95f }) {
        visible = false;
    }
};

struct VirtualMouseState {
    bool enabled = false;
    float x = 0.5f;
    float y = 0.5f;
    bool pressed = false;
    bool was_pressed = false;
    u64 last_poll_tick = 0;
    std::shared_ptr<VirtualMouseCursor> cursor;
#ifdef __SWITCH2__
    // Mouse mode (Switch 2): both detached Joy-Cons as a pointer (HID Nmouse).
    bool mouse_mode = false;
    bool mouse_available = false;
    bool nmouse_open = false;
    u64 last_sample = 0;
    u64 mouse_moved_tick = 0;

    ~VirtualMouseState() {
        if (nmouse_open)
            hidFinalizeNmouse();
    }
#endif

    // The left stick drives the pointer and is hidden from the game.
    bool uses_stick() const {
#ifdef __SWITCH2__
        return enabled && !mouse_mode;
#else
        return enabled;
#endif
    }

    // The quick menu's entry: 0 off, 1 the stick, 2 the Joy-Con mouse.
    int menu_mode() const {
#ifdef __SWITCH2__
        if (enabled && mouse_mode)
            return 2;
#endif
        return enabled ? 1 : 0;
    }

    // Well above the panel's own finger ids, which libnx numbers from zero.
    static constexpr uint32_t finger_id = 0x4000;

    // "Right stick while ZL is held": a finger on the rear touchpad. It goes down
    // in the middle when ZL is pressed, the right stick drags it (the game sees a
    // centred right stick meanwhile), and it lifts with ZL.
    bool rear_down = false;
    bool rear_was_down = false;
    float rear_x = 0.5f;
    float rear_y = 0.5f;
    std::shared_ptr<RearTouchCursor> rear_cursor;
    static constexpr uint32_t rear_finger_id = 0x4100;
};

#ifdef __SWITCH2__
// Mouse mode opens Nmouse for the merged pointer of both Joy-Cons (and a USB mouse), starting where the cursor is.
static void switch_set_mouse_mode(VirtualMouseState &vmouse, bool on) {
    if (on && !vmouse.nmouse_open) {
        const Result result = hidInitializeNmouse(nullptr, 0, 1280, 720, HidNmousePointerType_Default);
        vmouse.nmouse_open = R_SUCCEEDED(result);
        if (vmouse.nmouse_open) {
            hidSetMergedNmouseSourceTypes(HidNmouseType_JoyLeft | HidNmouseType_JoyRight | HidNmouseType_StandardMouse);
            HidNmouseHandle handle{};
            if (R_SUCCEEDED(hidGetMergedNmouseHandle(&handle)))
                hidSetNmousePointerPosition(handle, static_cast<s32>(vmouse.x * 1279.0f), static_cast<s32>(vmouse.y * 719.0f));
        } else {
            LOG_WARN("The Joy-Con mouse is unavailable (Nmouse {:#x})", result);
        }
    } else if (!on && vmouse.nmouse_open) {
        hidFinalizeNmouse();
        vmouse.nmouse_open = false;
    }
    vmouse.mouse_mode = on && vmouse.nmouse_open;
    vmouse.last_sample = 0;
    vmouse.mouse_moved_tick = 0;
    vmouse.pressed = false;
}

// Clicks with the triggers that aren't the Vita's L/R; they leave the game only while the mouse is in use (moved in
// the last 4 s, or a click held).
static void switch_poll_joycon_mouse(VirtualMouseState &vmouse, u64 &held, bool swap_shoulders) {
    const u64 click = swap_shoulders ? HidNpadButton_L | HidNpadButton_R : HidNpadButton_ZL | HidNpadButton_ZR;
    constexpr u64 in_use_ns = 4'000'000'000ull;
    HidNmouseHandle handle{};
    HidNmouseState state{};
    size_t total = 0;
    if (R_SUCCEEDED(hidGetMergedNmouseHandle(&handle)) && R_SUCCEEDED(hidGetNmouseStates(handle, &state, 1, &total))
        && total) {
        if (state.sampling_number != vmouse.last_sample) {
            const float x = std::clamp(static_cast<float>(state.x) / std::max(1, state.width - 1), 0.0f, 1.0f);
            const float y = std::clamp(static_cast<float>(state.y) / std::max(1, state.height - 1), 0.0f, 1.0f);
            // (only when the sensor tracked the movement: flag bit 1, clear for a Joy-Con in hand)
            if (vmouse.last_sample && (state.flags & BIT(1)) && (x != vmouse.x || y != vmouse.y))
                vmouse.mouse_moved_tick = armGetSystemTick();
            vmouse.last_sample = state.sampling_number;
            vmouse.x = x;
            vmouse.y = y;
        }
    }
    const bool recently_moved = vmouse.mouse_moved_tick
        && armTicksToNs(armGetSystemTick() - vmouse.mouse_moved_tick) < in_use_ns;
    vmouse.pressed = (held & click) != 0 && (recently_moved || vmouse.pressed);
    if (recently_moved || vmouse.pressed)
        held &= ~click;
}
#endif

#ifdef __SWITCH2__
// GameShare's guest, read once per frame by switch_poll_controller
static Nx2GameShareInput s_guest_input{};
static bool s_guest_connected = false;
static u64 s_guest_held_before = 0;
static uint64_t s_guest_motion_sampling = 0;
// The guest's finger on its own screen, a copy of this one
static constexpr uint32_t GUEST_FINGER_ID = 0x5000;
#endif

struct SwitchTouchTracker {
    std::array<uint32_t, 8> previous{};
    int previous_count = 0;

    void reset() {
        previous_count = 0;
    }
};

static void switch_poll_touch(EmuEnvState &emuenv, SwitchTouchTracker &tracker, bool accept_input,
    VirtualMouseState &vmouse) {
    static bool inited = false;
    if (!inited) {
        hidInitializeTouchScreen();
        inited = true;
    }

    HidTouchScreenState st{};
    int n = 0;
    if (accept_input && hidGetTouchScreenStates(&st, 1) > 0)
        n = std::min<int>(static_cast<int>(st.count), 8);

    // The Switch handheld touch panel reports in 1280x720 screen space.
    constexpr float kPanelW = 1280.0f;
    constexpr float kPanelH = 720.0f;

    uint32_t cur[8];
    int cur_n = 0;

    const auto inject = [&emuenv](SDL_EventType type, uint32_t finger_id, float x, float y) {
        SDL_TouchFingerEvent f{};
        f.type = type;
        f.touchID = 1; // any non-zero device id
        f.fingerID = static_cast<SDL_FingerID>(finger_id + 1); // avoid id 0
        f.x = x;
        f.y = y;
        f.pressure = 1.0f;
        handle_touch_event(emuenv.touch, f);
    };

    // Down/move for each active touch; track which finger ids are current.
    for (int i = 0; i < n; i++) {
        const uint32_t fid = st.touches[i].finger_id;
        const float x = static_cast<float>(st.touches[i].x) / kPanelW;
        const float y = static_cast<float>(st.touches[i].y) / kPanelH;
        bool was_down = false;
        for (int j = 0; j < tracker.previous_count; j++)
            if (tracker.previous[j] == fid) {
                was_down = true;
                break;
            }
        inject(was_down ? SDL_EVENT_FINGER_MOTION : SDL_EVENT_FINGER_DOWN, fid, x, y);
        cur[cur_n++] = fid;
    }
    // The pointer is one more finger, so a game that tracks touch ids sees a
    // press it cannot tell from a real one. Its id is reserved, so the
    // down/move/up bookkeeping below carries it without a special case.
    const bool pointer_down = vmouse.enabled && vmouse.pressed && accept_input;
    if (pointer_down && cur_n < 8) {
        inject(vmouse.was_pressed ? SDL_EVENT_FINGER_MOTION : SDL_EVENT_FINGER_DOWN,
            VirtualMouseState::finger_id, vmouse.x, vmouse.y);
        cur[cur_n++] = VirtualMouseState::finger_id;
    }
    vmouse.was_pressed = pointer_down;
    // The rear finger the right stick drags (the port is the back while ZL is held).
    const bool rear_down = vmouse.rear_down && accept_input;
    if (rear_down && cur_n < 8) {
        inject(vmouse.rear_was_down ? SDL_EVENT_FINGER_MOTION : SDL_EVENT_FINGER_DOWN,
            VirtualMouseState::rear_finger_id, vmouse.rear_x, vmouse.rear_y);
        cur[cur_n++] = VirtualMouseState::rear_finger_id;
    }
    vmouse.rear_was_down = rear_down;

#ifdef __SWITCH2__
    // GameShare's guest touches its own screen (this one's picture): one more finger
    if (accept_input && s_guest_connected && s_guest_input.touch_down && cur_n < 8) {
        bool was_down = false;
        for (int j = 0; j < tracker.previous_count; j++)
            was_down |= tracker.previous[j] == GUEST_FINGER_ID;
        inject(was_down ? SDL_EVENT_FINGER_MOTION : SDL_EVENT_FINGER_DOWN, GUEST_FINGER_ID,
            std::clamp(s_guest_input.touch_x / static_cast<float>(NX2_GAMESHARE_GUEST_WIDTH), 0.0f, 1.0f),
            std::clamp(s_guest_input.touch_y / static_cast<float>(NX2_GAMESHARE_GUEST_HEIGHT), 0.0f, 1.0f));
        cur[cur_n++] = GUEST_FINGER_ID;
    }
#endif

    // Up for fingers that were down last frame but are gone now.
    for (int j = 0; j < tracker.previous_count; j++) {
        bool still_down = false;
        for (int i = 0; i < cur_n; i++)
            if (cur[i] == tracker.previous[j]) {
                still_down = true;
                break;
            }
        if (!still_down)
            inject(SDL_EVENT_FINGER_UP, tracker.previous[j], 0.0f, 0.0f);
    }
    tracker.previous_count = cur_n;
    for (int i = 0; i < cur_n; i++)
        tracker.previous[i] = cur[i];
}

// SDL's Switch build currently has only the dummy joystick driver, so physical
// controllers never appear in SDL_GetGamepads(). Read the standard libnx pad
// directly and feed it through Vita3K's virtual-keyboard input path, which is
// consumed by both the regular and extended SceCtrl APIs.
// Horizon clamps the sticks to a circle, so the dominant axis only saturates when
// the stick is pushed exactly along it. The Vita reports a square range instead:
// at full deflection its dominant axis reads full whatever the angle. Feeding the
// circle straight through therefore makes a game lose speed as soon as the stick
// leaves an axis. Treat the pair together: radial deadzone, then expand the circle
// back out to the square the guest expects.
static void normalize_stick(const int raw_x, const int raw_y, int deadzone_percent,
    float sensitivity, float &out_x, float &out_y) {
    out_x = 0.0f;
    out_y = 0.0f;

    float x = std::clamp(static_cast<float>(raw_x) / 32767.0f, -1.0f, 1.0f);
    float y = std::clamp(static_cast<float>(raw_y) / 32767.0f, -1.0f, 1.0f);
    const float deadzone = std::clamp(static_cast<float>(deadzone_percent) / 100.0f, 0.0f, 0.90f);

    float magnitude = std::sqrt(x * x + y * y);
    if (magnitude <= deadzone)
        return;
    if (magnitude > 1.0f) {
        x /= magnitude;
        y /= magnitude;
        magnitude = 1.0f;
    }

    // Radial rather than per-axis, so the direction the stick is pointing survives
    // the deadzone instead of being squared off near the centre.
    const float wanted = (magnitude - deadzone) / (1.0f - deadzone);
    x *= wanted / magnitude;
    y *= wanted / magnitude;

    // FIXME: Sly Cooper still does not read this as a fully analog stick, though
    // the mapping is correct in isolation - likely the guest-side sampling mode.
    //
    // Circle to square (Fernandez-Guasti elliptical grid). Scaling by 1/dominant
    // would stretch the whole disc and cost a 45-degree push up to 41% of extra
    // travel; this is the identity near the centre and opens out only at the rim.
    const float xx = x * x;
    const float yy = y * y;
    const float term = 2.0f * std::numbers::sqrt2_v<float>;
    const auto root = [](float v) { return std::sqrt(std::max(v, 0.0f)); };
    const float sx = 0.5f * root(2.0f + xx - yy + term * x) - 0.5f * root(2.0f + xx - yy - term * x);
    const float sy = 0.5f * root(2.0f - xx + yy + term * y) - 0.5f * root(2.0f - xx + yy - term * y);
    x = sx;
    y = sy;

    const float gain = std::clamp(sensitivity, 0.1f, 3.0f);
    out_x = std::clamp(x * gain, -1.0f, 1.0f);
    out_y = std::clamp(y * gain, -1.0f, 1.0f);
}

static uint32_t vita_face_button(const std::string &name, uint32_t fallback) {
    if (name == "cross")
        return SCE_CTRL_CROSS;
    if (name == "circle")
        return SCE_CTRL_CIRCLE;
    if (name == "triangle")
        return SCE_CTRL_TRIANGLE;
    if (name == "square")
        return SCE_CTRL_SQUARE;
    return fallback;
}

static void clear_switch_controller_input(EmuEnvState &emuenv) {
    std::lock_guard<std::mutex> lock(emuenv.ctrl.mutex);
    emuenv.ctrl.keyboard_state = {};
}

struct SwitchSixAxis {
    std::array<HidSixAxisSensorHandle, 6> handles{};
    std::array<bool, 6> active{};
    bool configured = false;
    u32 configured_style = 0;
    u32 configured_attributes = 0;
    u64 last_sample = 0;
    int logged_source = -3;
    bool logged_sampling = false;

    // Which sensor the game's motion comes from, in the log when it changes (and
    // when the game first reads it), so "no motion controls" can be told apart from
    // a game that never asks.
    void note(EmuEnvState &emuenv, int source) {
        const bool sampling = emuenv.motion.is_sampling;
        if (source == logged_source && sampling == logged_sampling)
            return;
        static const char *const names[] = { "the console (handheld)", "the Pro Controller", "the left Joy-Con of a pair",
            "the right Joy-Con of a pair", "a single left Joy-Con", "a single right Joy-Con" };
        LOG_INFO("Motion: {}; the game {}", source == -2 ? "off in the settings" : source < 0 ? "no sensor (no controller with one)" : names[source],
            sampling ? "reads it" : "does not read it (now)");
        logged_source = source;
        logged_sampling = sampling;
    }

    void acquire(const u32 style, const u32 attributes) {
        add(0, HidNpadIdType_Handheld, HidNpadStyleTag_NpadHandheld);
        add(1, HidNpadIdType_No1, HidNpadStyleTag_NpadFullKey);

        HidSixAxisSensorHandle joy_dual[2]{};
        if (R_SUCCEEDED(hidGetSixAxisSensorHandles(joy_dual, 2, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyDual))) {
            for (int i = 0; i < 2; ++i) {
                handles[2 + i] = joy_dual[i];
                active[2 + i] = R_SUCCEEDED(hidStartSixAxisSensor(handles[2 + i]));
            }
        }
        add(4, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyLeft);
        add(5, HidNpadIdType_No1, HidNpadStyleTag_NpadJoyRight);
        configured = true;
        configured_style = style;
        configured_attributes = attributes;
    }

    ~SwitchSixAxis() {
        reset();
    }

    void reset() {
        for (size_t i = 0; i < handles.size(); ++i)
            if (active[i]) {
                hidStopSixAxisSensor(handles[i]);
                active[i] = false;
            }
        configured = false;
    }

    void add(size_t index, HidNpadIdType id, HidNpadStyleTag style) {
        if (R_SUCCEEDED(hidGetSixAxisSensorHandles(&handles[index], 1, id, style)))
            active[index] = R_SUCCEEDED(hidStartSixAxisSensor(handles[index]));
    }

    void poll(EmuEnvState &emuenv, const PadState &pad) {
        if (emuenv.cfg.disable_motion || !padIsConnected(&pad)) {
            if (configured)
                reset();
            emuenv.ctrl.has_motion_support = false;
            note(emuenv, emuenv.cfg.disable_motion ? -2 : -1);
            return;
        }

        const u32 style = padGetStyleSet(&pad);
        const u32 attributes = padGetAttributes(&pad);
        if (!configured || style != configured_style || attributes != configured_attributes) {
            reset();
            acquire(style, attributes);
        }
        int handle_index = -1;
        if (style & HidNpadStyleTag_NpadHandheld)
            handle_index = 0;
        else if (style & HidNpadStyleTag_NpadFullKey)
            handle_index = 1;
        else if (style & HidNpadStyleTag_NpadJoyDual) {
            const bool prefer_right = emuenv.cfg.switch_gyro_source != "left";
            const int preferred = prefer_right ? 3 : 2;
            const int fallback = prefer_right ? 2 : 3;
            const auto available = [&](int index) {
                const u32 connected = index == 3 ? HidNpadAttribute_IsRightConnected : HidNpadAttribute_IsLeftConnected;
                return (attributes & connected) && active[index];
            };
            if (available(preferred))
                handle_index = preferred;
            else if (available(fallback))
                handle_index = fallback;
        } else if (style & HidNpadStyleTag_NpadJoyLeft) {
            handle_index = 4;
        } else if (style & HidNpadStyleTag_NpadJoyRight) {
            handle_index = 5;
        }

        if (handle_index < 0 || !active[handle_index]) {
            // A controller can be connected after startup, while the initial
            // handle acquisition failed. Retry on the next frame.
            reset();
            emuenv.ctrl.has_motion_support = false;
            note(emuenv, -1);
            return;
        }
        emuenv.ctrl.has_motion_support = true;
        note(emuenv, handle_index);
        if (!emuenv.motion.is_sampling)
            return;

        HidSixAxisSensorState sensor{};
        if (hidGetSixAxisSensorStates(handles[handle_index], &sensor, 1) == 0
            || !(sensor.attributes & HidSixAxisSensorAttribute_IsConnected)) {
            reset();
            emuenv.ctrl.has_motion_support = false;
            return;
        }
        // The sensor has a new sample every 5 ms
        if (std::exchange(last_sample, sensor.sampling_number) == sensor.sampling_number)
            return;

        send(emuenv, handle_index == 0, sensor.acceleration, sensor.angular_velocity);
    }

    // Horizon: x right, y top, z out of the face; acceleration is gravity in g, angular
    // velocity in rev/s. Both sensors turn by the same rotation (the console held up, or a
    // controller held flat, is the Vita held up), or the motion filter's tilt correction
    // fights the gyro.
    static void send(EmuEnvState &emuenv, bool handheld, const HidVector &acceleration, const HidVector &angular_velocity) {
        const auto send_sensor = [&](int type, const HidVector &v) {
            // SDL gamepad axes: right, up, towards the player.
            const float x = v.x;
            const float y = handheld ? v.z : -v.y;
            const float z = handheld ? -v.y : -v.z;
            // SDL takes the lift in m/s^2, opposite to gravity, and rad/s.
            constexpr float radians_per_revolution = 6.28318530717958647692f;
            const float scale = type == SDL_SENSOR_ACCEL ? -SDL_STANDARD_GRAVITY : radians_per_revolution;
            SDL_GamepadSensorEvent event{};
            event.type = SDL_EVENT_GAMEPAD_SENSOR_UPDATE;
            event.sensor_timestamp = SDL_GetTicksNS();
            event.data[0] = x * scale;
            event.data[1] = y * scale;
            event.data[2] = z * scale;
            handle_motion_event(emuenv, type, event);
        };
        send_sensor(SDL_SENSOR_ACCEL, acceleration);
        send_sensor(SDL_SENSOR_GYRO, angular_velocity);
    }
};

struct SwitchControllerFrame {
    u64 held = 0;
    u64 down = 0;
    bool connected = false;
};

struct SwitchControllerStatus {
    bool initialized = false;
    bool connected = false;
    u32 style = 0;
    // Pressed for the quick menu or the keyboard and still held, so the game must not get them
    u64 swallowed = 0;
};

// Buttons the pointer claims while it is on. The Vita has no mouse, so a game
// that needs one is navigating by touch: a click has to be a tap, and the same
// press must not also reach the pad.
constexpr u64 VIRTUAL_MOUSE_CLICK_BUTTONS =
    HidNpadButton_A | HidNpadButton_B | HidNpadButton_ZR;

static constexpr std::array<u64, static_cast<size_t>(touch_mapping::Button::Count)> TOUCH_BUTTONS = {
    0, HidNpadButton_A, HidNpadButton_B, HidNpadButton_X, HidNpadButton_Y,
    HidNpadButton_L, HidNpadButton_R, HidNpadButton_ZL, HidNpadButton_ZR,
    HidNpadButton_StickL, HidNpadButton_StickR, HidNpadButton_Up, HidNpadButton_Down,
    HidNpadButton_Left, HidNpadButton_Right, HidNpadButton_Plus, HidNpadButton_Minus
};

// A game's own touch buttons (the in-game menu's Touch buttons screen): a
// button taps a spot on the touchscreen or the rear touchpad instead of
// pressing itself. Kept in their own file beside the game's settings,
// config/touch_buttons_<game>.txt (one line, "zl,front,1500,820;..."), so the
// home screen's settings for the game, and going back to the global ones,
// leave them be.
static touch_mapping::Bindings g_game_touch_buttons{};

static fs::path touch_buttons_path(const EmuEnvState &emuenv, const std::string &app_path) {
    return emuenv.config_path / "config" / ("touch_buttons_" + app_path + ".txt");
}

static int touch_buttons_used(const touch_mapping::Bindings &bindings) {
    return static_cast<int>(std::count_if(bindings.begin(), bindings.end(),
        [](const touch_mapping::Binding &b) { return b.button != touch_mapping::Button::None; }));
}

static void load_game_touch_buttons(const EmuEnvState &emuenv, const std::string &app_path) {
    g_game_touch_buttons = {};
    if (app_path.empty())
        return;
    std::ifstream in(touch_buttons_path(emuenv, app_path));
    std::string line;
    if (!in || !std::getline(in, line))
        return;
    while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
        line.pop_back();
    g_game_touch_buttons = touch_mapping::parse_own(line);
    LOG_INFO("Touch buttons: {} of this game's own ({})", touch_buttons_used(g_game_touch_buttons), line);
}

static bool save_game_touch_buttons(const EmuEnvState &emuenv, const std::string &app_path) {
    if (app_path.empty())
        return false;
    const fs::path path = touch_buttons_path(emuenv, app_path);
    const std::string text = touch_mapping::serialize_used(g_game_touch_buttons);
    std::error_code error;
    if (text.empty()) {
        fs::remove(path, error);
        LOG_INFO("Touch buttons: none for {} now", app_path);
        return !error;
    }
    fs::create_directories(path.parent_path(), error);
    std::ofstream out(path, std::ios::trunc);
    out << text << '\n';
    out.close();
    LOG_INFO("Touch buttons: {} saved for {} ({}){}", touch_buttons_used(g_game_touch_buttons), app_path, text,
        out ? "" : ", but the file could not be written");
    return static_cast<bool>(out);
}

static void switch_configure_touch(EmuEnvState &emuenv) {
    const auto mode = touch_mapping::parse_mode(emuenv.cfg.current_config.switch_rear_touchpad);
    auto &touch = emuenv.touch;
    touch.button_touch_rear_preset = mode == touch_mapping::Mode::RearPreset && !emuenv.cfg.current_config.pstv_mode;
    const touch_mapping::Bindings setting = mode == touch_mapping::Mode::Custom
        ? touch_mapping::parse_bindings(emuenv.cfg.switch_touch_bindings, emuenv.cfg.current_config.switch_swap_shoulders)
        : touch.button_touch_rear_preset ? touch_mapping::rear_preset(emuenv.cfg.current_config.switch_swap_shoulders)
                                       : touch_mapping::Bindings{};
    // The game's own come first; the rear touchpad's spots keep the buttons left.
    touch.button_touch_bindings = touch_mapping::merge(g_game_touch_buttons, setting);
}

static SwitchControllerFrame switch_poll_controller(EmuEnvState &emuenv, PadState &pad,
    SwitchSixAxis &six_axis, SwitchControllerStatus &status, bool intercepted,
    VirtualMouseState &vmouse) {
    padUpdate(&pad);
    SwitchControllerFrame frame{};
    frame.connected = padIsConnected(&pad);
    frame.held = frame.connected ? padGetButtons(&pad) : 0;
    frame.down = frame.connected ? padGetButtonsDown(&pad) : 0;
    const u32 style = frame.connected ? padGetStyleSet(&pad) : 0;

    if (!status.initialized || status.connected != frame.connected || status.style != style) {
        if (frame.connected)
            LOG_INFO("Switch controller connected (style=0x{:x}, attributes=0x{:x})", style, padGetAttributes(&pad));
        else
            LOG_INFO("Switch controller disconnected");
        if (!frame.connected)
            switch_stop_vibration();
        status.initialized = true;
        status.connected = frame.connected;
        status.style = style;
    }

#ifdef __SWITCH2__
    // Mouse mode needs both Joy-Cons off the console: attaching them goes back to the stick.
    vmouse.mouse_available = (style & HidNpadStyleTag_NpadJoyDual) != 0;
    if (vmouse.mouse_mode && !vmouse.mouse_available)
        switch_set_mouse_mode(vmouse, false);

    // GameShare: the guest's controller drives the Vita with this console's, or alone (Guest only), and
    // opens and uses the quick menu too
    s_guest_connected = nx2GameShareGetGuestInput(&s_guest_input);
    const u64 guest_held = s_guest_connected ? s_guest_input.buttons : 0;
    const bool guest_only = nx2GameShareActive() && nx2GameShareSwapRoles();
    frame.held |= guest_held;
    frame.down |= guest_held & ~s_guest_held_before;
    s_guest_held_before = guest_held;
    frame.connected = frame.connected || s_guest_connected;
#endif

    if (!frame.connected || intercepted) {
        vmouse.pressed = false;
        if (vmouse.cursor)
            vmouse.cursor->set_pressed(false);
        clear_switch_controller_input(emuenv);
        emuenv.touch.touchscreen_port = SCE_TOUCH_PORT_FRONT;
        emuenv.touch.touchscreen_both = false;
        emuenv.touch.button_touch_held.store(0, std::memory_order_relaxed);
        if (!frame.connected)
            emuenv.ctrl.has_motion_support = false;
        status.swallowed = frame.held;
        return frame;
    }
    status.swallowed &= frame.held;

#ifdef __SWITCH2__
    // (the guest's sensor drives the Vita's motion while it has one)
    if (s_guest_connected && s_guest_input.has_motion && !emuenv.cfg.disable_motion) {
        emuenv.ctrl.has_motion_support = true;
        if (emuenv.motion.is_sampling && s_guest_input.motion_sampling != s_guest_motion_sampling) {
            s_guest_motion_sampling = s_guest_input.motion_sampling;
            const HidVector acceleration{ s_guest_input.accel[0], s_guest_input.accel[1], s_guest_input.accel[2] };
            const HidVector angular_velocity{ s_guest_input.gyro[0], s_guest_input.gyro[1], s_guest_input.gyro[2] };
            SwitchSixAxis::send(emuenv, s_guest_input.handheld, acceleration, angular_velocity);
        }
    } else
#endif
        six_axis.poll(emuenv, pad);
    u64 held = frame.held;
#ifdef __SWITCH2__
    if (guest_only)
        held = guest_held;
#endif
    held &= ~status.swallowed;

    // For the pointers that a stick moves
    const u64 now = armGetSystemTick();
    const float seconds = std::min(static_cast<float>(armTicksToNs(now - std::exchange(vmouse.last_poll_tick, now))) / 1e9f, 0.05f);

#ifdef __SWITCH2__
    if (vmouse.enabled && vmouse.mouse_mode) {
        switch_poll_joycon_mouse(vmouse, held, emuenv.cfg.current_config.switch_swap_shoulders);
        if (vmouse.cursor) {
            vmouse.cursor->set_position(vmouse.x, vmouse.y);
            vmouse.cursor->set_pressed(vmouse.pressed);
        }
    } else
#endif
    if (vmouse.enabled) {
        // Full deflection crosses the screen in about a second and a half, which
        // is quick enough to be useful and slow enough to hit a menu entry.
        constexpr float pointer_speed = 0.7f;
        constexpr float pointer_deadzone = 0.15f;
        const HidAnalogStickState stick = padGetStickPos(&pad, 0);
        float sx = static_cast<float>(stick.x) / 32767.0f;
        float sy = static_cast<float>(stick.y) / 32767.0f;
        const float magnitude = std::sqrt(sx * sx + sy * sy);
        if (magnitude > pointer_deadzone) {
            // Rescale past the deadzone so the first movement is not a jump.
            const float scale = (magnitude - pointer_deadzone) / (1.0f - pointer_deadzone) / magnitude;
            const float step = pointer_speed * seconds;
            vmouse.x = std::clamp(vmouse.x + sx * scale * step, 0.0f, 1.0f);
            // The stick's Y grows upwards, the screen's downwards.
            vmouse.y = std::clamp(vmouse.y - sy * scale * step, 0.0f, 1.0f);
        }
        vmouse.pressed = (held & VIRTUAL_MOUSE_CLICK_BUTTONS) != 0;
        if (vmouse.cursor) {
            vmouse.cursor->set_position(vmouse.x, vmouse.y);
            vmouse.cursor->set_pressed(vmouse.pressed);
        }
        // The claimed buttons never reach the mapping below, and the left stick
        // is zeroed after it so the guest sees a centred stick.
        held &= ~VIRTUAL_MOUSE_CLICK_BUTTONS;
    }

    const auto touch_presses = touch_mapping::pressed_bindings(emuenv.touch.button_touch_bindings, held, TOUCH_BUTTONS);
    emuenv.touch.button_touch_held.store(touch_presses.slots, std::memory_order_relaxed);
    held &= ~touch_presses.consumed;

    uint32_t buttons = 0;
    uint32_t buttons_ext = 0;

    const auto set_common = [&](const u64 nx_button, const uint32_t vita_button) {
        if ((held & nx_button) != 0) {
            buttons |= vita_button;
            buttons_ext |= vita_button;
        }
    };
    const auto set_base = [&](const u64 nx_button, const uint32_t vita_button) {
        if ((held & nx_button) != 0)
            buttons |= vita_button;
    };
    const auto set_ext = [&](const u64 nx_button, const uint32_t vita_button) {
        if ((held & nx_button) != 0)
            buttons_ext |= vita_button;
    };

    // A game's own settings may trade A and B.
    const bool swap_ab = emuenv.cfg.current_config.switch_swap_ab;
    set_common(swap_ab ? HidNpadButton_B : HidNpadButton_A, vita_face_button(emuenv.cfg.switch_button_a, SCE_CTRL_CIRCLE));
    set_common(swap_ab ? HidNpadButton_A : HidNpadButton_B, vita_face_button(emuenv.cfg.switch_button_b, SCE_CTRL_CROSS));
    set_common(HidNpadButton_X, vita_face_button(emuenv.cfg.switch_button_x, SCE_CTRL_TRIANGLE));
    set_common(HidNpadButton_Y, vita_face_button(emuenv.cfg.switch_button_y, SCE_CTRL_SQUARE));
    set_common(HidNpadButton_Plus, SCE_CTRL_START);
    set_common(HidNpadButton_Minus, SCE_CTRL_SELECT);
    set_common(HidNpadButton_Up, SCE_CTRL_UP);
    set_common(HidNpadButton_Right, SCE_CTRL_RIGHT);
    set_common(HidNpadButton_Down, SCE_CTRL_DOWN);
    set_common(HidNpadButton_Left, SCE_CTRL_LEFT);

    // Everything below works off these, so the swap carries into the rear-touch
    // modifier and the L2/R2 mapping.
    const bool swap_shoulders = emuenv.cfg.current_config.switch_swap_shoulders;
    const u64 nx_shoulder_l = swap_shoulders ? HidNpadButton_ZL : HidNpadButton_L;
    const u64 nx_shoulder_r = swap_shoulders ? HidNpadButton_ZR : HidNpadButton_R;
    const u64 nx_trigger_l = swap_shoulders ? HidNpadButton_L : HidNpadButton_ZL;
    const u64 nx_trigger_r = swap_shoulders ? HidNpadButton_R : HidNpadButton_ZR;

    // The original Vita API exposes L/R; the extended API distinguishes
    // L1/R1, triggers, and stick clicks.
    set_base(nx_shoulder_l, SCE_CTRL_L);
    set_base(nx_shoulder_r, SCE_CTRL_R);
    set_ext(nx_shoulder_l, SCE_CTRL_L1);
    set_ext(nx_shoulder_r, SCE_CTRL_R1);
    const bool rear_triggers = emuenv.touch.button_touch_rear_preset;
    // The game's own setting, or the global one.
    const std::string &rear_mode = emuenv.cfg.current_config.switch_rear_touchpad;

    const bool rear_zl = !rear_triggers && rear_mode == "zl" && (held & nx_trigger_l);
    const bool rear_zr = !rear_triggers && rear_mode == "zr" && (held & nx_trigger_r);
    const bool rear_stick = !rear_triggers && rear_mode == "stick" && (held & nx_trigger_l);
    // "screen": the touchscreen is the Vita's back touchpad all the time, no trigger
    // held (a game played with rear swipes; its front touch is then out of reach).
    const bool rear_screen = !rear_triggers && rear_mode == "screen";
    emuenv.touch.touchscreen_port = ((rear_zl || rear_zr || rear_screen) && !vmouse.uses_stick()) || rear_stick
        ? SCE_TOUCH_PORT_BACK
        : SCE_TOUCH_PORT_FRONT;
    emuenv.touch.touchscreen_both = !rear_triggers && rear_mode == "both" && !vmouse.uses_stick();
    if (!rear_triggers && rear_mode != "zl" && rear_mode != "stick")
        set_ext(nx_trigger_l, SCE_CTRL_L2);
    if (!rear_triggers && rear_mode != "zr")
        set_ext(nx_trigger_r, SCE_CTRL_R2);
    if (!rear_triggers) {
        set_ext(HidNpadButton_StickL, SCE_CTRL_L3);
        set_ext(HidNpadButton_StickR, SCE_CTRL_R3);
    }

    HidAnalogStickState left = padGetStickPos(&pad, 0);
    HidAnalogStickState right = padGetStickPos(&pad, 1);
#ifdef __SWITCH2__
    if (s_guest_connected || guest_only) {
        // The stick pushed further wins
        const auto further = [](HidAnalogStickState a, HidAnalogStickState b) {
            return static_cast<int64_t>(b.x) * b.x + static_cast<int64_t>(b.y) * b.y
                    > static_cast<int64_t>(a.x) * a.x + static_cast<int64_t>(a.y) * a.y
                ? b
                : a;
        };
        const HidAnalogStickState guest_left{ s_guest_input.stick[0], s_guest_input.stick[1] };
        const HidAnalogStickState guest_right{ s_guest_input.stick[2], s_guest_input.stick[3] };
        left = guest_only ? guest_left : further(left, guest_left);
        right = guest_only ? guest_right : further(right, guest_right);
    }
#endif
    if (vmouse.uses_stick())
        left = HidAnalogStickState{};

    // "Right stick while ZL is held": the right stick drags the rear finger.
    // About two thirds of a second crosses the pad at full deflection, quick
    // enough for a swipe.
    if (rear_stick) {
        if (!vmouse.rear_down) {
            vmouse.rear_x = 0.5f;
            vmouse.rear_y = 0.5f;
        }
        constexpr float rear_speed = 1.5f;
        constexpr float rear_deadzone = 0.15f;
        const float sx = static_cast<float>(right.x) / 32767.0f;
        const float sy = static_cast<float>(right.y) / 32767.0f;
        const float magnitude = std::sqrt(sx * sx + sy * sy);
        if (magnitude > rear_deadzone) {
            const float scale = (magnitude - rear_deadzone) / (1.0f - rear_deadzone) / magnitude;
            const float step = rear_speed * seconds;
            vmouse.rear_x = std::clamp(vmouse.rear_x + sx * scale * step, 0.0f, 1.0f);
            vmouse.rear_y = std::clamp(vmouse.rear_y - sy * scale * step, 0.0f, 1.0f);
        }
        right = HidAnalogStickState{};
    }
    vmouse.rear_down = rear_stick;
    if (vmouse.rear_cursor) {
        vmouse.rear_cursor->set_position(vmouse.rear_x, vmouse.rear_y);
        vmouse.rear_cursor->set_pressed(rear_stick);
        vmouse.rear_cursor->visible = rear_stick;
    }

    std::lock_guard<std::mutex> lock(emuenv.ctrl.mutex);
    auto &keyboard = emuenv.ctrl.keyboard_state;
    keyboard.buttons = buttons;
    keyboard.buttons_ext = buttons_ext;
    float lx = 0.0f, ly = 0.0f, rx = 0.0f, ry = 0.0f;
    normalize_stick(left.x, left.y, emuenv.cfg.switch_stick_deadzone,
        emuenv.cfg.controller_analog_multiplier, lx, ly);
    normalize_stick(right.x, right.y, emuenv.cfg.switch_stick_deadzone,
        emuenv.cfg.controller_analog_multiplier, rx, ry);
    keyboard.axes[0] = lx;
    keyboard.axes[1] = -ly;
    keyboard.axes[2] = rx;
    keyboard.axes[3] = -ry;
    return frame;
}

enum class SwitchFrontendAction {
    None,
    ReturnToLauncher,
    ExitApplication,
};

struct SwitchRunResult {
    int exit_code = 0;
    SwitchFrontendAction action = SwitchFrontendAction::None;
    std::string title_id;
};

#ifndef __SWITCH2__ // (the Switch 2 has no HOME forwarders and never restarts the program)
constexpr const char *SWITCH_FRONTEND_REQUEST_PATH = VITA3K_SWITCH_SD_DIR ".frontend_request";
constexpr const char *SWITCH_FRONTEND_REQUEST_TMP_PATH = VITA3K_SWITCH_SD_DIR ".frontend_request.tmp";
// Must match EXIT_DETECTION_STR in switch-launcher/fwd/main.c, which is the
// hbloader the forwarder actually runs. It is not the stock nx-hbloader string:
// with the wrong one the check at fwd/main.c falls through to loading the NRO,
// and svcSetProcessMemoryPermission then fails with 0xD401 because Vita3K has
// already exercised JIT and alias mappings in this process.
constexpr const char *HBLOADER_EXIT_SENTINEL = "__VITA3K_FORWARDER_EXIT__";

// A HOME-menu forwarder starts an nx-hbloader inside its own Application
// process. Reusing that process for the launcher after Vita3K has exercised JIT
// and alias mappings can leave hbloader unable to turn the launcher's mapped
// pages executable (KernelError_InvalidMemoryState / 0xD401). Verify that the
// current installed program really targets our return path so we can ask Horizon
// to restart the whole Application instead. That gives the launcher a pristine
// address space and does not involve an in-process NRO transition at all.
static bool current_forwarder_targets(const std::string &return_path) {
    if (return_path.empty())
        return false;

    u64 program_id = 0;
    const Result info_rc = svcGetInfo(&program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(info_rc) || program_id == 0) {
        LOG_WARN("Could not identify the current Switch program (rc={}); clean launcher restart unavailable", log_hex(info_rc));
        return false;
    }

    char config_path[128]{};
    std::snprintf(config_path, sizeof(config_path),
        VITA3K_SWITCH_SD_DIR "forwarders/%016llx.cfg",
        static_cast<unsigned long long>(program_id));

    FILE *config = std::fopen(config_path, "rb");
    if (!config) {
        // Older/static NRO forwarders embed their target in ExeFS instead of
        // using our newer SD-side .cfg file. Vita3K forwarders occupy the 0x05
        // homebrew application-id range (retail applications use 0x01), so this
        // remains safe while avoiding a restart of an arbitrary title used for
        // hbmenu application override.
        if ((program_id >> 56) == 0x05) {
            LOG_INFO("Configless installed homebrew forwarder {:016x}; clean application restart allowed", program_id);
            return true;
        }
        LOG_WARN("Current program {:016x} has no Vita3K forwarder config and is not a 0x05 homebrew forwarder; clean launcher restart unavailable",
            program_id);
        return false;
    }

    char configured_target[FS_MAX_PATH]{};
    const size_t bytes_read = std::fread(configured_target, 1, sizeof(configured_target) - 1, config);
    std::fclose(config);
    configured_target[bytes_read] = '\0';

    if (configured_target[0] == '\0' || return_path != configured_target) {
        LOG_WARN("Current forwarder target '{}' does not match return path '{}'", configured_target, return_path);
        return false;
    }
    return true;
}

// The fresh launcher cannot receive the old NRO's argv because the complete
// Application is restarted. Persist only the one-shot frontend intent, using a
// temporary file + rename so a power loss cannot expose a partial request.
static bool write_frontend_request(SwitchFrontendAction action, const std::string &title_id) {
    FILE *request = std::fopen(SWITCH_FRONTEND_REQUEST_TMP_PATH, "wb");
    if (!request) {
        LOG_ERROR("Could not create the launcher return request");
        return false;
    }

    const char *request_action = "launcher";
    const int written = std::fprintf(request, "VITA3K_FRONTEND_REQUEST_V1\n%s\n%s\n",
        request_action, title_id.c_str());
    const bool closed = std::fclose(request) == 0;
    if (written < 0 || !closed) {
        std::remove(SWITCH_FRONTEND_REQUEST_TMP_PATH);
        LOG_ERROR("Could not write the launcher return request");
        return false;
    }

    std::remove(SWITCH_FRONTEND_REQUEST_PATH);
    if (std::rename(SWITCH_FRONTEND_REQUEST_TMP_PATH, SWITCH_FRONTEND_REQUEST_PATH) != 0) {
        std::remove(SWITCH_FRONTEND_REQUEST_TMP_PATH);
        LOG_ERROR("Could not publish the launcher return request");
        return false;
    }
    return true;
}
#endif

struct SwitchLifecycleState {
    std::atomic<int> focus_state{ -1 };
    std::atomic<bool> operation_mode_changed{ false };
    std::atomic<bool> performance_mode_changed{ false };
    std::atomic<bool> exit_requested{ false };
};

static void switch_applet_hook(AppletHookType hook, void *userdata) {
    auto &state = *static_cast<SwitchLifecycleState *>(userdata);
    switch (hook) {
    case AppletHookType_OnFocusState:
        state.focus_state.store(static_cast<int>(appletGetFocusState()), std::memory_order_release);
        break;
    case AppletHookType_OnResume:
        state.focus_state.store(static_cast<int>(AppletFocusState_InFocus), std::memory_order_release);
        break;
    case AppletHookType_OnOperationMode:
        state.operation_mode_changed.store(true, std::memory_order_release);
        break;
    case AppletHookType_OnPerformanceMode:
        state.performance_mode_changed.store(true, std::memory_order_release);
        break;
    case AppletHookType_OnExitRequest:
        state.exit_requested.store(true, std::memory_order_release);
        break;
    default:
        break;
    }
}

class ScopedSwitchAppletHook {
public:
    explicit ScopedSwitchAppletHook(SwitchLifecycleState &state) {
        appletSetFocusHandlingMode(AppletFocusHandlingMode_SuspendHomeSleepNotify);
        appletHook(&cookie, switch_applet_hook, &state);
        state.focus_state.store(static_cast<int>(appletGetFocusState()), std::memory_order_release);
    }

    ~ScopedSwitchAppletHook() {
        appletUnhook(&cookie);
    }

private:
    AppletHookCookie cookie{};
};

// ---------------------------------------------------------------------------
// Quick-menu sub-screens
// ---------------------------------------------------------------------------

// The quick menu's words in the language the game runs in (overlay/words.h),
// from the home screen's translations. A language once loaded is kept: the
// render thread may be reading one while the next game loads another.
static std::vector<std::unique_ptr<vfe::Language>> s_menu_languages;
static std::atomic<const vfe::Language *> s_menu_language{ nullptr };

static std::string menu_words(std::string_view english, const std::vector<std::string> &parts) {
    const vfe::Language *language = s_menu_language.load(std::memory_order_acquire);
    if (!language)
        return std::string(english);
    return parts.empty() ? std::string((*language)(english)) : language->format(english, parts);
}

static std::mutex s_menu_language_mutex;

static void load_menu_words(EmuEnvState &emuenv) {
    const int wanted = emuenv.cfg.current_config.sys_lang;
    const vfe::Language *current = s_menu_language.load(std::memory_order_acquire);
    if (current && current->current() == wanted)
        return;
    const std::lock_guard<std::mutex> lock(s_menu_language_mutex);
    current = s_menu_language.load(std::memory_order_relaxed);
    if (current && current->current() == wanted)
        return;
    for (const auto &language : s_menu_languages)
        if (language->current() == wanted) {
            s_menu_language.store(language.get(), std::memory_order_release);
            return;
        }
    auto language = std::make_unique<vfe::Language>();
    language->load({ (emuenv.static_assets_path / "data/home/lang").string() }, wanted);
    const vfe::Language *ptr = language.get();
    s_menu_languages.push_back(std::move(language));
    s_menu_language.store(ptr, std::memory_order_release);
    overlay::set_words(menu_words);
}

// The quick menu's lists: their buttons, drawn round at the right of the
// card's bottom line (the rows' own arrows show Left / Right change a value).
static const std::vector<overlay::button_hint> OPEN_BACK_HINTS = { { "A", "open" }, { "B", "back" } };

// Entries of the top-level quick menu, in the order pause_overlay draws them.
enum QuickMenuEntry {
    QUICK_MENU_RESUME = 0,
    QUICK_MENU_FRAME_GEN,
    QUICK_MENU_VIRTUAL_MOUSE,
    QUICK_MENU_TROPHIES,
    QUICK_MENU_CHEATS,
    QUICK_MENU_SETTINGS,
    QUICK_MENU_LAUNCHER,
    QUICK_MENU_EXIT,
};
static_assert(overlay::pause_overlay::k_menu_entries == QUICK_MENU_EXIT + 1,
    "quick menu entry list and pause_overlay label count disagree");

enum class QuickMenuScreen {
    Menu,
    TrophyGroups,
    TrophyList,
    Settings,
    FrameGen, // from Settings: LSFG and MAKO options
    Cheats,
    TouchButtons, // from Settings: its own screen over the game
};

struct SwitchTrophyEntry {
    std::string name;
    std::string detail;
    std::string icon_path;
    int grade = 0;
    bool hidden = false;
    bool earned = false;
    uint64_t timestamp = 0;
};

struct SwitchTrophyGroup {
    std::string np_com_id;
    std::string title;
    std::string icon_path;
    int total = 0;
    int unlocked = 0;
    std::vector<SwitchTrophyEntry> trophies;
};

static const char *trophy_grade_name(int grade) {
    // SceNpTrophyGrade, np/trophy/context.h.
    switch (grade) {
    case 1: return "Platinum";
    case 2: return "Gold";
    case 3: return "Silver";
    case 4: return "Bronze";
    default: return "Trophy";
    }
}

static std::string format_unlock_time(uint64_t unix_seconds) {
    const std::time_t value = static_cast<std::time_t>(unix_seconds);
    std::tm parts{};
#ifdef _WIN32
    if (localtime_s(&parts, &value) != 0)
        return {};
#else
    if (!localtime_r(&value, &parts))
        return {};
#endif
    char buffer[32];
    if (!std::strftime(buffer, sizeof(buffer), "%Y-%m-%d %H:%M", &parts))
        return {};
    return buffer;
}

// Reads the active user's trophy tree. Only safe while the session is paused:
// load_collection goes through the guest IO layer, whose descriptor table is not
// synchronised against running guest threads.
static np::trophy::CollectionSource switch_trophy_source(EmuEnvState &emuenv) {
    np::trophy::CollectionSource source;
    source.io = &emuenv.io;
    source.vita_fs_path = emuenv.vita_fs_path;
    source.user_id = emuenv.io.user_id;
    source.lang = static_cast<uint32_t>(emuenv.cfg.sys_lang);
    return source;
}

static bool load_switch_trophy_group(const np::trophy::CollectionSource &source, const std::string &np_com_id,
    std::vector<SwitchTrophyGroup> &groups) {
    np::trophy::CollectionSnapshot snapshot;
    if (!np::trophy::load_collection(source, np_com_id, snapshot))
        return false;

    SwitchTrophyGroup group;
    group.np_com_id = np_com_id;
    group.title = snapshot.title.empty() ? np_com_id : snapshot.title;
    group.icon_path = snapshot.icon_path;
    group.total = snapshot.total;
    group.unlocked = snapshot.unlocked;
    group.trophies.reserve(snapshot.trophies.size());
    for (const auto &record : snapshot.trophies) {
        SwitchTrophyEntry entry;
        entry.name = record.name;
        entry.detail = record.detail;
        entry.icon_path = record.icon_path;
        entry.grade = record.grade;
        entry.hidden = record.hidden;
        entry.earned = record.earned;
        entry.timestamp = record.timestamp;
        group.trophies.push_back(std::move(entry));
    }
    groups.push_back(std::move(group));
    return true;
}

// Every game's, which takes a while.
static std::vector<SwitchTrophyGroup> load_switch_trophies(EmuEnvState &emuenv) {
    std::vector<SwitchTrophyGroup> groups;
    const np::trophy::CollectionSource source = switch_trophy_source(emuenv);
    for (const auto &np_com_id : np::trophy::list_collection_ids(source))
        load_switch_trophy_group(source, np_com_id, groups);

    std::sort(groups.begin(), groups.end(), [](const auto &a, const auto &b) {
        return a.title < b.title;
    });
    return groups;
}

static std::vector<overlay::list_row> build_trophy_group_rows(
    const std::vector<SwitchTrophyGroup> &groups) {
    std::vector<overlay::list_row> rows;
    rows.reserve(groups.size());
    for (const auto &group : groups) {
        const int percent = group.total > 0 ? group.unlocked * 100 / group.total : 0;
        overlay::list_row row;
        row.primary = group.title;
        row.secondary = overlay::words_of("{} of {} trophies", std::to_string(group.unlocked), std::to_string(group.total));
        row.value = fmt::format("{}%", percent);
        row.icon_path = group.icon_path;
        rows.push_back(std::move(row));
    }
    return rows;
}

static std::vector<overlay::list_row> build_trophy_rows(const SwitchTrophyGroup &group) {
    std::vector<overlay::list_row> rows;
    rows.reserve(group.trophies.size());
    // The ones earned first, the newest at the top; then the rest in the game's order.
    std::vector<const SwitchTrophyEntry *> order;
    for (const auto &trophy : group.trophies)
        order.push_back(&trophy);
    std::stable_sort(order.begin(), order.end(), [](const SwitchTrophyEntry *a, const SwitchTrophyEntry *b) {
        if (a->earned != b->earned)
            return a->earned;
        return a->earned && a->timestamp > b->timestamp;
    });
    for (const SwitchTrophyEntry *entry : order) {
        const auto &trophy = *entry;
        // A hidden trophy stays hidden until it is earned, matching the Vita.
        const bool conceal = trophy.hidden && !trophy.earned;
        overlay::list_row row;
        row.primary = conceal ? "Hidden trophy" : trophy.name;
        row.secondary = conceal ? "" : trophy.detail;
        row.icon_path = trophy.earned ? trophy.icon_path : std::string();
        row.dimmed = !trophy.earned;
        // Its grade as the Vita shows it, a cup (bronze to platinum); the date
        // it was earned beside it. A hidden one shows neither until earned.
        if (!conceal && trophy.grade >= 1 && trophy.grade <= 4) {
            static const char *const CUPS[] = { "grade_platinum.png", "grade_gold.png", "grade_silver.png", "grade_bronze.png" };
            row.badge = CUPS[trophy.grade - 1];
        }
        row.value = trophy.earned
            ? (trophy.timestamp ? format_unlock_time(trophy.timestamp) : std::string("Earned"))
            : row.badge.empty() ? std::string(trophy_grade_name(trophy.grade)) : std::string();
        rows.push_back(std::move(row));
    }
    return rows;
}

// Settings that app::apply_runtime_settings() genuinely re-applies to a running
// session. resolution-multiplier is absent: it is on Vita3K's restart-required
// list and is reverted in the live config. Changes are transient - the launcher
// owns config.yml and rewrites it on every launch.
enum LiveSetting {
    LIVE_SURFACE_SYNC = 0,
    LIVE_SURFACE_SYNC_COVERS,
    LIVE_SCREEN_FILTER,
    LIVE_FSR_SHARPNESS,
    LIVE_FRAME_GEN, // opens the Frame Generation submenu (LSFG + MAKO)
    LIVE_LSFG_MODE,
    LIVE_LSFG_MULTIPLIER,
    LIVE_LSFG_TARGET_FPS,
    LIVE_LSFG_FLOW,
    LIVE_LSFG_PERFORMANCE,
#ifdef __SWITCH2__
    LIVE_LSFG_FP16,
    LIVE_LSFG_120HZ,
#endif
    LIVE_MAKO_SCALER,
    LIVE_MAKO_SHARPNESS,
    LIVE_MAKO_SMAA,
    LIVE_STRETCH,
    LIVE_VSYNC,
    LIVE_VBLANK_RATE,
    LIVE_AUDIO_VOLUME,
    LIVE_SWAP_AB,
    LIVE_SWAP_SHOULDERS,
    LIVE_TOUCH_POINTER,
    LIVE_TOUCH_BUTTONS, // opens the Touch buttons screen
    LIVE_PERF_OVERLAY,
    LIVE_PERF_DETAIL,
    LIVE_PERF_POSITION,
    LIVE_SETTING_COUNT,
};

static std::vector<const char *> supported_screen_filters(EmuEnvState &emuenv) {
    std::vector<const char *> filters;
    if (!emuenv.renderer)
        return { "Bilinear" };
    const int mask = emuenv.renderer->get_supported_filters();
    if (mask & static_cast<int>(renderer::Filter::NEAREST))
        filters.push_back("Nearest");
    if (mask & static_cast<int>(renderer::Filter::BILINEAR))
        filters.push_back("Bilinear");
    if (mask & static_cast<int>(renderer::Filter::BICUBIC))
        filters.push_back("Bicubic");
    if (mask & static_cast<int>(renderer::Filter::FXAA))
        filters.push_back("FXAA");
    if (mask & static_cast<int>(renderer::Filter::FSR))
        filters.push_back("FSR");
    if (filters.empty())
        filters.push_back("Bilinear");
    return filters;
}

static const char *on_off(bool value) {
    return value ? "On" : "Off";
}

static bool switch_lsfg_available(const EmuEnvState &emuenv);
static bool switch_lsfg_enabled(const EmuEnvState &emuenv);
static bool switch_request_lsfg(const EmuEnvState &emuenv, bool enabled);

static bool switch_lsfg_prepared(const EmuEnvState &emuenv) {
    if (emuenv.backend_renderer == renderer::Backend::Deko3D)
        return renderer::deko3d::lsfg::is_session_prepared();
    return emuenv.backend_renderer == renderer::Backend::Vulkan && renderer::vulkan::lsfg::is_session_prepared();
}

static bool is_framegen_live_setting(int setting) {
    return setting == LIVE_LSFG_MODE || setting == LIVE_LSFG_MULTIPLIER
        || setting == LIVE_LSFG_TARGET_FPS || setting == LIVE_LSFG_FLOW || setting == LIVE_LSFG_PERFORMANCE
#ifdef __SWITCH2__
        || setting == LIVE_LSFG_FP16 || setting == LIVE_LSFG_120HZ
#endif
        || setting == LIVE_MAKO_SCALER || setting == LIVE_MAKO_SHARPNESS || setting == LIVE_MAKO_SMAA;
}

// The settings in the main Settings list, in order: those of something that is off are left out.
static std::vector<int> shown_live_settings(const EmuEnvState &emuenv) {
    std::vector<int> shown;
    const auto &cc = emuenv.cfg.current_config;
    const bool mako_backend = emuenv.backend_renderer == renderer::Backend::Deko3D || emuenv.backend_renderer == renderer::Backend::Vulkan;
    for (int setting = 0; setting < LIVE_SETTING_COUNT; setting++) {
        if (is_framegen_live_setting(setting))
            continue;
        if (setting == LIVE_FSR_SHARPNESS && cc.screen_filter != "FSR")
            continue;
        if (setting == LIVE_FRAME_GEN && !mako_backend)
            continue;
        if (setting == LIVE_SURFACE_SYNC_COVERS && cc.disable_surface_sync)
            continue;
        if ((setting == LIVE_PERF_DETAIL || setting == LIVE_PERF_POSITION) && !emuenv.cfg.performance_overlay)
            continue;
        // The Vulkan renderer picks how it presents by itself
        if (setting == LIVE_VSYNC && emuenv.backend_renderer == renderer::Backend::Vulkan)
            continue;
        shown.push_back(setting);
    }
    return shown;
}

// The LSFG and MAKO settings inside the Frame Generation submenu.
static std::vector<int> shown_live_framegen_settings(const EmuEnvState &emuenv) {
    std::vector<int> shown;
    const auto &cc = emuenv.cfg.current_config;
    const bool mako_backend = emuenv.backend_renderer == renderer::Backend::Deko3D || emuenv.backend_renderer == renderer::Backend::Vulkan;
    if (!mako_backend)
        return shown;
    const bool lsfg_ready = switch_lsfg_prepared(emuenv);
    const bool lsfg_fixed = cc.switch_lsfg_mode == "fixed";
    for (int setting = 0; setting < LIVE_SETTING_COUNT; setting++) {
        if (!is_framegen_live_setting(setting))
            continue;
        if (setting == LIVE_MAKO_SHARPNESS && !cc.switch_mako_scaler)
            continue;
        if ((setting == LIVE_LSFG_MODE || setting == LIVE_LSFG_MULTIPLIER || setting == LIVE_LSFG_TARGET_FPS
                || setting == LIVE_LSFG_FLOW || setting == LIVE_LSFG_PERFORMANCE
#ifdef __SWITCH2__
                || setting == LIVE_LSFG_FP16 || setting == LIVE_LSFG_120HZ
#endif
                )
            && !lsfg_ready)
            continue;
        if (setting == LIVE_LSFG_MULTIPLIER && !lsfg_fixed)
            continue;
        if (setting == LIVE_LSFG_TARGET_FPS && lsfg_fixed)
            continue;
        shown.push_back(setting);
    }
    return shown;
}

static std::vector<overlay::list_row> build_live_setting_rows_for(EmuEnvState &emuenv, bool touch_pointer, const std::vector<int> &ids) {
    static constexpr std::array<const char *, 4> detail_names = {
        "Minimum", "Low", "Medium", "Maximum"
    };
    static constexpr std::array<const char *, 6> position_names = {
        "Top left", "Top center", "Top right",
        "Bottom left", "Bottom center", "Bottom right"
    };

    const auto &cc = emuenv.cfg.current_config;
    std::vector<overlay::list_row> rows(LIVE_SETTING_COUNT);

    for (auto &row : rows)
        row.adjustable = true;
    rows[LIVE_SWAP_AB].primary = "Swap A and B";
    rows[LIVE_SWAP_AB].value = on_off(cc.switch_swap_ab);
    rows[LIVE_SWAP_SHOULDERS].primary = "Swap L/R with ZL/ZR";
    rows[LIVE_SWAP_SHOULDERS].value = on_off(cc.switch_swap_shoulders);
    rows[LIVE_SCREEN_FILTER].primary = "Screen filter";
    rows[LIVE_SCREEN_FILTER].value = cc.screen_filter.empty() ? "None" : cc.screen_filter;
    rows[LIVE_FSR_SHARPNESS].primary = "FSR sharpness";
    rows[LIVE_FSR_SHARPNESS].value = fmt::format("{:.1f}", cc.fsr_sharpness);
    const bool lsfg_on = switch_lsfg_available(emuenv) && switch_lsfg_enabled(emuenv);
    const bool mako_on = cc.switch_mako_scaler || cc.switch_mako_smaa;
    rows[LIVE_FRAME_GEN].primary = "Frame Generation";
    rows[LIVE_FRAME_GEN].value = lsfg_on && mako_on ? "LSFG + MAKO"
        : lsfg_on                                    ? "LSFG"
        : mako_on                                    ? "MAKO"
                                                     : "Off";
    rows[LIVE_FRAME_GEN].adjustable = false;
    rows[LIVE_MAKO_SCALER].primary = "MAKO Scaler";
    rows[LIVE_MAKO_SCALER].value = on_off(cc.switch_mako_scaler);
    rows[LIVE_MAKO_SHARPNESS].primary = "MAKO sharpness";
    rows[LIVE_MAKO_SHARPNESS].value = fmt::format("{}%", std::clamp(cc.switch_mako_sharpness, 0, 100));
    rows[LIVE_MAKO_SMAA].primary = "MAKO SMAA";
    rows[LIVE_MAKO_SMAA].value = on_off(cc.switch_mako_smaa);
    rows[LIVE_LSFG_MODE].primary = "Mode";
    rows[LIVE_LSFG_MODE].value = cc.switch_lsfg_mode == "fixed" ? "Fixed" : "Adaptive";
    rows[LIVE_LSFG_MULTIPLIER].primary = "Multiplier";
    rows[LIVE_LSFG_MULTIPLIER].value = fmt::format("{}x", std::clamp(cc.switch_lsfg_multiplier, 2, 4));
    rows[LIVE_LSFG_TARGET_FPS].primary = "Adaptive target";
    rows[LIVE_LSFG_TARGET_FPS].value = cc.switch_lsfg_target_fps <= 0 ? "Auto" : fmt::format("{} FPS", cc.switch_lsfg_target_fps);
    rows[LIVE_LSFG_FLOW].primary = "Flow resolution";
    rows[LIVE_LSFG_FLOW].value = cc.switch_lsfg_flow_scale >= 1.0f ? "100%" : cc.switch_lsfg_flow_scale >= 0.5f ? "50%"
                                                                                                                : "25%";
    rows[LIVE_LSFG_PERFORMANCE].primary = "Performance mode";
    rows[LIVE_LSFG_PERFORMANCE].value = on_off(cc.switch_lsfg_performance);
#ifdef __SWITCH2__
    rows[LIVE_LSFG_FP16].primary = "Half-precision FP16";
    rows[LIVE_LSFG_FP16].value = on_off(cc.switch_lsfg_fp16);
    rows[LIVE_LSFG_120HZ].primary = "120 Hz Docked Mode";
    rows[LIVE_LSFG_120HZ].value = on_off(cc.switch_lsfg_120hz);
#endif
    rows[LIVE_VSYNC].primary = "VSync";
    rows[LIVE_VSYNC].value = on_off(cc.v_sync);
    rows[LIVE_STRETCH].primary = "Stretch to screen";
    rows[LIVE_STRETCH].value = on_off(cc.stretch_the_display_area);
    rows[LIVE_VBLANK_RATE].primary = "Vblank rate";
    rows[LIVE_VBLANK_RATE].value = cc.vblank_rate > 60 ? "120 Hz" : "60 Hz";
    rows[LIVE_SURFACE_SYNC].primary = "Surface sync";
    rows[LIVE_SURFACE_SYNC].value = on_off(!cc.disable_surface_sync);
    rows[LIVE_SURFACE_SYNC_COVERS].primary = "Surface sync covers";
    rows[LIVE_SURFACE_SYNC_COVERS].value = cc.surface_sync_max_pixels <= 0 ? "Everything"
        : cc.surface_sync_max_pixels <= 16384                              ? "Small passes"
                                                                           : "Medium passes";
    rows[LIVE_TOUCH_POINTER].primary = "Stick as touch pointer";
    rows[LIVE_TOUCH_POINTER].value = on_off(touch_pointer);
    const int touch_buttons = touch_buttons_used(g_game_touch_buttons);
    rows[LIVE_TOUCH_BUTTONS].primary = "Touch buttons";
    rows[LIVE_TOUCH_BUTTONS].value = touch_buttons == 0 ? overlay::words("None")
        : touch_buttons == 1                           ? overlay::words("1 button")
                                                       : overlay::words_of("{} buttons", std::to_string(touch_buttons));
    rows[LIVE_TOUCH_BUTTONS].adjustable = false;
    rows[LIVE_AUDIO_VOLUME].primary = "Audio volume";
    rows[LIVE_AUDIO_VOLUME].value = fmt::format("{}%", cc.audio_volume);
    rows[LIVE_PERF_OVERLAY].primary = "Performance overlay";
    rows[LIVE_PERF_OVERLAY].value = on_off(emuenv.cfg.performance_overlay);

    const int detail = std::clamp(emuenv.cfg.performance_overlay_detail, 0,
        static_cast<int>(detail_names.size()) - 1);
    rows[LIVE_PERF_DETAIL].primary = "Overlay detail";
    rows[LIVE_PERF_DETAIL].value = detail_names[static_cast<size_t>(detail)];

    const int position = std::clamp(emuenv.cfg.performance_overlay_position, 0,
        static_cast<int>(position_names.size()) - 1);
    rows[LIVE_PERF_POSITION].primary = "Overlay position";
    rows[LIVE_PERF_POSITION].value = position_names[static_cast<size_t>(position)];

    std::vector<overlay::list_row> shown;
    for (const int setting : ids)
        shown.push_back(std::move(rows[static_cast<size_t>(setting)]));
    return shown;
}

static std::vector<overlay::list_row> build_live_setting_rows(EmuEnvState &emuenv, bool touch_pointer) {
    return build_live_setting_rows_for(emuenv, touch_pointer, shown_live_settings(emuenv));
}

static std::vector<overlay::list_row> build_live_framegen_rows(EmuEnvState &emuenv) {
    return build_live_setting_rows_for(emuenv, false, shown_live_framegen_settings(emuenv));
}

// Applies exactly the field that changed, rather than going through
// app::apply_runtime_settings(): that re-applies the locale and the texture
// replacement state too, neither of which this menu touches, and both of which
// are read by the render thread. Returns false for a row that is not adjustable.
static bool adjust_live_setting(EmuEnvState &emuenv, int setting, int direction) {
    auto &cc = emuenv.cfg.current_config;
    auto *renderer = emuenv.renderer.get();
    const auto cycle = [direction](int value, int count) {
        return (value + direction + count) % count;
    };

    switch (setting) {
    case LIVE_SWAP_AB:
        cc.switch_swap_ab = !cc.switch_swap_ab;
        break;
    case LIVE_SWAP_SHOULDERS:
        cc.switch_swap_shoulders = !cc.switch_swap_shoulders;
        // The rear touchpad sits on whichever pair is not L/R: its buttons
        // follow the swap, or both pairs end up taken.
        switch_configure_touch(emuenv);
        break;
    case LIVE_SURFACE_SYNC_COVERS: {
        static constexpr int ranges[] = { 0, 16384, 65536 };
        int current = 0;
        for (int i = 0; i < 3; i++)
            if (cc.surface_sync_max_pixels == ranges[i])
                current = i;
        cc.surface_sync_max_pixels = ranges[cycle(current, 3)];
        if (renderer)
            renderer->set_surface_sync_max_pixels(cc.surface_sync_max_pixels);
        break;
    }
    case LIVE_SCREEN_FILTER: {
        const auto filters = supported_screen_filters(emuenv);
        int current = 0;
        for (size_t i = 0; i < filters.size(); ++i) {
            if (cc.screen_filter == filters[i]) {
                current = static_cast<int>(i);
                break;
            }
        }
        cc.screen_filter = filters[static_cast<size_t>(cycle(current, static_cast<int>(filters.size())))];
        if (renderer)
            renderer->set_screen_filter(cc.screen_filter);
        break;
    }
    case LIVE_FSR_SHARPNESS:
        cc.fsr_sharpness = static_cast<float>(std::clamp(static_cast<int>(std::lround(cc.fsr_sharpness * 10.f)) + direction, 0, 20)) / 10.f;
        if (renderer)
            renderer->set_fsr_sharpness(cc.fsr_sharpness);
        break;
    case LIVE_MAKO_SCALER:
        cc.switch_mako_scaler = !cc.switch_mako_scaler;
        if (renderer) {
            renderer->set_mako_scaler(cc.switch_mako_scaler);
            renderer->async_flip_requested.store(true, std::memory_order_release);
        }
        break;
    case LIVE_MAKO_SHARPNESS:
        cc.switch_mako_sharpness = std::clamp(cc.switch_mako_sharpness + direction * 5, 0, 100);
        if (renderer) {
            renderer->set_mako_sharpness(cc.switch_mako_sharpness);
            renderer->async_flip_requested.store(true, std::memory_order_release);
        }
        break;
    case LIVE_MAKO_SMAA:
        cc.switch_mako_smaa = !cc.switch_mako_smaa;
        if (renderer) {
            renderer->set_mako_smaa(cc.switch_mako_smaa);
            renderer->async_flip_requested.store(true, std::memory_order_release);
        }
        break;
    case LIVE_FRAME_GEN:
        return false;
    case LIVE_LSFG_MODE:
        cc.switch_lsfg_mode = cc.switch_lsfg_mode == "fixed" ? "adaptive" : "fixed";
        renderer::lsfg_config::set_from_config(cc);
        break;
    case LIVE_LSFG_MULTIPLIER:
        cc.switch_lsfg_multiplier = cycle(std::clamp(cc.switch_lsfg_multiplier, 2, 4) - 2, 3) + 2;
        renderer::lsfg_config::set_from_config(cc);
        break;
    case LIVE_LSFG_TARGET_FPS: {
#ifdef __SWITCH2__
        static constexpr int targets[] = { 0, 60, 90, 120 };
#else
        static constexpr int targets[] = { 0, 60 };
#endif
        constexpr int count = static_cast<int>(sizeof(targets) / sizeof(targets[0]));
        int current = 0;
        for (int i = 0; i < count; i++)
            if (cc.switch_lsfg_target_fps == targets[i])
                current = i;
        cc.switch_lsfg_target_fps = targets[cycle(current, count)];
        renderer::lsfg_config::set_from_config(cc);
        break;
    }
    case LIVE_LSFG_FLOW: {
        static constexpr float flows[] = { 0.25f, 0.5f, 1.0f };
        const int current = cc.switch_lsfg_flow_scale >= 1.0f ? 2 : cc.switch_lsfg_flow_scale >= 0.5f ? 1
                                                                                                      : 0;
        cc.switch_lsfg_flow_scale = flows[cycle(current, 3)];
        renderer::lsfg_config::set_from_config(cc);
        break;
    }
    case LIVE_LSFG_PERFORMANCE:
        cc.switch_lsfg_performance = !cc.switch_lsfg_performance;
        renderer::lsfg_config::set_from_config(cc);
        break;
#ifdef __SWITCH2__
    case LIVE_LSFG_FP16:
        cc.switch_lsfg_fp16 = !cc.switch_lsfg_fp16;
        renderer::lsfg_config::set_from_config(cc);
        break;
    case LIVE_LSFG_120HZ:
        cc.switch_lsfg_120hz = !cc.switch_lsfg_120hz;
        renderer::lsfg_config::set_from_config(cc);
        break;
#endif
    case LIVE_VSYNC:
        cc.v_sync = !cc.v_sync;
        if (renderer)
            renderer->set_vsync_state(cc.v_sync);
        break;
    case LIVE_STRETCH:
        cc.stretch_the_display_area = !cc.stretch_the_display_area;
        if (renderer)
            renderer->set_stretch_display(cc.stretch_the_display_area);
        break;
    case LIVE_VBLANK_RATE:
        // 120 vblanks a second let a game that waits for two of them run at 60 fps
        cc.vblank_rate = cc.vblank_rate > 60 ? 60 : 120;
        emuenv.display.vblank_rate = cc.vblank_rate;
        update_guest_frame_rate(emuenv);
        break;
    case LIVE_SURFACE_SYNC:
        cc.disable_surface_sync = !cc.disable_surface_sync;
        if (renderer)
            renderer->set_surface_sync_state(cc.disable_surface_sync);
        break;
    case LIVE_AUDIO_VOLUME:
        cc.audio_volume = std::clamp(cc.audio_volume + direction * 5, 0, 100);
        emuenv.audio.set_global_volume(cc.audio_volume / 100.f);
        break;
    case LIVE_PERF_OVERLAY:
        emuenv.cfg.performance_overlay = !emuenv.cfg.performance_overlay;
        app::sync_perf_overlay_config(emuenv);
        break;
    case LIVE_PERF_DETAIL:
        emuenv.cfg.performance_overlay_detail = cycle(emuenv.cfg.performance_overlay_detail, 4);
        app::sync_perf_overlay_config(emuenv);
        break;
    case LIVE_PERF_POSITION:
        emuenv.cfg.performance_overlay_position = cycle(emuenv.cfg.performance_overlay_position, 6);
        app::sync_perf_overlay_config(emuenv);
        break;
    default:
        return false;
    }

    return true;
}

// The Touch buttons screen (in-game Settings > Touch buttons): the paused game
// with a ring the stick or a finger puts on a spot, and the button pressed next
// taps that spot from then on. Spots are kept as the Vita's touch coordinates
// (1920x1088); the screen draws them at half that, in the overlay's 960x544.
struct TouchEditor {
    touch_mapping::Bindings bindings{};
    bool rear = false; // the rear touchpad is shown
    float x = 480.f, y = 272.f; // the ring
    bool listening = false; // the next button goes at the ring
    int listen_slot = -1; // ... in place of this spot's
    double listen_start = 0.0;
    bool dirty = false;
    int repeat = 0; // frames a D-pad direction has been held
    // A finger: where it went down and what on.
    bool finger = false;
    float fx0 = 0.f, fy0 = 0.f;
    bool moved = false;
    int grabbed = -1; // a spot it carries
    float grab_dx = 0.f, grab_dy = 0.f;
    int tab = -1; // a panel's tab
    std::string hint; // a button's hint ("A", "X", "B")
    int redraw = 0; // frames to draw again after a change (an overlay refresh can be skipped)
};

static touch_mapping::Panel touch_editor_panel(const TouchEditor &editor) {
    return editor.rear ? touch_mapping::Panel::Rear : touch_mapping::Panel::Front;
}

static float touch_editor_top(const TouchEditor &editor) {
    return touch_mapping::min_y(touch_editor_panel(editor)) * 0.5f;
}

static float touch_editor_bottom(const TouchEditor &editor) {
    return touch_mapping::max_y(touch_editor_panel(editor)) * 0.5f;
}

// The spot on the shown panel nearest (x, y) within `reach`, or -1.
static int touch_editor_spot_at(const TouchEditor &editor, float x, float y, float reach) {
    int best = -1;
    for (size_t i = 0; i < editor.bindings.size(); ++i) {
        const touch_mapping::Binding &b = editor.bindings[i];
        if (b.button == touch_mapping::Button::None || b.panel != touch_editor_panel(editor))
            continue;
        const float d = std::hypot(b.x * 0.5f - x, b.y * 0.5f - y);
        if (d < reach) {
            reach = d;
            best = static_cast<int>(i);
        }
    }
    return best;
}

static void touch_editor_move_spot(TouchEditor &editor, int slot, float x, float y) {
    touch_mapping::Binding &b = editor.bindings[static_cast<size_t>(slot)];
    b.x = std::clamp(static_cast<int>(std::lround(x * 2.f)), 0, touch_mapping::max_x);
    b.y = std::clamp(static_cast<int>(std::lround(y * 2.f)), touch_mapping::min_y(b.panel), touch_mapping::max_y(b.panel));
}

// How a button shows in its spot's disc: its name, or the D-pad's and +/-'s pictures.
static void touch_button_look(touch_mapping::Button button, std::string &name, std::string &glyph) {
    using B = touch_mapping::Button;
    static constexpr std::array<const char *, static_cast<size_t>(B::Count)> names = {
        "", "A", "B", "X", "Y", "L", "R", "ZL", "ZR", "LS", "RS", "", "", "", "", "", ""
    };
    name = names[static_cast<size_t>(button)];
    switch (button) {
    case B::Up: glyph = "qm_pad_up.png"; break;
    case B::Down: glyph = "qm_pad_down.png"; break;
    case B::Left: glyph = "qm_pad_left.png"; break;
    case B::Right: glyph = "qm_pad_right.png"; break;
    case B::Plus: glyph = "qm_plus.png"; break;
    case B::Minus: glyph = "qm_minus.png"; break;
    default: glyph.clear(); break;
    }
}

static overlay::touch_editor_view touch_editor_view_of(const TouchEditor &editor, double now) {
    overlay::touch_editor_view view;
    const int focused = editor.listening ? editor.listen_slot
        : editor.grabbed >= 0            ? editor.grabbed
                                         : touch_editor_spot_at(editor, editor.x, editor.y, 16.f);
    for (size_t i = 0; i < editor.bindings.size(); ++i) {
        const touch_mapping::Binding &b = editor.bindings[i];
        if (b.button == touch_mapping::Button::None)
            continue;
        view.count++;
        if (b.panel != touch_editor_panel(editor))
            continue;
        overlay::touch_spot spot;
        touch_button_look(b.button, spot.name, spot.glyph);
        spot.x = b.x * 0.5f;
        spot.y = b.y * 0.5f;
        if (static_cast<int>(i) == focused)
            view.focused = static_cast<int>(view.spots.size());
        view.spots.push_back(std::move(spot));
    }
    view.ring_x = editor.x;
    view.ring_y = editor.y;
    view.listening = editor.listening;
    view.pulse = editor.listening ? 0.5f - 0.5f * static_cast<float>(std::cos((now - editor.listen_start) * 6.283185307179586 / 1.2)) : 0.f;
    view.rear = editor.rear;
    view.dragging = editor.finger && editor.tab < 0;
    view.max = static_cast<int>(touch_mapping::slot_count);
    if (!editor.listening) {
        if (view.focused >= 0)
            view.hints = { { "A", "Change button" }, { "X", "Remove" }, { "B", "Done" } };
        else
            view.hints = { { "A", "Put a button here" }, { "B", "Done" } };
    }
    return view;
}

// Panel pixels (1280x720) -> the window -> the overlay's 960x544, as the game's touch maps.
static bool switch_touch_to_menu(const EmuEnvState &emuenv, float x, float y, float &vx, float &vy) {
    const auto &display = emuenv.display;
    if (display.viewport_w <= 0.f || display.viewport_h <= 0.f)
        return false;
    const float px = x / 1280.f * display.viewport_drawable_w;
    const float py = y / 720.f * display.viewport_drawable_h;
    vx = (px - display.viewport_x) / display.viewport_w * 960.f;
    vy = (py - display.viewport_y) / display.viewport_h * 544.f;
    return true;
}

// The list opens with the master switch, then the cheats in file order.
static constexpr int CHEAT_ROW_MASTER = 0;
static constexpr int CHEAT_ROW_FIRST = 1;

static std::vector<overlay::list_row> build_cheat_rows(EmuEnvState &emuenv, const cheat::CheatFile &file) {
    const bool master = emuenv.cfg.enable_cheats;
    std::vector<overlay::list_row> rows;
    rows.reserve(file.cheats.size() + CHEAT_ROW_FIRST);

    overlay::list_row master_row;
    master_row.primary = "Enable cheats";
    const bool bundled = !file.path.empty() && file.path.parent_path() == emuenv.bundled_cheat_path;
    master_row.secondary = file.header.empty() ? fs_utils::path_to_utf8(file.path.filename()) : file.header;
    master_row.secondary += "    " + overlay::words(bundled ? "Built-in database" : "From the cheats folder on the SD card");
    master_row.value = on_off(master);
    rows.push_back(std::move(master_row));

    for (const auto &cheat : file.cheats) {
        overlay::list_row row;
        row.primary = cheat.name;
        row.secondary = cheat.lines.size() == 1 ? overlay::words("1 code line") : overlay::words_of("{} code lines", std::to_string(cheat.lines.size()));
        if (cheat.broken)
            row.secondary += "    " + overlay::words("Could not be applied, see the log");
        row.value = on_off(cheat.enabled);
        row.dimmed = !master || cheat.broken;
        rows.push_back(std::move(row));
    }
    return rows;
}

static bool switch_lsfg_available(const EmuEnvState &emuenv) {
    if (emuenv.backend_renderer == renderer::Backend::Deko3D)
        return renderer::deko3d::lsfg::is_available();
    return emuenv.backend_renderer == renderer::Backend::Vulkan && renderer::vulkan::lsfg::is_available();
}

static bool switch_lsfg_enabled(const EmuEnvState &emuenv) {
    return emuenv.backend_renderer == renderer::Backend::Deko3D ? renderer::deko3d::lsfg::is_enabled() : renderer::vulkan::lsfg::is_enabled();
}

static bool switch_request_lsfg(const EmuEnvState &emuenv, const bool enabled) {
    return emuenv.backend_renderer == renderer::Backend::Deko3D ? renderer::deko3d::lsfg::request_enabled(enabled)
                                                                : renderer::vulkan::lsfg::request_enabled(enabled);
}

static std::shared_ptr<overlay::pause_overlay> show_switch_quick_menu(EmuEnvState &emuenv,
    app::AppSessionController &controller, SwitchTouchTracker &touch_tracker, int selection,
    int virtual_mouse) {
    if (!emuenv.renderer || !emuenv.renderer->overlay_manager)
        return {};
    controller.set_pause_reason(app::AppSessionPauseReason::Menu, true);

    // Created once per session and kept: remove() defers to a type-keyed queue
    // when the list is busy, and a deferred removal applied after the next
    // create would take the new overlay with it.
    load_menu_words(emuenv);
    auto *manager = emuenv.renderer->overlay_manager;
    auto menu = manager->get<overlay::pause_overlay>();
    if (!menu)
        menu = manager->create<overlay::pause_overlay>();
    menu->visible = true;
    const bool lsfg_available = switch_lsfg_available(emuenv);
    menu->set_switch_menu(true, selection,
        lsfg_available,
        lsfg_available && switch_lsfg_enabled(emuenv),
        virtual_mouse);
    menu->set_switch_menu_cheats(!cheat::snapshot(emuenv.cheat).cheats.empty());
    clear_switch_controller_input(emuenv);
    emuenv.touch.finger_count = 0;
    touch_tracker.reset();
    // The guest is suspended, so no further command list will arrive; ask for a
    // present so the render thread leaves its wait and draws the menu.
    emuenv.renderer->async_flip_requested.store(true, std::memory_order_release);
    emuenv.renderer->command_buffer_queue.wake();
    return menu;
}

// The game's own trophy set alone (sce_sys/trophy/<NP communication ID> in its folder).
static std::vector<SwitchTrophyGroup> load_game_trophies(EmuEnvState &emuenv) {
    std::vector<SwitchTrophyGroup> groups;
    const np::trophy::CollectionSource source = switch_trophy_source(emuenv);
    std::error_code error;
    const fs::path trophy_dir = emuenv.vita_fs_path / "ux0/app" / emuenv.io.app_path / "sce_sys/trophy";
    for (fs::directory_iterator it(trophy_dir, error), end; !error && it != end; it.increment(error)) {
        const std::string id = it->path().filename().string();
        // (only once the game has set its trophies up)
        std::error_code missing;
        if (fs::exists(emuenv.vita_fs_path / "ux0/user" / source.user_id / "trophy/conf" / id, missing) && load_switch_trophy_group(source, id, groups))
            break;
    }
    return groups;
}

// The menu's header (the game) and its Trophies card (progress and the newest).
static void fill_switch_quick_menu(EmuEnvState &emuenv, overlay::pause_overlay &menu, const std::vector<SwitchTrophyGroup> &game_trophies) {
    overlay::quick_menu_game game;
    game.title = chosen_name(emuenv.io.title_id);
    if (game.title.empty())
        game.title = emuenv.current_app_title.empty() ? emuenv.io.title_id : emuenv.current_app_title;
    game.detail = emuenv.io.title_id;
    if (!emuenv.app_info.app_version.empty())
        game.detail += "      " + emuenv.app_info.app_version;
    game.icon_path = (emuenv.vita_fs_path / "ux0/app" / emuenv.io.app_path / "sce_sys/icon0.png").string();
    menu.set_switch_menu_game(game);

    overlay::quick_menu_trophies trophies;
    if (!game_trophies.empty()) {
        const SwitchTrophyGroup &group = game_trophies.front();
        trophies.available = true;
        trophies.unlocked = group.unlocked;
        trophies.total = group.total;
        std::vector<const SwitchTrophyEntry *> earned;
        for (const auto &trophy : group.trophies)
            if (trophy.earned)
                earned.push_back(&trophy);
        std::stable_sort(earned.begin(), earned.end(), [](const auto *a, const auto *b) { return a->timestamp > b->timestamp; });
        for (size_t i = 0; i < earned.size() && i < 3; i++)
            trophies.recent.push_back({ earned[i]->name, earned[i]->icon_path });
    }
    menu.set_switch_menu_trophies(trophies);
    const auto cheats = cheat::snapshot(emuenv.cheat);
    menu.set_switch_menu_cheats(!cheats.cheats.empty(), static_cast<int>(cheats.cheats.size()));
}

// The quick menu as it opens first, drawn once: its letters and pictures are ready then.
static std::shared_ptr<overlay::pause_overlay> make_switch_quick_menu(EmuEnvState &emuenv) {
    load_menu_words(emuenv);
    auto menu = std::make_shared<overlay::pause_overlay>();
    menu->set_switch_menu(true, 0, switch_lsfg_available(emuenv));
    fill_switch_quick_menu(emuenv, *menu, {});
    menu->get_compiled();
    menu->set_list("Settings", overlay::words("Changes are saved for this game."), build_live_setting_rows(emuenv, false), 0,
        { { "A", "change" }, { "B", "back" } });
    menu->get_compiled();
    menu->close_list();
    menu->set_switch_menu(false);
    menu->visible = false;
    return menu;
}

static void hide_switch_quick_menu(app::AppSessionController &controller,
    const std::shared_ptr<overlay::pause_overlay> &menu) {
    if (menu) {
        menu->set_switch_menu(false);
        menu->visible = false;
        menu->refresh();
    }
    controller.set_pause_reason(app::AppSessionPauseReason::Menu, false);
    if (auto *emuenv = get_emuenv(); emuenv && emuenv->renderer) {
        emuenv->renderer->async_flip_requested.store(true, std::memory_order_release);
        emuenv->renderer->command_buffer_queue.wake();
    }
}

// Without it "Close" in the HOME Menu ends the process where it is. With it appletMainLoop() returns false and the
// system waits up to 15 seconds, for the play time, the shader caches and a save that is being written.
class ExitLock {
public:
    ExitLock() {
        g_exit_locked = R_SUCCEEDED(appletLockExit());
    }
    ~ExitLock() {
#ifdef __SWITCH2__
        if (g_exit_locked.exchange(false))
            nx2ExitReleaseLockLast();
#else
        release_exit_lock();
#endif
    }
    ExitLock(const ExitLock &) = delete;
    ExitLock &operator=(const ExitLock &) = delete;
};

// Per-game boot + event loop. Mirrors main_android.cpp's SDL_main body without
// the JNI/IME plumbing.
SwitchRunResult run_game(const std::string &title_id, NWindow *nwindow,
    [[maybe_unused]] bool keep_cpu_boost) {
    SwitchRunResult result{};
    result.title_id = title_id;
    // After the last consoleExit, which resets the stderr device libnx owns.
    switch_capture_stderr();
#ifdef VITA3K_SWITCH32
    // stdout still points at the closed text console too (and the core restarts
    // into the menu after a game, so it is never restored).
    switch_detach_console_output();
#endif
    auto *emuenv = get_emuenv();
    auto *session_controller = get_app_session_controller();
    if (!emuenv || !session_controller) {
        LOG_ERROR("Emulator not initialized");
        result.exit_code = -1;
        return result;
    }

    AppLaunchRequest launch_request{
        .app_path = title_id,
    };
#ifdef VITA3K_SWITCH32
    if (auto load_exec = take_load_exec_request(title_id)) {
        LOG_INFO("LoadExec: starting {} in a fresh start", load_exec->self_path);
        launch_request = std::move(*load_exec);
    }
#endif
    bool relaunch_requested = false;

    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    PadState pad;
    padInitializeDefault(&pad);
    SwitchSixAxis six_axis;
    SwitchLifecycleState lifecycle;
    ScopedSwitchAppletHook applet_hook(lifecycle);

    do {
        relaunch_requested = false;
#ifdef __SWITCH2__
        std::optional<SwitchCpuBoost> game_boost;
        if (keep_cpu_boost)
            game_boost.emplace("gameplay");
        const auto boost_active = [&] { return game_boost && game_boost->is_active(); };
#endif
        SwitchFrameHost frame_host(nwindow);
        std::optional<AppLaunchRequest> pending_launch_request;

        const auto cleanup_launch = [&](const app::AppSessionStopReason reason) {
            // Teardown was the one unlogged stretch of the exit path, so a hang in
            // it produced a log that simply stopped. These are warn level and set a
            // crash breadcrumb, so they survive an unflushed buffer.
            logging::set_crash_breadcrumb("stopping the session");
            LOG_WARN("[shutdown] stopping the session");
#ifdef VITA3K_SWITCH32
            // A session that never stops left its last frame up as if the game had
            // frozen (To LOVE-Ru Darkness after a crash): the watchdog leaves it after 15 s.
            snprintf(g_teardown_title, sizeof(g_teardown_title), "%s", title_id.c_str());
            g_teardown_exit_code = result.exit_code;
            g_teardown_exiting.store(result.action == SwitchFrontendAction::ExitApplication, std::memory_order_relaxed);
            SWITCH32_BOOT_NOTE("teardown: stopping the session");
            switch32_teardown_watch(teardown_stuck);
            // A game thread looping in the game's own code does not stop (To LOVE-Ru
            // Darkness: the exit to the menu froze). Nothing after it needs to finish
            // when the next step is a fresh start anyway, and the game's files are
            // written through as it goes: the session ends as a game's end does.
            switch_set_threads_stuck(*emuenv, [](const std::string &names) {
                LOG_WARN("[shutdown] the game's threads {} did not stop; leaving the session", names);
                switch32_boot_note("teardown: the game's threads %.120s did not stop", names.c_str());
                leave_session(g_teardown_exit_code,
                    g_teardown_exiting.load(std::memory_order_relaxed) ? "teardown: exiting" : "teardown: restarting into the menu");
            });
#endif
            // Every Vulkan call fails once the device is lost, teardown
            // included. Keep unwinding: taking the process down here would lose
            // the return to the launcher.
            try {
                session_controller->stop(reason);
            } catch (const std::exception &error) {
                LOG_ERROR("[shutdown] session teardown failed: {}", error.what());
            }
            logging::set_crash_breadcrumb("shutting down SDL");
            LOG_WARN("[shutdown] shutting down SDL");
            SDL_Quit();
            logging::set_crash_breadcrumb("session torn down");
            LOG_WARN("[shutdown] session torn down");
#ifdef VITA3K_SWITCH32
            switch32_teardown_watch(nullptr);
            SWITCH32_BOOT_NOTE("teardown: done");
#endif
        };


        // Video is provided directly through libnx Vulkan or EGL, audio by the selected native backend,
        // and controller/touch input by libnx. SDL still owns the event queue and
        // main-loop timing used by the platform-agnostic frontend.
        if (!SDL_Init(SDL_INIT_EVENTS)) {
            LOG_ERROR("SDL_Init failed: {}", SDL_GetError());
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        LOG_INFO("Switch controller input initialized through libnx HID");

        SWITCH32_BOOT_WATCH(1);
        SWITCH32_BOOT_NOTE("game: starting %s", launch_request.app_path.c_str());
#ifdef VITA3K_NATIVE_CPU
        // Before the game's threads exist (ThreadState::init reads it).
        switch_fast_imports_enabled = emuenv->cfg.switch_fast_imports;
        LOG_INFO("Fast imports: {}", switch_fast_imports_enabled ? "on" : "off");
#endif
        if (!session_controller->begin_launch(launch_request, launch_request.reason != AppLaunchReason::LoadExec)) {
            LOG_ERROR("Could not find app '{}' in apps list.", launch_request.app_path);
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        // A port that brings the PowerVR driver (PVR_PSP2) draws through Mesa's OpenGL ES
        // on its own threads (modules/PvrPsp2): Vista's renderer is Vulkan then, so the
        // game's context is nouveau's only one, and its threads get room for Mesa's compiler.
        if (pvr_psp2_prepare_launch(*emuenv, launch_request.app_path))
            SWITCH32_BOOT_NOTE("game: PowerVR driver port, Vulkan renderer");

        if (emuenv->backend_renderer == renderer::Backend::Vulkan && !emuenv->vulkan_device_info) {
#ifdef __SWITCH2__
            nx2MesaGpuRecover();
#endif
#ifdef VITA3K_SWITCH32
            // Opening the GPU for NVK right after the previous process sometimes never
            // comes back (libnx's nv clean-up waiting on its transfer memory). The game is
            // asked for again first, so the start-up watchdog can start over into it
            // (switch32_support.c, at most twice in a row).
            if (FILE *f = std::fopen(SWITCH32_LAUNCH_REQUEST_PATH, "w")) {
                std::fprintf(f, "%s\n", launch_request.app_path.c_str());
                std::fclose(f);
            }
            SWITCH32_BOOT_NOTE("game: listing Vulkan devices");
#endif
            emuenv->vulkan_device_info = std::make_unique<renderer::VulkanDeviceInfo>(renderer::enumerate_vulkan_devices());
#ifdef VITA3K_SWITCH32
            std::remove(SWITCH32_LAUNCH_REQUEST_PATH);
            std::remove(VITA3K_SWITCH_SD_DIR ".gpu_retries");
            SWITCH32_BOOT_NOTE("game: Vulkan devices listed");
#endif
        }

        load_game_touch_buttons(*emuenv, emuenv->io.app_path.empty() ? launch_request.app_path : emuenv->io.app_path);
        switch_configure_touch(*emuenv);

        if (!frame_host.initialize_for_backend(
                emuenv->backend_renderer, emuenv->cfg.current_config.backend_renderer,
                emuenv->cfg.current_config.spirv_shader, emuenv->cfg.switch_gl_thread)) {
            LOG_ERROR("Failed to initialize the selected Switch graphics backend '{}'.",
                emuenv->cfg.current_config.backend_renderer);
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        SWITCH32_BOOT_NOTE("game: graphics up");
        // Vulkan reports a driver that cannot start by throwing; the game then
        // runs on OpenGL instead of ending here.
        std::string renderer_error;
        bool renderer_ok = false;
        try {
            renderer_ok = session_controller->initialize_renderer(frame_host);
        } catch (const std::exception &error) {
            renderer_error = error.what();
        }
        if (!renderer_ok && emuenv->backend_renderer == renderer::Backend::Vulkan) {
            LOG_ERROR("Vulkan could not start ({}); using OpenGL", renderer_error.empty() ? "see above" : renderer_error);
            SWITCH32_BOOT_NOTE("game: Vulkan failed (%s), using OpenGL", renderer_error.c_str());
            // A half-made Vulkan state is not safe to tear down: it is left.
            (void)emuenv->renderer.release();
            emuenv->backend_renderer = renderer::Backend::OpenGL;
            renderer_ok = frame_host.initialize_for_backend(renderer::Backend::OpenGL, "OpenGL",
                              emuenv->cfg.current_config.spirv_shader, emuenv->cfg.switch_gl_thread)
                && session_controller->initialize_renderer(frame_host);
        }
        if (!renderer_ok) {
            LOG_ERROR("Failed to initialise renderer.");
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        SWITCH32_BOOT_NOTE("game: renderer up");
        // Handheld, the system runs a game's GPU at 307.2 MHz unless it asks
        // for more; 460.8 MHz (CPU and memory unchanged) is the fastest
        // handheld profile it offers games. Emulated scenes cost the GPU
        // several times what they cost the Vita's. Docked is 768 MHz already.
        if (emuenv->cfg.switch_handheld_gpu_boost) {
            static constexpr u32 HANDHELD_GPU_460 = 0x92220007; // CPU 1020, GPU 460.8, memory 1600 MHz
            const Result apm_rc = apmInitialize();
            const Result set_rc = R_SUCCEEDED(apm_rc)
                ? apmSetPerformanceConfiguration(ApmPerformanceMode_Normal, HANDHELD_GPU_460)
                : apm_rc;
            // The session stays open: the request lasts as long as it does.
            if (R_SUCCEEDED(set_rc))
                LOG_INFO("Handheld GPU profile: 460.8 MHz");
            else
                LOG_WARN("Could not select the 460.8 MHz handheld GPU profile (0x{:X})", set_rc);
        }
        if (!session_controller->initialize_runtime()) {
            LOG_ERROR("Failed late initialisation.");
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        SWITCH32_BOOT_NOTE("game: runtime up (guest memory ready), loading");
        SWITCH32_BOOT_WATCH(0);
        if (!session_controller->load_and_run()) {
            SWITCH32_BOOT_NOTE("game: load_and_run returned false");
            LOG_ERROR("Failed to load or start the app session.");
            cleanup_launch(app::AppSessionStopReason::LaunchFailure);
            result.exit_code = -1;
            return result;
        }

        const ExitLock exit_lock;

        if (auto request = emuenv->take_app_launch_request())
            pending_launch_request = std::move(request);

        LOG_INFO("Game started: {} ({})", emuenv->current_app_title, launch_request.app_path);
        app::LaunchRuntimeMetrics runtime_metrics{};
        // Sampled while running so a steady climb is distinguishable from a
        // single oversized allocation when the host heap runs out.

        bool running = !pending_launch_request.has_value();
#ifdef __SWITCH2__
        // GameShare: the session the launcher asked for starts with the game paused while the matchmaking
        // applet runs. The guest gets a screen of its own on Vulkan (a copy of this one), or mirrors this
        // console with the other renderers. Cancelled: back to the launcher; failed: the game runs without it.
        if (running && nx2GameShareRequested() && !nx2GameShareActive()) {
            static const Nx2GameShareScreen gameshare_screen = {
                [](void *window, int, int, void *user) {
                    auto *env = static_cast<EmuEnvState *>(user);
                    return env->renderer && renderer::vulkan::open_gameshare_screen(*env->renderer, window);
                },
                [](void *user) {
                    auto *env = static_cast<EmuEnvState *>(user);
                    if (env->renderer)
                        renderer::vulkan::close_gameshare_screen(*env->renderer);
                },
                emuenv,
            };
            const bool separate = emuenv->backend_renderer == renderer::Backend::Vulkan;
            char gameshare_error[256]{};
            session_controller->set_pause_reason(app::AppSessionPauseReason::Menu, true);
            const Nx2GameShareResult gameshare = nx2GameShareBegin(separate ? &gameshare_screen : nullptr,
                gameshare_error, sizeof(gameshare_error));
            session_controller->set_pause_reason(app::AppSessionPauseReason::Menu, false);
            if (gameshare == Nx2GameShare_Started) {
                LOG_INFO("GameShare: started ({})", separate ? "guest screen" : "mirrored");
            } else if (gameshare == Nx2GameShare_Cancelled) {
                LOG_INFO("GameShare: matchmaking cancelled");
                result.title_id = launch_request.app_path;
                result.action = SwitchFrontendAction::ReturnToLauncher;
                running = false;
            } else {
                LOG_ERROR("GameShare: {}", gameshare_error);
            }
            nx2GameShareConfigure(false, nx2GameShareSwapRoles());
        }
#endif
        bool quick_menu_open = false;
        int quick_menu_selection = 0;
        QuickMenuScreen quick_menu_screen = QuickMenuScreen::Menu;
        int quick_menu_list_selection = 0;
        int trophy_group_selection = 0;
        int menu_repeat_frames = 0;
        std::vector<SwitchTrophyGroup> trophy_groups;
        // The game's own set (its card opens it), and whether its list was
        // opened from the card (B goes back to the menu) or from all games.
        int game_trophy_group = -1;
        bool trophy_list_direct = false;
        // A finger on the menu: where it went down and where it is.
        struct MenuTouch {
            bool down = false;
            float x0 = 0, y0 = 0, x = 0, y = 0;
            u64 start = 0;
            bool dragging = false; // moving a list (its release is not a tap)
            bool caught = false; // stopped a gliding list (not a tap)
            float last_vy = 0;
        } menu_touch;
        // A list a finger moves glides on after a flick, as the home screen's do.
        vfe::Fling list_fling;
        double list_fling_time = 0.0;
        // A list moved by a finger ticks as each row passes (the move sound),
        // at most every 45 ms so a fast fling does not rattle.
        int list_tick_row = -1;
        double list_tick_time = 0.0;
        // The menu's sounds: the home screen's, made ahead while the game
        // starts, through audout while the menu is up (and a moment after).
        struct MenuSounds {
            vfe::Mixer mixer;
            UiAudioOut out;
            std::thread prepare;
            u64 stop_at = 0; // system tick; 0: playing on
            explicit MenuSounds(const fs::path &assets) {
                // The home screen keeps the made sounds here.
                mixer.set_cache_file(VITA3K_SWITCH_SD_DIR "cache/home/sounds.bin");
                mixer.set_bundle_file((assets / "data/home/sounds.bin").string());
                prepare = std::thread([this] { mixer.prepare(); });
            }
            ~MenuSounds() {
                if (prepare.joinable())
                    prepare.join();
                out.stop();
            }
        } menu_sounds(emuenv->static_assets_path);
        // The menu itself too: making it at its first opening froze the game for a moment.
        struct MenuMaker {
            std::shared_ptr<overlay::pause_overlay> menu;
            std::thread thread;
            explicit MenuMaker(EmuEnvState &emuenv)
                : thread([this, &emuenv] {
                    switch_allow_helper_core("quick menu thread");
                    try {
                        menu = make_switch_quick_menu(emuenv);
                    } catch (const std::exception &error) {
                        LOG_WARN("The quick menu could not be made ahead: {}", error.what());
                    }
                }) {}
            ~MenuMaker() { finish(); }
            void finish() {
                if (thread.joinable())
                    thread.join();
            }
        } menu_maker(*emuenv);
        const auto menu_sound = [&](vfe::Sound sound) {
            if (!emuenv->cfg.switch_ui_sounds)
                return;
            if (!menu_sounds.out.running()) {
                menu_sounds.mixer.resume();
                menu_sounds.out.start(menu_sounds.mixer);
            }
            menu_sounds.stop_at = 0;
            menu_sounds.mixer.play(sound);
        };
        // The menu has gone: its last sound plays out, then audout closes.
        const auto menu_sounds_done = [&] {
            menu_sounds.stop_at = armGetSystemTick() + armNsToTicks(900'000'000ULL);
        };
        cheat::CheatFile cheat_view;
        bool cheats_dirty = false;
        // In-game Settings changes become this game's own settings, as its options on
        // the home screen would make them, written when the list or the menu is left
        // (the game is paused meanwhile). The performance overlay rows are Vista-wide
        // and go to config.yml; the touch pointer is a mode, not a setting.
        bool live_settings_dirty = false;
        bool live_global_dirty = false;
        TouchEditor touch_editor;
        const auto save_live_settings = [&] {
            // The Touch buttons screen's changes: the game's own file, and its
            // touch from now on.
            if (touch_editor.dirty) {
                touch_editor.dirty = false;
                g_game_touch_buttons = touch_editor.bindings;
                save_game_touch_buttons(*emuenv, emuenv->io.app_path);
                switch_configure_touch(*emuenv);
            }
            if (live_settings_dirty) {
                live_settings_dirty = false;
                const bool saved = config::save_custom_config(emuenv->cfg.current_config, emuenv->config_path, emuenv->io.app_path);
                LOG_INFO("In-game settings: {}'s own settings {}", emuenv->io.app_path, saved ? "saved" : "could not be written");
            }
            if (live_global_dirty) {
                live_global_dirty = false;
                if (emuenv->cfg.config_path.empty() || config::serialize_config(emuenv->cfg, emuenv->cfg.config_path) != Success)
                    LOG_WARN("In-game settings: the performance overlay settings could not be saved");
            }
        };
        std::shared_ptr<overlay::pause_overlay> quick_menu_overlay;
        const cheat::JitInvalidate cheat_invalidate = switch_cheat_jit_invalidate(*emuenv);
        SwitchControllerStatus controller_status{};
        SwitchTouchTracker touch_tracker{};
        VirtualMouseState virtual_mouse{};
        // The cursor overlay exists only while the pointer is on, so turning it
        // off leaves nothing of it behind on screen or in the overlay list.
        const auto set_virtual_mouse = [&](bool enabled) {
            virtual_mouse.enabled = enabled;
            virtual_mouse.pressed = false;
            auto *manager = emuenv->renderer ? emuenv->renderer->overlay_manager : nullptr;
            if (!manager)
                return;
            if (enabled) {
                virtual_mouse.cursor = manager->create<VirtualMouseCursor>();
                virtual_mouse.cursor->set_position(virtual_mouse.x, virtual_mouse.y);
            } else {
                manager->remove<VirtualMouseCursor>();
                virtual_mouse.cursor.reset();
            }
        };
        switch_start_preemption_watchdog(*emuenv);

        // Guest process time must not advance while the session is stopped:
        // sceKernelGetProcessTime is a raw wall-clock delta from process_start, so
        // a 30 second HOME visit would hand the guest a 30 second frame delta.
        uint64_t last_loop_tick = switch_guest_clock();
        bool session_was_paused = false;

        // The buttons that went down since the loop last looked at them
        u64 buttons_down = 0;
        // The minimal SDL3 Switch backend doesn't expose either device.
        const auto poll_controller = [&] {
            const bool input_intercepted = quick_menu_open || session_controller->is_paused();
            const SwitchControllerFrame frame = switch_poll_controller(
                *emuenv, pad, six_axis, controller_status, input_intercepted, virtual_mouse);
            buttons_down |= frame.down;
            return frame;
        };
        const auto poll_touch = [&] {
            switch_poll_touch(*emuenv, touch_tracker,
                !quick_menu_open && !session_controller->is_paused(), virtual_mouse);
        };

        while (running) {
            if (!appletMainLoop()) {
                // appletMainLoop() returns false as soon as Horizon requests
                // application exit, which can happen before the hook flag is
                // consumed below. Never reinterpret that exit as a request to
                // return to the launcher.
                lifecycle.exit_requested.store(false, std::memory_order_release);
                LOG_INFO("Applet main loop requested a clean exit");
                result.action = SwitchFrontendAction::ExitApplication;
                break;
            }

#ifdef __SWITCH2__
            nx2GameShareUpdate();
#endif

            if (running && emuenv->renderer && emuenv->renderer->device_lost.load(std::memory_order_acquire)) {
                LOG_CRITICAL("Closing the session: the GPU device was lost.");
                result.action = SwitchFrontendAction::ExitApplication;
                running = false;
            }

            // B held on the shader preparation screen: back to the home screen, as the
            // quick menu's Home.
            if (running && emuenv->renderer && emuenv->renderer->precompile_back_requested.exchange(false, std::memory_order_acq_rel)) {
                LOG_INFO("Closing the session: back to the home screen from shader preparation");
                save_live_settings();
                result.title_id = launch_request.app_path;
                result.action = SwitchFrontendAction::ReturnToLauncher;
                running = false;
            }

            SDL_Event event;
            while (SDL_PollEvent(&event)) {
                switch (event.type) {
                case SDL_EVENT_QUIT:
                    result.action = SwitchFrontendAction::ExitApplication;
                    running = false;
                    break;
                default:
                    break;
                }
            }

            // Donate the paused time back before the session goes on. The guest
            // still ran in a part of the iterations that paused and resumed it.
            const uint64_t loop_tick = switch_guest_clock();
            const uint64_t loop_gap = loop_tick > last_loop_tick ? loop_tick - last_loop_tick : 0;
            last_loop_tick = loop_tick;
            const bool pause_donated = session_was_paused && session_controller->is_paused();
            if (pause_donated)
                switch_advance_guest_process_start(*emuenv, loop_gap);

            const int focus = lifecycle.focus_state.exchange(-1, std::memory_order_acq_rel);
            if (focus >= 0) {
                const bool background = focus != static_cast<int>(AppletFocusState_InFocus);
                session_controller->set_pause_reason(app::AppSessionPauseReason::Background, background);
                LOG_INFO("Applet focus changed: {}", background ? "background (paused)" : "foreground (resumed)");
#ifdef __SWITCH2__
                if (!background)
                    nx2DisplayReapply();
#endif
            }

            // The freeze can land on either side of the focus event
            constexpr uint64_t freeze_ticks = 100'000;
            const bool session_paused = session_controller->is_paused();
            if (!pause_donated && (session_was_paused || session_paused) && loop_gap > freeze_ticks)
                switch_advance_guest_process_start(*emuenv, loop_gap);
            session_was_paused = session_paused;
            if (lifecycle.operation_mode_changed.exchange(false, std::memory_order_acq_rel)) {
#ifdef __SWITCH2__
                // libounce resized the window for the new mode: the forced present
                // rebuilds the swapchain at the new size.
                nx2DisplayUpdate();
                nx2DisplayReapply();
#else
                // VI rescales the unchanged NWindow to the new panel, so the
                // swapchain does not have to be rebuilt. Force a present so the
                // first frame on the new output is current.
#endif
                if (emuenv->renderer)
                    emuenv->renderer->async_flip_requested.store(true, std::memory_order_release);
            }
#ifdef __SWITCH2__
            // A TV resolution change (docked) or frame generation's 120 Hz output resizes the window too.
            if (nx2DisplayUpdate() && emuenv->renderer)
                emuenv->renderer->async_flip_requested.store(true, std::memory_order_release);
#endif
            if (lifecycle.performance_mode_changed.exchange(false, std::memory_order_acq_rel))
                LOG_INFO("Applet performance mode changed: {}", static_cast<int>(appletGetPerformanceMode()));
            if (lifecycle.exit_requested.exchange(false, std::memory_order_acq_rel)) {
                LOG_INFO("Applet requested a clean exit");
                save_live_settings();
                result.action = SwitchFrontendAction::ExitApplication;
                running = false;
            }

            if (!running)
                break;

            if (!quick_menu_open && ime::has_pending_request()) {
                session_controller->set_pause_reason(app::AppSessionPauseReason::User, true);
                clear_switch_controller_input(*emuenv);
                ime::process_pending_request(*emuenv);
                // The next poll keeps the ones that are held
                controller_status.swallowed = ~u64{ 0 };
                session_controller->set_pause_reason(app::AppSessionPauseReason::User, false);
                lifecycle.focus_state.store(static_cast<int>(appletGetFocusState()), std::memory_order_release);
            }

            // "Right stick while ZL is held" shows where its finger is on the back.
            if (!virtual_mouse.rear_cursor && emuenv->cfg.current_config.switch_rear_touchpad == "stick" && emuenv->renderer
                && emuenv->renderer->overlay_manager)
                virtual_mouse.rear_cursor = emuenv->renderer->overlay_manager->create<RearTouchCursor>();
            SwitchControllerFrame controller = poll_controller();
            controller.down = std::exchange(buttons_down, 0);

            const bool menu_chord = controller.connected
                && (controller.held & (HidNpadButton_L | HidNpadButton_R)) == (HidNpadButton_L | HidNpadButton_R)
                && (controller.down & HidNpadButton_Plus);
            if (menu_chord) {
                if (quick_menu_open) {
                    save_live_settings();
                    menu_sound(vfe::Sound::back);
                    menu_sounds_done();
                    hide_switch_quick_menu(*session_controller, quick_menu_overlay);
                    quick_menu_overlay.reset();
                    quick_menu_open = false;
                    quick_menu_screen = QuickMenuScreen::Menu;
                    trophy_groups.clear();
                } else {
                    quick_menu_selection = 0;
                    quick_menu_screen = QuickMenuScreen::Menu;
                    menu_repeat_frames = 0;
                    list_fling = vfe::Fling{};
                    menu_touch.down = false;
                    menu_maker.finish();
                    if (menu_maker.menu && emuenv->renderer && emuenv->renderer->overlay_manager)
                        emuenv->renderer->overlay_manager->add(menu_maker.menu);
                    menu_maker.menu.reset();
                    quick_menu_overlay = show_switch_quick_menu(
                        *emuenv, *session_controller, touch_tracker, quick_menu_selection,
                        virtual_mouse.menu_mode());
#ifdef __SWITCH2__
                    if (quick_menu_overlay) {
                        quick_menu_overlay->set_switch_menu_cpu_boost(boost_active());
                        quick_menu_overlay->set_switch_menu_gameshare(nx2GameShareActive(), nx2GameShareSwapRoles());
                    }
#endif
                    quick_menu_open = static_cast<bool>(quick_menu_overlay);
                    if (quick_menu_overlay) {
                        // The guest is suspended by now (the Menu pause reason),
                        // so its trophy files can be read.
                        trophy_groups = load_game_trophies(*emuenv);
                        game_trophy_group = trophy_groups.empty() ? -1 : 0;
                        fill_switch_quick_menu(*emuenv, *quick_menu_overlay, trophy_groups);
                        menu_sound(vfe::Sound::open);
                    }
                }
            } else if (quick_menu_open && quick_menu_screen == QuickMenuScreen::TouchButtons) {
                TouchEditor &ed = touch_editor;
                const double now = static_cast<double>(armTicksToNs(armGetSystemTick())) / 1e9;
                static double touch_editor_time = 0.0;
                const float dt = static_cast<float>(std::clamp(now - touch_editor_time, 0.0, 0.05));
                touch_editor_time = now;
                bool changed = false;
                const auto clamp_ring = [&] {
                    ed.x = std::clamp(ed.x, 0.f, 959.5f);
                    ed.y = std::clamp(ed.y, touch_editor_top(ed), touch_editor_bottom(ed));
                };
                const auto free_slot = [&] {
                    for (size_t i = 0; i < ed.bindings.size(); ++i)
                        if (ed.bindings[i].button == touch_mapping::Button::None)
                            return static_cast<int>(i);
                    return -1;
                };
                // Waits for the button for the ring's spot (that spot's, when on one).
                const auto listen = [&](int slot) {
                    if (slot < 0 && free_slot() < 0) {
                        menu_sound(vfe::Sound::edge); // all eight are in use
                        return;
                    }
                    if (slot >= 0) {
                        ed.x = ed.bindings[static_cast<size_t>(slot)].x * 0.5f;
                        ed.y = ed.bindings[static_cast<size_t>(slot)].y * 0.5f;
                    }
                    ed.listening = true;
                    ed.listen_slot = slot;
                    ed.listen_start = now;
                    menu_sound(vfe::Sound::move);
                    changed = true;
                };
                const auto show_panel = [&](bool rear) {
                    if (ed.rear == rear)
                        return;
                    ed.rear = rear;
                    ed.listening = false;
                    clamp_ring();
                    menu_sound(vfe::Sound::page);
                    changed = true;
                };

                // Done: back to Settings, kept (the menu's leaving saves it).
                const auto done = [&] {
                    menu_sound(vfe::Sound::back);
                    save_live_settings();
                    quick_menu_screen = QuickMenuScreen::Settings;
                    const std::vector<int> shown = shown_live_settings(*emuenv);
                    quick_menu_list_selection = static_cast<int>(std::ranges::find(shown, static_cast<int>(LIVE_TOUCH_BUTTONS)) - shown.begin());
                    if (quick_menu_overlay) {
                        quick_menu_overlay->close_touch_editor();
                        quick_menu_overlay->set_list("Settings", overlay::words("Changes are saved for this game."),
                            build_live_setting_rows(*emuenv, virtual_mouse.enabled), quick_menu_list_selection,
                            { { "A", "change" }, { "B", "back" } });
                    }
                };
                const auto remove_spot = [&](int slot) {
                    if (slot < 0) {
                        menu_sound(vfe::Sound::edge);
                        return;
                    }
                    ed.bindings[static_cast<size_t>(slot)] = {};
                    ed.dirty = true;
                    menu_sound(vfe::Sound::back);
                    changed = true;
                };

                // A finger: on a spot it carries it, a tap on one waits for its
                // new button; anywhere else the ring follows it and waits there.
                // The tabs and the buttons' hints answer a tap as on the menu.
                HidTouchScreenState touch_state{};
                float vx = 0.f, vy = 0.f;
                const bool touching = hidGetTouchScreenStates(&touch_state, 1) && touch_state.count > 0
                    && switch_touch_to_menu(*emuenv, static_cast<float>(touch_state.touches[0].x),
                        static_cast<float>(touch_state.touches[0].y), vx, vy);
                if (touching) {
                    if (!ed.finger) {
                        ed.finger = true;
                        ed.fx0 = vx;
                        ed.fy0 = vy;
                        ed.moved = false;
                        ed.listening = false;
                        ed.tab = quick_menu_overlay ? quick_menu_overlay->touch_editor_tab_at(vx, vy) : -1;
                        ed.hint = quick_menu_overlay && ed.tab < 0 ? quick_menu_overlay->touch_editor_hint_at(vx, vy) : std::string();
                        ed.grabbed = ed.tab < 0 && ed.hint.empty() ? touch_editor_spot_at(ed, vx, vy, 24.f) : -1;
                        if (ed.grabbed >= 0) {
                            ed.grab_dx = ed.bindings[static_cast<size_t>(ed.grabbed)].x * 0.5f - vx;
                            ed.grab_dy = ed.bindings[static_cast<size_t>(ed.grabbed)].y * 0.5f - vy;
                        }
                    }
                    if (std::hypot(vx - ed.fx0, vy - ed.fy0) > 6.f)
                        ed.moved = true;
                    if (ed.tab < 0 && ed.hint.empty()) {
                        const float px = ed.grabbed >= 0 ? vx + ed.grab_dx : vx;
                        const float py = ed.grabbed >= 0 ? vy + ed.grab_dy : vy;
                        if (px != ed.x || py != ed.y) {
                            ed.x = px;
                            ed.y = py;
                            clamp_ring();
                            if (ed.grabbed >= 0 && ed.moved) {
                                touch_editor_move_spot(ed, ed.grabbed, ed.x, ed.y);
                                ed.dirty = true;
                            }
                        }
                        changed = true;
                    }
                } else if (ed.finger) {
                    ed.finger = false;
                    const int on = touch_editor_spot_at(ed, ed.x, ed.y, 16.f);
                    if (ed.tab >= 0) {
                        if (!ed.moved)
                            show_panel(ed.tab == 1);
                    } else if (!ed.hint.empty()) {
                        if (!ed.moved && ed.hint == "B")
                            done();
                        else if (!ed.moved && ed.hint == "A")
                            listen(on);
                        else if (!ed.moved && ed.hint == "X")
                            remove_spot(on);
                        ed.hint.clear();
                    } else if (ed.grabbed >= 0 && ed.moved) {
                        menu_sound(vfe::Sound::move); // put down where it was carried
                    } else {
                        listen(ed.grabbed);
                    }
                    ed.grabbed = -1;
                    ed.tab = -1;
                    changed = quick_menu_screen == QuickMenuScreen::TouchButtons;
                }

                if (quick_menu_screen != QuickMenuScreen::TouchButtons) {
                    // (Done was tapped.)
                } else if (ed.listening && !ed.finger) {
                    // Any button the spot can have answers, B and the D-pad too;
                    // moving the stick away is how to let it be.
                    touch_mapping::Button answer = touch_mapping::Button::None;
                    for (size_t i = 1; i < TOUCH_BUTTONS.size(); ++i)
                        if (controller.down & TOUCH_BUTTONS[i]) {
                            answer = static_cast<touch_mapping::Button>(i);
                            break;
                        }
                    const HidAnalogStickState stick = padGetStickPos(&pad, 0);
                    const float sx = static_cast<float>(stick.x) / JOYSTICK_MAX, sy = static_cast<float>(stick.y) / JOYSTICK_MAX;
                    if (answer != touch_mapping::Button::None) {
                        // One spot per button: one it had elsewhere moves here.
                        for (size_t i = 0; i < ed.bindings.size(); ++i)
                            if (ed.bindings[i].button == answer && static_cast<int>(i) != ed.listen_slot)
                                ed.bindings[i] = {};
                        const int slot = ed.listen_slot >= 0 ? ed.listen_slot : free_slot();
                        if (slot >= 0) {
                            ed.bindings[static_cast<size_t>(slot)] = { answer, touch_editor_panel(ed), 0, 0 };
                            touch_editor_move_spot(ed, slot, ed.x, ed.y);
                            ed.dirty = true;
                            menu_sound(vfe::Sound::select);
                            LOG_INFO("Touch buttons: {} taps {} {},{}", touch_mapping::button_names[static_cast<size_t>(answer)],
                                ed.rear ? "the rear touchpad at" : "the screen at", ed.bindings[static_cast<size_t>(slot)].x,
                                ed.bindings[static_cast<size_t>(slot)].y);
                        }
                        ed.listening = false;
                        ed.repeat = 0;
                    } else if (std::hypot(sx, sy) > 0.35f) {
                        ed.listening = false;
                        menu_sound(vfe::Sound::back);
                    }
                    changed = true; // (the ring breathes while it waits)
                } else if (!ed.finger) {
                    // The sticks move the ring, slowly at a touch and quickly
                    // pushed all the way; the D-pad steps it a pixel at a time.
                    HidAnalogStickState stick = padGetStickPos(&pad, 0);
                    const HidAnalogStickState right_stick = padGetStickPos(&pad, 1);
                    if (static_cast<int64_t>(right_stick.x) * right_stick.x + static_cast<int64_t>(right_stick.y) * right_stick.y
                        > static_cast<int64_t>(stick.x) * stick.x + static_cast<int64_t>(stick.y) * stick.y)
                        stick = right_stick;
                    const float sx = static_cast<float>(stick.x) / JOYSTICK_MAX, sy = static_cast<float>(stick.y) / JOYSTICK_MAX;
                    const float magnitude = std::min(1.f, std::hypot(sx, sy));
                    constexpr float deadzone = 0.12f;
                    if (magnitude > deadzone) {
                        const float m = (magnitude - deadzone) / (1.f - deadzone);
                        const float speed = 40.f + 520.f * m * m; // overlay pixels a second
                        // (The stick's Y grows upwards, the screen's downwards.)
                        ed.x += sx / magnitude * speed * dt;
                        ed.y -= sy / magnitude * speed * dt;
                        clamp_ring();
                        changed = true;
                    }
                    const u64 pad_dirs = HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_Left | HidNpadButton_Right;
                    const u64 dirs = controller.held & pad_dirs;
                    if (dirs) {
                        const bool step = (controller.down & pad_dirs) || (++ed.repeat > 18);
                        if (controller.down & pad_dirs)
                            ed.repeat = 0;
                        if (step) {
                            ed.x += (dirs & HidNpadButton_Left) ? -1.f : (dirs & HidNpadButton_Right) ? 1.f : 0.f;
                            ed.y += (dirs & HidNpadButton_Up) ? -1.f : (dirs & HidNpadButton_Down) ? 1.f : 0.f;
                            clamp_ring();
                            changed = true;
                        }
                    } else {
                        ed.repeat = 0;
                    }

                    const int on = touch_editor_spot_at(ed, ed.x, ed.y, 16.f);
                    if (controller.down & HidNpadButton_B) {
                        done();
                        changed = false;
                    } else if (controller.down & HidNpadButton_A) {
                        listen(on);
                    } else if (controller.down & HidNpadButton_X) {
                        remove_spot(on);
                    } else if (controller.down & HidNpadButton_Y) {
                        show_panel(!ed.rear);
                    }
                }

                if (quick_menu_screen == QuickMenuScreen::TouchButtons && quick_menu_overlay) {
                    if (changed)
                        ed.redraw = 4;
                    if (ed.redraw > 0) {
                        ed.redraw--;
                        quick_menu_overlay->set_touch_editor(touch_editor_view_of(ed, now));
                    }
                }
            } else if (quick_menu_open) {
                const bool cheats_available = !cheat::snapshot(emuenv->cheat).cheats.empty();
                // The left stick moves through the menu like the D-pad.
                const auto with_stick = [](u64 bits) {
                    if (bits & HidNpadButton_StickLUp)
                        bits |= HidNpadButton_Up;
                    if (bits & HidNpadButton_StickLDown)
                        bits |= HidNpadButton_Down;
                    if (bits & HidNpadButton_StickLLeft)
                        bits |= HidNpadButton_Left;
                    if (bits & HidNpadButton_StickLRight)
                        bits |= HidNpadButton_Right;
                    return bits;
                };
                const u64 menu_down = with_stick(controller.down);
                const u64 menu_held = with_stick(controller.held);
                const bool in_list = quick_menu_screen != QuickMenuScreen::Menu;
                const QuickMenuScreen entry_screen = quick_menu_screen;

                const auto list_count = [&]() -> int {
                    switch (quick_menu_screen) {
                    case QuickMenuScreen::TrophyGroups: return static_cast<int>(trophy_groups.size());
                    case QuickMenuScreen::TrophyList:
                        return trophy_group_selection < static_cast<int>(trophy_groups.size())
                            ? static_cast<int>(trophy_groups[static_cast<size_t>(trophy_group_selection)].trophies.size())
                            : 0;
                    case QuickMenuScreen::Settings: return static_cast<int>(shown_live_settings(*emuenv).size());
                    case QuickMenuScreen::FrameGen: return static_cast<int>(shown_live_framegen_settings(*emuenv).size());
                    case QuickMenuScreen::Cheats: return static_cast<int>(cheat_view.cheats.size()) + CHEAT_ROW_FIRST;
                    default: return 0;
                    }
                }();

                const auto close_menu = [&] {
                    save_live_settings();
                    menu_sounds_done();
                    hide_switch_quick_menu(*session_controller, quick_menu_overlay);
                    quick_menu_overlay.reset();
                    quick_menu_open = false;
                    quick_menu_screen = QuickMenuScreen::Menu;
                    trophy_groups.clear();
                    menu_repeat_frames = 0;
                };
                const auto back_to_menu = [&] {
                    save_live_settings();
                    quick_menu_screen = QuickMenuScreen::Menu;
                    if (quick_menu_overlay)
                        quick_menu_overlay->close_list();
                };
                const auto refresh_settings_rows = [&] {
                    if (quick_menu_overlay) {
                        auto rows = build_live_setting_rows(*emuenv, virtual_mouse.enabled);
                        quick_menu_list_selection = rows.empty() ? 0 : std::clamp(quick_menu_list_selection, 0, static_cast<int>(rows.size()) - 1);
                        quick_menu_overlay->set_list("Settings",
                            overlay::words("Changes are saved for this game."),
                            std::move(rows), quick_menu_list_selection,
                            { { "A", "change" }, { "B", "back" } });
                    }
                };
                const auto refresh_framegen_rows = [&] {
                    if (quick_menu_overlay) {
                        auto rows = build_live_framegen_rows(*emuenv);
                        quick_menu_list_selection = rows.empty() ? 0 : std::clamp(quick_menu_list_selection, 0, static_cast<int>(rows.size()) - 1);
                        quick_menu_overlay->set_list("Frame Generation",
                            overlay::words("Changes are saved for this game."),
                            std::move(rows), quick_menu_list_selection,
                            { { "A", "change" }, { "B", "back" } });
                    }
                };
                const auto refresh_cheat_rows = [&] {
                    cheat_view = cheat::snapshot(emuenv->cheat);
                    if (!quick_menu_overlay)
                        return;
                    quick_menu_overlay->set_list("Cheats", "", build_cheat_rows(*emuenv, cheat_view), quick_menu_list_selection,
                        { { "A", "toggle" }, { "B", "back" }, { "Y", "save" } });
                    quick_menu_overlay->set_list_status(cheats_dirty ? "Unsaved changes" : "Saved");
                };

                // The menu is the console's, so it answers the touchscreen too:
                // a tap on a card or button picks it, a tap on a list row
                // selects it and a second tap acts on it.
                bool touch_confirm = false;
                int touch_direction = 1;
                {
                    // Panel pixels -> the window -> the overlay's 960x544, as the game's touch maps.
                    const auto &display = emuenv->display;
                    const auto to_menu = [&](float x, float y, float &vx, float &vy) {
                        if (display.viewport_w <= 0.f || display.viewport_h <= 0.f)
                            return false;
                        const float px = x / 1280.f * display.viewport_drawable_w;
                        const float py = y / 720.f * display.viewport_drawable_h;
                        vx = (px - display.viewport_x) / display.viewport_w * 960.f;
                        vy = (py - display.viewport_y) / display.viewport_h * 544.f;
                        return true;
                    };
                    // While a finger moves the list, the selection stays on a row in view.
                    const auto follow_list = [&] {
                        if (list_count <= 0)
                            return;
                        int first = 0, last = 0;
                        quick_menu_overlay->list_rows_in_view(first, last);
                        const int kept = std::clamp(quick_menu_list_selection, first, last);
                        if (kept != quick_menu_list_selection) {
                            quick_menu_list_selection = kept;
                            quick_menu_overlay->set_list_selection(kept);
                        }
                    };
                    const double now = static_cast<double>(armTicksToNs(armGetSystemTick())) / 1e9;
                    const bool scrollable = in_list && quick_menu_overlay && list_count > 0;
                    // Which row is at the top now; `sound`: a finger (or its fling) moved it.
                    const auto list_tick = [&](bool sound) {
                        const float pitch = quick_menu_overlay ? quick_menu_overlay->list_row_pitch() : 0.f;
                        if (pitch <= 0.f)
                            return;
                        const int row = static_cast<int>(std::floor(quick_menu_overlay->list_scroll() / pitch + 0.5f));
                        if (sound && list_tick_row >= 0 && row != list_tick_row && now - list_tick_time > 0.045) {
                            menu_sound(vfe::Sound::move);
                            list_tick_time = now;
                        }
                        list_tick_row = row;
                    };
                    bool touch_moved = false;
                    HidTouchScreenState touch_state{};
                    const bool touching = hidGetTouchScreenStates(&touch_state, 1) && touch_state.count > 0;
                    if (touching) {
                        const float x = static_cast<float>(touch_state.touches[0].x), y = static_cast<float>(touch_state.touches[0].y);
                        float vx = 0.f, vy = y * 544.f / 720.f;
                        to_menu(x, y, vx, vy);
                        if (!menu_touch.down) {
                            menu_touch.down = true;
                            menu_touch.x0 = x;
                            menu_touch.y0 = y;
                            menu_touch.start = armGetSystemTick();
                            menu_touch.dragging = false;
                            menu_touch.last_vy = vy;
                            menu_touch.caught = scrollable && list_fling.press(vy, now);
                        }
                        menu_touch.x = x;
                        menu_touch.y = y;
                        const float dy = vy - menu_touch.last_vy;
                        menu_touch.last_vy = vy;
                        if (scrollable && !menu_touch.dragging && std::fabs(y - menu_touch.y0) > 16.f
                            && std::fabs(y - menu_touch.y0) >= std::fabs(x - menu_touch.x0))
                            menu_touch.dragging = true;
                        if (scrollable && menu_touch.dragging) {
                            if (!list_fling.held())
                                list_fling.press(vy, now);
                            float pos = quick_menu_overlay->list_scroll();
                            list_fling.drag(pos, quick_menu_overlay->list_scroll_max(), vy, dy, now);
                            quick_menu_overlay->set_list_scroll(pos);
                            follow_list();
                            list_tick(true);
                            touch_moved = true;
                        }
                    } else if (menu_touch.down) {
                        menu_touch.down = false;
                        if (list_fling.held())
                            list_fling.release();
                        const bool tap = !menu_touch.dragging && !menu_touch.caught
                            && std::hypot(menu_touch.x - menu_touch.x0, menu_touch.y - menu_touch.y0) < 28.f
                            && armTicksToNs(armGetSystemTick() - menu_touch.start) < 700'000'000ULL;
                        float vx = 0.f, vy = 0.f;
                        if (tap && quick_menu_overlay && to_menu(menu_touch.x, menu_touch.y, vx, vy)) {
                            LOG_INFO("Quick menu: tap at {:.0f},{:.0f} -> {:.0f},{:.0f} in the menu", menu_touch.x, menu_touch.y, vx, vy);
                            if (!in_list) {
                                const int entry = quick_menu_overlay->switch_menu_entry_at(vx, vy);
                                if (entry >= 0) {
                                    quick_menu_selection = entry;
                                    quick_menu_overlay->set_switch_menu_selection(entry);
                                    touch_confirm = true;
                                }
                            } else {
                                // A tap acts on its row at once; a setting with
                                // arrows is picked first, then its arrows step it.
                                const int row = quick_menu_overlay->list_row_at(vx, vy);
                                const bool steps = row >= 0 && quick_menu_overlay->list_row_steps(row);
                                if (row >= 0 && (row == quick_menu_list_selection || !steps)) {
                                    if (row != quick_menu_list_selection) {
                                        quick_menu_list_selection = row;
                                        quick_menu_overlay->set_list_selection(row);
                                    }
                                    if (steps)
                                        touch_direction = quick_menu_overlay->list_tap_direction(row, vx);
                                    touch_confirm = true;
                                } else if (row >= 0) {
                                    quick_menu_list_selection = row;
                                    quick_menu_overlay->set_list_selection(row);
                                    menu_sound(vfe::Sound::move);
                                }
                            }
                        }
                    }
                    // Buttons take over from a gliding list.
                    if (menu_down & (HidNpadButton_Up | HidNpadButton_Down | HidNpadButton_L | HidNpadButton_R | HidNpadButton_A | HidNpadButton_B | HidNpadButton_X | HidNpadButton_Y))
                        list_fling.stop();
                    // A list the finger let go of glides on, slows down and comes
                    // to rest on a row.
                    if (scrollable && !menu_touch.down) {
                        const float dt = static_cast<float>(std::clamp(now - list_fling_time, 0.0, 0.05));
                        float pos = quick_menu_overlay->list_scroll();
                        const float max = quick_menu_overlay->list_scroll_max();
                        if (list_fling.step(pos, max, dt)) {
                            quick_menu_overlay->set_list_scroll(pos);
                            follow_list();
                            list_tick(true);
                            touch_moved = true;
                        } else {
                            const float pitch = quick_menu_overlay->list_row_pitch();
                            const float rest = std::clamp(std::round(pos / pitch) * pitch, 0.f, max);
                            if (pos != rest) {
                                pos = std::fabs(rest - pos) < 0.5f ? rest : pos + (rest - pos) * (1.f - std::exp(-dt * 18.f));
                                quick_menu_overlay->set_list_scroll(pos);
                            }
                        }
                    }
                    list_fling_time = now;
                    // Buttons (and a list just opened) move it without the tick:
                    // they make their own sound.
                    if (!scrollable)
                        list_tick_row = -1;
                    else if (!touch_moved)
                        list_tick(false);
                }

                // Edge-triggered input plus a held-repeat, so a long trophy list
                // is not one press per row.
                const bool up_held = (menu_held & HidNpadButton_Up) != 0;
                const bool down_held = (menu_held & HidNpadButton_Down) != 0;
                int step = 0;
                if (menu_down & HidNpadButton_Up)
                    step = -1;
                else if (menu_down & HidNpadButton_Down)
                    step = 1;
                if (step != 0) {
                    menu_repeat_frames = 0;
                } else if (up_held || down_held) {
                    menu_repeat_frames++;
                    if (menu_repeat_frames > 24 && (menu_repeat_frames % 4) == 0)
                        step = up_held ? -1 : 1;
                } else {
                    menu_repeat_frames = 0;
                }

                // L / R page through a list a screenful at a time.
                int page = 0;
                const int page_rows = quick_menu_overlay ? quick_menu_overlay->list_visible_rows() : 5;
                if (in_list && (controller.down & HidNpadButton_L))
                    page = -page_rows;
                else if (in_list && (controller.down & HidNpadButton_R))
                    page = page_rows;

                if (!in_list) {
                    // Cards above, round buttons below: the D-pad moves between them.
                    const int dx = (menu_down & HidNpadButton_Left) ? -1 : (menu_down & HidNpadButton_Right) ? 1 : 0;
                    if ((dx != 0 || step != 0) && quick_menu_overlay) {
                        const int next = quick_menu_overlay->switch_menu_neighbour(quick_menu_selection, dx, dx != 0 ? 0 : step);
                        if (next >= 0) {
                            quick_menu_selection = next;
                            quick_menu_overlay->set_switch_menu_selection(quick_menu_selection);
                            menu_sound(vfe::Sound::move);
                        } else {
                            menu_sound(vfe::Sound::edge);
                        }
                    }
                } else if (list_count > 0 && (step != 0 || page != 0)) {
                    const int before = quick_menu_list_selection;
                    quick_menu_list_selection = std::clamp(
                        quick_menu_list_selection + step + page, 0, list_count - 1);
                    if (quick_menu_overlay)
                        quick_menu_overlay->set_list_selection(quick_menu_list_selection);
                    menu_sound(quick_menu_list_selection != before ? vfe::Sound::move : vfe::Sound::edge);
                }

                if (controller.down & HidNpadButton_B) {
                    menu_sound(vfe::Sound::back);
                    switch (quick_menu_screen) {
                    case QuickMenuScreen::Menu:
                        close_menu();
                        break;
                    case QuickMenuScreen::TrophyList:
                        if (trophy_list_direct) {
                            back_to_menu();
                            break;
                        }
                        quick_menu_screen = QuickMenuScreen::TrophyGroups;
                        quick_menu_list_selection = trophy_group_selection;
                        if (quick_menu_overlay)
                            quick_menu_overlay->set_list("Trophies", "", build_trophy_group_rows(trophy_groups), quick_menu_list_selection,
                                OPEN_BACK_HINTS);
                        break;
                    case QuickMenuScreen::FrameGen: {
                        quick_menu_screen = QuickMenuScreen::Settings;
                        const std::vector<int> shown = shown_live_settings(*emuenv);
                        const auto it = std::ranges::find(shown, static_cast<int>(LIVE_FRAME_GEN));
                        quick_menu_list_selection = it != shown.end() ? static_cast<int>(it - shown.begin()) : 0;
                        refresh_settings_rows();
                        break;
                    }
                    default:
                        back_to_menu();
                        break;
                    }
                } else if ((menu_down & (HidNpadButton_A | HidNpadButton_Left | HidNpadButton_Right)) || touch_confirm) {
                    const int direction = (menu_down & HidNpadButton_Left) ? -1 : touch_confirm ? touch_direction : 1;
                    const bool confirm = (controller.down & HidNpadButton_A) != 0 || touch_confirm;

                    switch (quick_menu_screen) {
                    case QuickMenuScreen::Menu:
                        if (!confirm)
                            break;
                        menu_sound(quick_menu_selection == QUICK_MENU_TROPHIES || quick_menu_selection == QUICK_MENU_SETTINGS
                                || (quick_menu_selection == QUICK_MENU_CHEATS && cheats_available)
                            ? vfe::Sound::open
                            : quick_menu_selection == QUICK_MENU_CHEATS ? vfe::Sound::edge
                            : quick_menu_selection == QUICK_MENU_RESUME ? vfe::Sound::back
                                                                        : vfe::Sound::select);
                        switch (quick_menu_selection) {
                        case QUICK_MENU_RESUME:
                            close_menu();
                            break;
                        case QUICK_MENU_FRAME_GEN: {
                            // Toggles frame generation live during play and saves it to this game's
                            // own settings when the menu is left. Other games and the global setting
                            // stay as they were.
                            const bool on = !switch_lsfg_enabled(*emuenv);
                            if (switch_request_lsfg(*emuenv, on)) {
                                emuenv->cfg.current_config.switch_lsfg_enabled = on;
                                live_settings_dirty = true;
                                LOG_INFO("Quick menu: frame generation {} for {}", on ? "on" : "off", emuenv->io.app_path);
                            }
                            if (quick_menu_overlay)
                                quick_menu_overlay->set_switch_menu_lsfg(
                                    switch_lsfg_available(*emuenv), switch_lsfg_enabled(*emuenv));
                            break;
                        }
                        case QUICK_MENU_VIRTUAL_MOUSE:
#ifdef __SWITCH2__
                            // Off, the stick, then the Joy-Con mouse when both Joy-Cons are off the console.
                            if (!virtual_mouse.enabled) {
                                set_virtual_mouse(true);
                            } else if (!virtual_mouse.mouse_mode && virtual_mouse.mouse_available) {
                                switch_set_mouse_mode(virtual_mouse, true);
                                if (!virtual_mouse.mouse_mode)
                                    set_virtual_mouse(false);
                            } else {
                                switch_set_mouse_mode(virtual_mouse, false);
                                set_virtual_mouse(false);
                            }
#else
                            set_virtual_mouse(!virtual_mouse.enabled);
#endif
                            if (quick_menu_overlay)
                                quick_menu_overlay->set_switch_menu_virtual_mouse(
                                    virtual_mouse.menu_mode());
                            break;
#ifdef __SWITCH2__
                        case QUICK_MENU_CPU_BOOST:
                            if (boost_active())
                                game_boost.reset();
                            else
                                game_boost.emplace("gameplay");
                            if (quick_menu_overlay)
                                quick_menu_overlay->set_switch_menu_cpu_boost(boost_active());
                            break;
                        case QUICK_MENU_GAMESHARE:
                            // The other console plays with this one (Shared) or alone (Guest only)
                            if (!nx2GameShareActive())
                                break;
                            nx2GameShareSetSwapRoles(!nx2GameShareSwapRoles());
                            if (quick_menu_overlay)
                                quick_menu_overlay->set_switch_menu_gameshare(true, nx2GameShareSwapRoles());
                            break;
#endif
                        case QUICK_MENU_TROPHIES:
                            // Guest threads are suspended by the Menu pause
                            // reason, so the guest IO layer is safe to touch.
                            quick_menu_list_selection = 0;
                            if (game_trophy_group >= 0) {
                                // This game's trophies; X shows every game's.
                                trophy_group_selection = game_trophy_group;
                                trophy_list_direct = true;
                                quick_menu_screen = QuickMenuScreen::TrophyList;
                                if (quick_menu_overlay) {
                                    const auto &group = trophy_groups[static_cast<size_t>(game_trophy_group)];
                                    quick_menu_overlay->set_list(group.title,
                                        overlay::words_of("{} of {} earned", std::to_string(group.unlocked), std::to_string(group.total)),
                                        build_trophy_rows(group), 0, { { "B", "back" }, { "X", "every game's trophies" } });
                                }
                                break;
                            }
                            trophy_groups = load_switch_trophies(*emuenv);
                            trophy_group_selection = 0;
                            trophy_list_direct = false;
                            quick_menu_screen = QuickMenuScreen::TrophyGroups;
                            if (quick_menu_overlay)
                                quick_menu_overlay->set_list("Trophies", "", build_trophy_group_rows(trophy_groups), 0, OPEN_BACK_HINTS);
                            break;
                        case QUICK_MENU_CHEATS:
                            if (!cheats_available)
                                break;
                            quick_menu_list_selection = 0;
                            quick_menu_screen = QuickMenuScreen::Cheats;
                            refresh_cheat_rows();
                            break;
                        case QUICK_MENU_SETTINGS:
                            quick_menu_list_selection = 0;
                            quick_menu_screen = QuickMenuScreen::Settings;
                            refresh_settings_rows();
                            break;
                        default:
                            save_live_settings();
                            result.title_id = launch_request.app_path;
                            result.action = quick_menu_selection == QUICK_MENU_LAUNCHER
                                ? SwitchFrontendAction::ReturnToLauncher
                                : SwitchFrontendAction::ExitApplication;
                            running = false;
                            break;
                        }
                        break;

                    case QuickMenuScreen::TrophyGroups:
                        if (!confirm || trophy_groups.empty())
                            break;
                        menu_sound(vfe::Sound::open);
                        trophy_list_direct = false;
                        trophy_group_selection = quick_menu_list_selection;
                        quick_menu_list_selection = 0;
                        quick_menu_screen = QuickMenuScreen::TrophyList;
                        if (quick_menu_overlay) {
                            const auto &group = trophy_groups[static_cast<size_t>(trophy_group_selection)];
                            quick_menu_overlay->set_list(group.title,
                                overlay::words_of("{} of {} earned", std::to_string(group.unlocked), std::to_string(group.total)),
                                build_trophy_rows(group), 0, { { "B", "back" } });
                        }
                        break;

                    case QuickMenuScreen::TrophyList:
                        break;

                    case QuickMenuScreen::Settings: {
                        const int setting = shown_live_settings(*emuenv).at(static_cast<size_t>(quick_menu_list_selection));
                        if (setting == LIVE_FRAME_GEN) {
                            if (!confirm || !quick_menu_overlay) {
                                menu_sound(vfe::Sound::edge);
                                break;
                            }
                            quick_menu_list_selection = 0;
                            quick_menu_screen = QuickMenuScreen::FrameGen;
                            menu_sound(vfe::Sound::open);
                            refresh_framegen_rows();
                            break;
                        }
                        if (setting == LIVE_TOUCH_BUTTONS) {
                            if (!confirm || !quick_menu_overlay) {
                                menu_sound(vfe::Sound::edge);
                                break;
                            }
                            // Opens on the screen, the ring in the middle (or on
                            // the first spot, so a docked player starts on one).
                            touch_editor = TouchEditor{};
                            touch_editor.bindings = g_game_touch_buttons;
                            for (const touch_mapping::Binding &b : touch_editor.bindings)
                                if (b.button != touch_mapping::Button::None && b.panel == touch_mapping::Panel::Front) {
                                    touch_editor.x = b.x * 0.5f;
                                    touch_editor.y = b.y * 0.5f;
                                    break;
                                }
                            quick_menu_screen = QuickMenuScreen::TouchButtons;
                            menu_sound(vfe::Sound::open);
                            quick_menu_overlay->set_touch_editor(touch_editor_view_of(touch_editor,
                                static_cast<double>(armTicksToNs(armGetSystemTick())) / 1e9));
                            LOG_INFO("Touch buttons: screen opened ({} of this game's own)", touch_buttons_used(touch_editor.bindings));
                            break;
                        }
                        if (setting == LIVE_TOUCH_POINTER) {
                            set_virtual_mouse(!virtual_mouse.enabled);
                            menu_sound(vfe::Sound::select);
                        } else {
                            const bool changed = adjust_live_setting(*emuenv, setting, direction);
                            if (changed) {
                                const bool global = setting == LIVE_PERF_OVERLAY || setting == LIVE_PERF_DETAIL || setting == LIVE_PERF_POSITION;
                                (global ? live_global_dirty : live_settings_dirty) = true;
                            }
                            menu_sound(changed ? vfe::Sound::select : vfe::Sound::edge);
                        }
                        refresh_settings_rows();
                        break;
                    }

                    case QuickMenuScreen::FrameGen: {
                        const auto shown = shown_live_framegen_settings(*emuenv);
                        if (quick_menu_list_selection < 0 || quick_menu_list_selection >= static_cast<int>(shown.size()))
                            break;
                        const int setting = shown[static_cast<size_t>(quick_menu_list_selection)];
                        const bool changed = adjust_live_setting(*emuenv, setting, direction);
                        if (changed)
                            live_settings_dirty = true;
                        menu_sound(changed ? vfe::Sound::select : vfe::Sound::edge);
                        refresh_framegen_rows();
                        break;
                    }

                    case QuickMenuScreen::Cheats:
                        // Guest threads are suspended by the Menu pause reason, so a cheat going off
                        // restores its ARM writes into code nobody is running.
                        if (quick_menu_list_selection == CHEAT_ROW_MASTER) {
                            emuenv->cfg.enable_cheats = !emuenv->cfg.enable_cheats;
                            cheat::set_enabled(emuenv->cheat, emuenv->cfg.enable_cheats, emuenv->mem, cheat_invalidate);
                        } else {
                            const auto index = static_cast<size_t>(quick_menu_list_selection - CHEAT_ROW_FIRST);
                            if (index >= cheat_view.cheats.size())
                                break;
                            cheat::set_cheat_enabled(emuenv->cheat, index, !cheat_view.cheats[index].enabled,
                                emuenv->mem, cheat_invalidate);
                            cheats_dirty = true;
                        }
                        menu_sound(vfe::Sound::select);
                        refresh_cheat_rows();
                        break;
                    }
                } else if ((controller.down & HidNpadButton_X) && quick_menu_screen == QuickMenuScreen::TrophyList && trophy_list_direct) {
                    // From this game's trophies to every game's.
                    menu_sound(vfe::Sound::open);
                    trophy_list_direct = false;
                    quick_menu_screen = QuickMenuScreen::TrophyGroups;
                    const std::string game_trophies = trophy_groups[static_cast<size_t>(trophy_group_selection)].np_com_id;
                    trophy_groups = load_switch_trophies(*emuenv);
                    const auto game = std::ranges::find(trophy_groups, game_trophies, &SwitchTrophyGroup::np_com_id);
                    game_trophy_group = game == trophy_groups.end() ? -1 : static_cast<int>(game - trophy_groups.begin());
                    quick_menu_list_selection = std::max(0, game_trophy_group);
                    if (quick_menu_overlay)
                        quick_menu_overlay->set_list("Trophies", "", build_trophy_group_rows(trophy_groups), quick_menu_list_selection,
                            OPEN_BACK_HINTS);
                } else if ((controller.down & HidNpadButton_Y) && quick_menu_screen == QuickMenuScreen::Cheats) {
                    if (cheat::save(emuenv->cheat, emuenv->cheat_path))
                        cheats_dirty = false;
                    refresh_cheat_rows();
                }

                // Starting a new screen must not inherit the previous one's
                // auto-repeat, or a held direction runs away down the new list.
                if (quick_menu_screen != entry_screen)
                    menu_repeat_frames = 0;
            }

            if (!quick_menu_open && menu_sounds.stop_at && armGetSystemTick() >= menu_sounds.stop_at) {
                menu_sounds.stop_at = 0;
                menu_sounds.out.stop();
            }

            poll_touch();

            if (!pending_launch_request) {
                if (auto request = emuenv->take_app_launch_request()) {
                    pending_launch_request = std::move(request);
                    running = false;
                }
            }

            app::update_runtime_metrics(*emuenv, runtime_metrics);
            switch_power_update();

            if (!session_controller->is_running())
                running = false;

            // The game gets the pad and the touch screen as they were at most 4 ms ago, the rest of the loop runs
            // every 16 ms. L + R + Plus opens the menu at once, before the game reads the buttons for it.
            for (int polls = 3; running && !(buttons_down & HidNpadButton_Plus); polls--) {
                SDL_Delay(4);
                if (polls == 0)
                    break;
                poll_controller();
                poll_touch();
            }
        }

        LOG_INFO("Shutting down game");
#ifdef VITA3K_SWITCH32
        // What comes before stopping the session (the preemption watchdog's thread, the
        // quick menu letting the game go on) can wait on a game that no longer answers:
        // the teardown watchdog looks after these steps too.
        snprintf(g_teardown_title, sizeof(g_teardown_title), "%s", title_id.c_str());
        g_teardown_exiting.store(result.action == SwitchFrontendAction::ExitApplication, std::memory_order_relaxed);
        SWITCH32_BOOT_NOTE("teardown: leaving the game");
        switch32_teardown_watch(teardown_stuck);
#endif
#ifdef __SWITCH2__
        // (the renderer goes with the session: its screen on the guest's window goes first)
        nx2GameShareCloseScreen();
#endif
        menu_maker.finish();
        menu_maker.menu.reset();
        switch_stop_preemption_watchdog();
        SWITCH32_BOOT_NOTE("teardown: preemption watchdog stopped");
        switch_stop_vibration();
        switch_power_release();

        if (quick_menu_open) {
            hide_switch_quick_menu(*session_controller, quick_menu_overlay);
            quick_menu_overlay.reset();
            quick_menu_open = false;
            SWITCH32_BOOT_NOTE("teardown: quick menu closed");
        }

        if (pending_launch_request) {
            // A plain guest process exit is a terminal notification, not a
            // load-exec request. The Qt frontend makes the same distinction.
            if (pending_launch_request->reason == AppLaunchReason::ProcessExit) {
                LOG_INFO("Guest process exited; ending the current title without an in-process relaunch");
            } else {
                launch_request = std::move(*pending_launch_request);
                relaunch_requested = true;
            }
        }
#ifdef VITA3K_SWITCH32
        // The next program starts in a fresh start (write_load_exec_request), written
        // before the teardown, whose watchdog restarts too if it gets stuck.
        const bool load_exec_restart = relaunch_requested && launch_request.reason == AppLaunchReason::LoadExec
            && write_load_exec_request(launch_request);
#endif

        cleanup_launch(relaunch_requested
                ? app::AppSessionStopReason::Relaunch
                : app::AppSessionStopReason::UserRequest);
#ifdef VITA3K_SWITCH32
        if (load_exec_restart) {
            SWITCH32_BOOT_NOTE("LoadExec: %s starts %.100s in a fresh start", launch_request.app_path.c_str(), launch_request.self_path.c_str());
            // A HOME menu shortcut's next start goes straight on, without its splash
            if (g_shortcut_mode) {
                if (FILE *f = std::fopen(SWITCH32_SHORTCUT_RESTART_PATH, "w")) {
                    std::fprintf(f, "%s\n", launch_request.app_path.c_str());
                    std::fclose(f);
                }
            }
            if (auto logger = spdlog::default_logger())
                logger->flush();
            vista_restart_program();
            // Still here: in this process after all
            std::remove(SWITCH32_LOAD_EXEC_PATH);
            std::remove(SWITCH32_SHORTCUT_RESTART_PATH);
            LOG_WARN("LoadExec: the fresh start failed; starting {} in this process", launch_request.self_path);
        }
#endif
#ifdef __SWITCH2__
        nx2GameShareEnd();
#endif
    } while (relaunch_requested);

    return result;
}

} // namespace

// std::abort() comes by here with the lock still held
extern "C" void userAppExit() {
    release_exit_lock();
}

int main(int argc, char *argv[]) {
#ifdef __SWITCH2__
    nx2DisplayInit();
#endif
    // Keep everything off core 3 (Horizon reserves it for the OS: HID, fs, display,
    // scheduler). A title-takeover homebrew is otherwise allowed to use it, and any
    // busy thread there starves the system and hard-locks the console.
    // (The Switch 2 gives the process six application cores: switch_thread.cpp.)
    switch_pin_to_app_cores("main thread");

    // Count only the arguments that are there: a program started as an ExeFS
    // (the 32-bit build) gets none, but libnx can still report a count, and
    // std::string(nullptr) throws.
    {
        int present = 0;
        while (argv && present < argc && argv[present])
            present++;
        argc = present;
    }

#ifdef VITA3K_SWITCH32
    // A start that ends without a log says why here.
    std::set_terminate([] {
        std::string what = "no active exception";
        if (const std::exception_ptr current = std::current_exception()) {
            try {
                std::rethrow_exception(current);
            } catch (const std::exception &error) {
                what = error.what();
            } catch (...) {
                what = "a non-std exception";
            }
        }
        switch32_boot_note("terminate: %s", what.c_str());
        std::abort();
    });
    std::atexit([] { switch32_boot_note("exiting"); });
    switch32_set_nro_path(argc > 0 ? argv[0] : nullptr);
    switch32_boot_note("main");
    // Vista ran over a game (started from the Homebrew Menu), and now the player
    // started that game from the HOME menu: Vista has left it, and the game starts.
    if (switch32_takeover_start()) {
        if (R_SUCCEEDED(appletRestartProgram(nullptr, 0)))
            while (true)
                svcSleepThread(86400000000000ULL);
    }
    // The icon's NRO carries another build: let its launcher install it, at once
    // (the launcher shows "Updating Vista" with its progress).
    if (switch32_update_from_nro()) {
        if (R_SUCCEEDED(appletRestartProgram(nullptr, 0)))
            while (true)
                svcSleepThread(86400000000000ULL);
    }
    switch32_shortcut_first_start();
#endif

    SWITCH32_BOOT_NOTE("update check done");
    // libnx runtime: romfs (bundled static assets) + sockets (net/http).
#ifdef VITA3K_SWITCH32
    // Native 32-bit vista.nro bundles static assets + icon.jpg in its own RomFS;
    // legacy ExeFS launches keep assets on SD instead.
    if (!envIsNso()) {
        if (switch_update::put_downloaded_in_place()) {
            vista_restart_program();
            // It can't restart itself without an icon of its own: the loader starts the new one.
            if (std::string nro = vista_nro_for_loader(); !nro.empty()) {
                envSetNextLoad(nro.c_str(), nro.c_str());
                return 0;
            }
        }
        romfsInit();
    }
    {
        const AppletType atype = appletGetAppletType();
        if (atype != AppletType_Application && atype != AppletType_SystemApplication) {
            consoleInit(nullptr);
            printf("\x1b[1mVista (32-bit) cannot run in Applet Mode.\x1b[0m\n\n");
            printf("Vista requires full-memory Application Mode with Xenosphere.\n");
            printf("Launch Vista using one of these methods:\n");
            printf("  - Install the Vista HOME Menu forwarder below (recommended)\n");
            printf("  - Open Sphaira via Title Override (hold R on a game) or a Sphaira forwarder\n\n");
            const bool installed = switch_vista_icon_exists();
            if (installed)
                printf("  \x1b[32mVista HOME Menu forwarder is already installed.\x1b[0m\n");
            printf("  Press \x1b[1mA\x1b[0m to %s the Vista HOME Menu forwarder.\n", installed ? "reinstall" : "install");
            printf("  Press \x1b[1m+\x1b[0m or \x1b[1mB\x1b[0m to exit.\n");
            consoleUpdate(nullptr);

            PadState pad;
            padConfigureInput(1, HidNpadStyleSet_NpadStandard);
            padInitializeDefault(&pad);
            while (appletMainLoop()) {
                padUpdate(&pad);
                const u64 down = padGetButtonsDown(&pad);
                if (down & (HidNpadButton_Plus | HidNpadButton_B))
                    break;
                if (down & HidNpadButton_A) {
                    printf("\nInstalling Vista HOME Menu forwarder...\n");
                    consoleUpdate(nullptr);
                    std::vector<uint8_t> icon;
                    if (FILE *f = std::fopen("romfs:/icon.jpg", "rb")) {
                        std::fseek(f, 0, SEEK_END);
                        const long len = std::ftell(f);
                        std::fseek(f, 0, SEEK_SET);
                        if (len > 0) {
                            icon.resize(static_cast<size_t>(len));
                            if (std::fread(icon.data(), 1, icon.size(), f) != icon.size())
                                icon.clear();
                        }
                        std::fclose(f);
                    }
                    std::string err;
                    if (icon.empty()) {
                        printf("\x1b[31mFailed: romfs:/icon.jpg not found.\x1b[0m\n");
                    } else if (switch_vista_icon_create(icon, err)) {
                        printf("\x1b[32mInstalled! Return to the HOME Menu and open Vista.\x1b[0m\n");
                    } else {
                        printf("\x1b[31mInstall failed: %s\x1b[0m\n", err.c_str());
                    }
                    printf("Press \x1b[1m+\x1b[0m or \x1b[1mB\x1b[0m to exit.\n");
                    consoleUpdate(nullptr);
                }
            }
            consoleExit(nullptr);
            if (!envIsNso())
                romfsExit();
            return 0;
        }
    }
#else
    romfsInit();
#endif
    const Result socket_rc = socketInitializeDefault();
    SWITCH32_BOOT_NOTE("sockets 0x%X", socket_rc);
    (void)socket_rc;
    SDL_SetMainReady();

    const fs::path storage_path = fs::path(VITA3K_SWITCH_SD_DIR) / "";

    // Detect install mode up front: it takes a lightweight init path (no guest
    // memory pool, no Vulkan, no threads) so nothing heavyweight survives the
    // envSetNextLoad chainload back to the launcher.
    bool install_mode = false;
    bool keep_cpu_boost = false;
    std::string return_path;
    for (int i = 1; i < argc; i++) {
        const std::string argument = argv[i];
        if (argument == "--install") {
            install_mode = true;
#ifdef __SWITCH2__
        } else if (argument == "--cpu-boost") {
            keep_cpu_boost = true;
        } else if (argument == "--gameshare") {
            // Minus on the game in the launcher: it starts with a GameShare session
            nx2GameShareConfigure(true, nx2GameShareSwapRoles());
        } else if (argument == "--gameshare-guest-only") {
            nx2GameShareSetSwapRoles(true);
#endif
        } else if (argument == "--return" && i + 1 < argc) {
            return_path = argv[++i];
        }
    }

    if (!install_mode)
        switch_overlay::start();
    auto &session = switch_session_state();
    SWITCH32_BOOT_WATCH(1);
#ifdef VITA3K_SWITCH32
    // Before anything draws: the GPU may be a moment late after the last process.
    if (!install_mode)
        switch32_gpu_open();
#endif
    SWITCH32_BOOT_NOTE("starting the session");
    const bool session_ok = init_switch_session(storage_path, session.root_paths, session.emuenv, install_mode);
    SWITCH32_BOOT_NOTE("session %s", session_ok ? "ready" : "failed");
    SWITCH32_BOOT_WATCH(0);
    if (!session_ok) {
        switch_overlay::stop();
        // Fall back to an on-screen console so the failure is visible on device.
        consoleInit(nullptr);
        // What went wrong, on the screen: when the start failed before its log
        // opened, vista.log is still the last session's.
        if (switch_session_error().empty()) {
            printf("Vista could not start. The details are in " VITA3K_SWITCH_SD_DIR "vista.log.\n");
        } else {
            printf("Vista could not start:\n\n%s\n\n", switch_session_error().c_str());
            if (!switch_session_folder_as_file().empty())
                printf("The Switch reads this folder as a file:\n  %s\n"
                       "A PC may still show it as a folder. To fix it, with the SD card in a PC:\n"
                       " 1. Copy that folder to the PC: saves and settings are in it.\n"
                       " 2. Delete it from the card.\n"
                       " 3. Check the card (Windows: chkdsk with /f, Mac: Disk Utility > First Aid).\n"
                       " 4. Copy the folder back to the same place.\n"
                       "Then start Vista again.\n\n",
                    switch_session_folder_as_file().c_str());
            else if (switch_session_error_on_card())
                printf("The SD card could not make or open that folder. Its file system may be\n"
                       "damaged: a freeze or a power cut while the card is being written can do that.\n"
                       "Check the card on a computer (Windows: chkdsk with /f, Mac: Disk Utility >\n"
                       "First Aid), then start Vista again.\n\n");
        }
        printf("Press + to exit.\n");
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
                break;
            consoleUpdate(nullptr);
        }
        consoleExit(nullptr);
        session.app_session_controller.reset();
        session.emuenv.reset();
        switch_release_guest_region();
        switch_restore_loader_heap();
        if (auto logger = spdlog::default_logger())
            logger->flush();
        socketExit();
        romfsExit();
        return 1;
    }

    // The session controller owns runtime (renderer/audio/kernel) state that only a
    // game needs - skip it in install mode, whose emuenv has no such subsystems.
    if (!install_mode)
        session.app_session_controller = std::make_unique<app::AppSessionController>(*session.emuenv);
    LOG_INFO("Vita3K Switch session initialised.");
    LOG_INFO("[boot] install_mode={} return='{}' nextload_available={} argc={}",
        install_mode, return_path, envHasNextLoad(), argc);

    // Install mode: process sdmc:/switch/vita3k/install/ then exit (used by the
    // launcher, which chainloads "Vita3K.nro --install --return <launcher.nro>").
    if (install_mode) {
        run_switch_installer(*session.emuenv);

        // Destroy the session before shutting down libnx services.
        session.app_session_controller.reset();
        session.emuenv.reset();

        // Defensive: install mode reserves no guest memory, but if any path ever
        // did, free it before the chainload so hbloader gets a clean address space.
        switch_release_guest_region();
        switch_restore_loader_heap();

        // Restart the application to prevent the next NRO from reusing the installer's process.
        bool application_relaunch_queued = false;
#ifndef __SWITCH2__
        // (Switch 2: no restart; the loader runs the launcher in this process)
        if (current_forwarder_targets(return_path)
            && write_frontend_request(SwitchFrontendAction::ReturnToLauncher, std::string())) {
            if (auto logger = spdlog::default_logger())
                logger->flush();

            // A successful restart does not return.
            const Result restart_rc = vista_restart_program();
            LOG_WARN("Installer done; RestartProgram returned {}, trying RequestLaunchApplication", log_hex(restart_rc));

            const Result request_rc = appletRequestLaunchApplication(0, nullptr);
            if (R_SUCCEEDED(request_rc) && !return_path.empty() && envHasNextLoad()) {
                envSetNextLoad(return_path.c_str(), HBLOADER_EXIT_SENTINEL);
                application_relaunch_queued = true;
                LOG_INFO("Installer done; queued a clean application relaunch");
            } else {
                std::remove(SWITCH_FRONTEND_REQUEST_PATH);
                LOG_ERROR("Installer done; clean relaunch unavailable (rc={}), falling back to the in-process chainload",
                    log_hex(request_rc));
            }
        }
#endif

        if (!application_relaunch_queued && !return_path.empty()) {
            if (envHasNextLoad()) {
                LOG_INFO("Installer done; returning to launcher: {}", return_path);
                envSetNextLoad(return_path.c_str(), return_path.c_str());
            } else {
                LOG_WARN("--return given but envHasNextLoad() is false; cannot chainload {}", return_path);
            }
        }

        if (auto logger = spdlog::default_logger())
            logger->flush();

        socketExit();
        romfsExit();
        return 0;
    }

    // Title from -r/autoboot.txt, otherwise show the on-screen picker.
    std::string title_id = resolve_title_id(argc, argv);
    if (title_id.empty())
        title_id = select_title_from_menu();
    SWITCH32_BOOT_NOTE("menu returned '%s'", title_id.c_str());

    int exit_code = 0;
    SwitchRunResult run_result{};
    if (!title_id.empty()) {
        NWindow *nwindow = nwindowGetDefault();
        run_result = run_game(title_id, nwindow, keep_cpu_boost);
        exit_code = run_result.exit_code;
#ifdef VITA3K_SWITCH32
        // A shortcut's game ends at the HOME menu, as a Switch game does; one
        // that could not start or failed says so in the system's error dialog.
        if (g_shortcut_mode) {
            run_result.action = SwitchFrontendAction::ExitApplication;
            if (exit_code != 0) {
                ErrorApplicationConfig error{};
                if (R_SUCCEEDED(errorApplicationCreate(&error, "The game could not start, or it closed because of an error.",
                        "The details are in sdmc:/switch/vista/vista.log. If the game was deleted, delete this shortcut "
                        "from the HOME Menu too.")))
                    errorApplicationShow(&error);
            }
        }
        // Back to the menu: a fresh start of this program (the text console
        // cannot reliably take the window back from Mesa within a process).
        // The menu shows how the game ended. Closing the software (HOME)
        // ends it for good.
        if (run_result.action != SwitchFrontendAction::ExitApplication) {
        if (FILE *f = std::fopen(SWITCH32_LAST_SESSION_PATH, "w")) {
            std::fprintf(f, "%s %d\n", title_id.c_str(), exit_code);
            std::fclose(f);
        }
        SWITCH32_BOOT_NOTE("game ended (exit code %d): restarting into the menu", exit_code);
        if (auto logger = spdlog::default_logger())
            logger->flush();
        const Result restart_rc = vista_restart_program();
        // Over a game or from Sphaira's one-shot override it can't: the loader starts vista.nro
        // again after the teardown below.
        g_start_through_loader = R_FAILED(restart_rc) && return_path.empty();
        }
#endif
    }
#ifdef VITA3K_SWITCH32
    if (g_start_through_loader) {
        if (std::string nro = vista_nro_for_loader(); !nro.empty()) {
            return_path = std::move(nro);
            run_result.action = SwitchFrontendAction::ReturnToLauncher;
        }
    }
#endif

    // From here the process is handed back to hbloader. An exception escaping
    // this path reaches std::terminate and takes the console down instead of
    // returning to the launcher, so every stage is guarded. Losing one teardown
    // stage is recoverable; losing the handoff is not.
    const auto shutdown_step = [](const char *stage) {
        // The breadcrumb survives even when the log line after it does not.
        logging::set_crash_breadcrumb(stage);
        LOG_WARN("[shutdown] {}", stage);
    };
    const auto guarded = [&](const char *stage, auto &&work) {
        shutdown_step(stage);
        try {
            work();
        } catch (const std::exception &e) {
            LOG_CRITICAL("[shutdown] '{}' threw: {}", stage, e.what());
        } catch (...) {
            LOG_CRITICAL("[shutdown] '{}' threw an unknown exception", stage);
        }
    };

    // Destroy the long-lived session too, not just its per-game runtime. This
    // drops cached Vulkan device data and any remaining owners of guest threads
    // before the process is handed back to hbloader.
    guarded("stopping the app session", [&] { session.app_session_controller.reset(); });
    guarded("stopping overlay reporting", [] { switch_overlay::stop(); });
    guarded("releasing the emulator state", [&] { session.emuenv.reset(); });
    guarded("stopping vibration", [] { switch_stop_vibration(); });
    guarded("letting the screen dim again", [] { switch_power_release(); });

    // Dynarmic's per-thread CodeBlocks share large libnx Jit regions. Returning
    // their slices is not enough: hbloader needs the regions and both aliases
    // unmapped before it can place the launcher NRO in this process.
    shutdown_step("releasing the JIT code pool");
    const SwitchJitPoolShutdownResult jit_shutdown = switch_shutdown_jit_code_pool();
    if (jit_shutdown.live_slices != 0) {
        LOG_ERROR("Could not release Dynarmic JIT pool: {} code slices are still live", jit_shutdown.live_slices);
    } else if (jit_shutdown.close_result != 0) {
        LOG_ERROR("Could not fully release Dynarmic JIT pool: jitClose returned {} after closing {} regions",
            log_hex(jit_shutdown.close_result), jit_shutdown.regions_closed);
    } else {
        LOG_INFO("Released {} Dynarmic JIT code-memory regions", jit_shutdown.regions_closed);
    }

    // The early reservation spans the process lifetime rather than a single
    // title. Release it before asking hbloader to start the launcher again.
    guarded("releasing the guest memory reservation", [] { switch_release_guest_region(); });

    // init_switch_session repartitions hbloader's heap to leave physical headroom
    // for NVK. hbloader keeps its original size in g_heapSize and uses it to load
    // the next NRO, so the kernel heap must match that value again.
    bool loader_heap_restored = false;
    guarded("restoring the hbloader heap", [&] { loader_heap_restored = switch_restore_loader_heap(); });
    if (!loader_heap_restored)
        LOG_ERROR("Returning with an unrestored hbloader heap; the next NRO may not load");
    shutdown_step("choosing the return path");

    // A naturally-ended guest and both launcher actions return to the frontend.
    // A HOME/quick-menu Exit request must instead leave the Application. In the
    // installed-forwarder case, restart the whole Application so hbloader never
    // has to remap the launcher in Vita3K's modified process.
    const bool wants_launcher = run_result.action == SwitchFrontendAction::ReturnToLauncher
        || (run_result.action == SwitchFrontendAction::None && !run_result.title_id.empty());

#ifdef __SWITCH2__
    // The homebrew loader runs the next program in this same process: the
    // launcher through envSetNextLoad, otherwise (Exit) its own menu. The
    // program is never restarted (that would start the game kaiHEN runs the
    // homebrew in) and the Application is never exited.
    if (wants_launcher && !return_path.empty() && envHasNextLoad()) {
        LOG_INFO("Returning to the launcher through the homebrew loader: {}", return_path);
        envSetNextLoad(return_path.c_str(), return_path.c_str());
    }
#else
    if (wants_launcher) {
#ifdef VITA3K_SWITCH32
        // VITA3K_SWITCH32 already attempted vista_restart_program() above; reaching here
        // means only hbl32 chainload (envSetNextLoad) is available, never RequestLaunchApplication.
        const bool clean_restart_ready = false;
#else
        bool clean_restart_ready = current_forwarder_targets(return_path);
        if (clean_restart_ready)
            clean_restart_ready = write_frontend_request(run_result.action, run_result.title_id);
#endif
        bool application_relaunch_queued = false;

        if (clean_restart_ready) {
            LOG_INFO("Restarting the current Switch application for a clean launcher process");
            if (auto logger = spdlog::default_logger())
                logger->flush();

            // This enters an infinite sleep on success while Horizon replaces the
            // current Application. A return means this command was unavailable;
            // try the older request-launch API before considering an in-process
            // hbloader transition.
            const Result restart_rc = vista_restart_program();
            LOG_WARN("RestartProgram returned {}; trying RequestLaunchApplication", log_hex(restart_rc));

            const Result request_rc = appletRequestLaunchApplication(0, nullptr);
            if (R_SUCCEEDED(request_rc) && !return_path.empty() && envHasNextLoad()) {
                // Make the old hbloader exit its process instead of trying to map
                // another NRO while applet manager services the queued relaunch.
                envSetNextLoad(return_path.c_str(), HBLOADER_EXIT_SENTINEL);
                application_relaunch_queued = true;
                LOG_INFO("Queued clean current-application relaunch through RequestLaunchApplication");
            } else {
                std::remove(SWITCH_FRONTEND_REQUEST_PATH);
                LOG_ERROR("RequestLaunchApplication failed or hbloader exit is unavailable (rc={}); clean relaunch unavailable",
                    log_hex(request_rc));
            }
        }

        if (application_relaunch_queued) {
            // envSetNextLoad already contains hbloader's process-exit sentinel.
        } else if (return_path.empty()) {
            LOG_WARN("Launcher return requested, but no --return path was supplied");
        } else if (!envHasNextLoad()) {
            LOG_WARN("Cannot return to launcher because envHasNextLoad() is false");
        } else {
            LOG_INFO("Falling back to in-process launcher chainload: {}", return_path);
            envSetNextLoad(return_path.c_str(), return_path.c_str());
        }
    } else if (run_result.action == SwitchFrontendAction::ExitApplication) {
        // Armed only as a fallback for the ISelfController::Exit below.
        if (!return_path.empty() && envHasNextLoad())
            envSetNextLoad(return_path.c_str(), HBLOADER_EXIT_SENTINEL);
    }
#endif

    // Make the teardown diagnostics durable before hbloader replaces this NRO.
    if (auto logger = spdlog::default_logger())
        logger->flush();

    socketExit();
    romfsExit();

#ifndef __SWITCH2__
    if (run_result.action == SwitchFrontendAction::ExitApplication) {
        // Terminate the Application ourselves. Any hbloader regaining control
        // maps its next NRO with svcSetProcessMemoryPermission, which fails with
        // 0xD401 once Vita3K has exercised JIT and alias mappings here.
        Service *const self_controller = appletGetServiceSession_SelfController();
        const Result exit_rc = self_controller
            ? serviceDispatch(self_controller, 0)
            : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        if (R_SUCCEEDED(exit_rc)) {
            while (true)
                svcSleepThread(86400000000000ULL);
        }
        LOG_ERROR("ISelfController::Exit failed (rc=0x{:X}); falling back to hbloader", exit_rc);
    }
#endif

    SWITCH32_BOOT_NOTE("exit %d", exit_code);
    return exit_code;
}

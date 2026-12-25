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

#include "switch_state.h"
#include "switch_installer.h"

#include <app/functions.h>
#include <compat/functions.h>
#include <compat/state.h>
#include <config/functions.h>
#include <config/version.h>
#include <mem/functions.h>
#include <modules/module_parent.h>
#include <renderer/functions.h>
#include <util/log.h>

#include <openssl/provider.h>

#ifdef VITA3K_SWITCH32
#include "switch32_support.h"
#define SWITCH32_BOOT_NOTE(...) switch32_boot_note(__VA_ARGS__)
#else
#define SWITCH32_BOOT_NOTE(...) ((void)0)
#endif

#include <switch.h>

#ifdef BIT
#undef BIT
#endif
#ifdef BITL
#undef BITL
#endif

#include <sys/iosupport.h>

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <fstream>
#include <string>

extern "C" {
extern char *fake_heap_start;
extern char *fake_heap_end;
}

static u64 g_switch_loader_heap_base = 0;
static u64 g_switch_loader_heap_size = 0;
static u64 g_switch_trimmed_heap_size = 0;

constexpr u64 SWITCH_HEAP_ALIGNMENT = 0x200000; // svcSetHeapSize: 2 MiB granularity
// Every allocation this process makes comes out of newlib's heap: the guest
// memory pool, dynarmic's JIT code memory and NVK's buffer backing store all
// come from it, so memory withheld here is simply denied to the guest and the
// GPU. This reserve only has to cover the kernel objects libnx creates for us.
constexpr u64 SWITCH_EXTERNAL_RESERVE = 0x2000000; // 32 MiB
constexpr u64 SWITCH_EXPANDED_MEMORY_TOTAL = 0x140000000; // 5 GiB: an expanded-memory unit
constexpr u64 SWITCH_MIN_USABLE_HOST_HEAP = 0x50000000; // 1.25 GiB beyond libnx's prefix

static constexpr u64 align_heap_down(u64 size) {
    return size & ~(SWITCH_HEAP_ALIGNMENT - 1);
}

static constexpr u64 align_heap_up(u64 size) {
    return (size + SWITCH_HEAP_ALIGNMENT - 1) & ~(SWITCH_HEAP_ALIGNMENT - 1);
}

// Size newlib's heap from the memory the kernel says this process has rather
// than whatever hbloader committed: it can leave memory uncommitted on one unit
// and over-commit on another, so resizing in either direction matters.
[[maybe_unused]] static void switch_configure_heap() {
#ifdef VITA3K_SWITCH32
    // A 32-bit heap region is 1 GiB and libnx32 already sizes the heap to it.
    {
        u64 region_base = 0, region_size = 0;
        svcGetInfo(&region_base, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&region_size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
        LOG_INFO("Heap: region 0x{:X} (+{} MiB), newlib heap 0x{:X}-0x{:X}", region_base, region_size >> 20,
            reinterpret_cast<uintptr_t>(fake_heap_start), reinterpret_cast<uintptr_t>(fake_heap_end));
        return;
    }
#endif
    u64 total = 0, heap_base = 0, heap_region_size = 0, used_before = 0;
    const Result total_rc = svcGetInfo(&total, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    const Result heap_base_rc = svcGetInfo(&heap_base, InfoType_HeapRegionAddress, CUR_PROCESS_HANDLE, 0);
    const Result heap_size_rc = svcGetInfo(&heap_region_size, InfoType_HeapRegionSize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_before, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);

    if (R_FAILED(total_rc) || R_FAILED(heap_base_rc) || R_FAILED(heap_size_rc)) {
        LOG_WARN("Heap configuration skipped: svcGetInfo failed (total=0x{:X}, base=0x{:X}, region=0x{:X})",
            total_rc, heap_base_rc, heap_size_rc);
        return;
    }

    const u64 fhs = reinterpret_cast<u64>(fake_heap_start);
    const u64 fhe = reinterpret_cast<u64>(fake_heap_end);
    // svcSetHeapSize manages the whole heap region from its base. newlib's heap
    // typically starts a little above the region base (libnx internals sit below
    // it), so require fake_heap_start to be *within* the region, not equal to base.
    if (fhs < heap_base || fhs >= heap_base + heap_region_size || fhe <= fhs || fhe > heap_base + heap_region_size) {
        LOG_WARN("Heap configuration skipped: newlib heap [0x{:X},0x{:X}) outside heap region [0x{:X},+0x{:X})",
            fhs, fhe, heap_base, heap_region_size);
        return;
    }

    const u64 cur_region = fhe - heap_base; // current committed heap size, from base
    const u64 external_reserve = SWITCH_EXTERNAL_RESERVE;
    u64 new_region = total > external_reserve ? align_heap_down(total - external_reserve) : 0;

    // Preserve libnx's prefix and enough usable CPU heap for the guest pool, JIT
    // source pages, renderer structures, modules, and normal allocations.
    const u64 min_region = align_heap_up((fhs - heap_base) + SWITCH_MIN_USABLE_HOST_HEAP);
    if (new_region < min_region)
        new_region = min_region;

    LOG_INFO("Switch RAM plan: total={} MiB, loader heap={} MiB, host heap target={} MiB, NVK/system reserve={} MiB ({})",
        total >> 20, cur_region >> 20, new_region >> 20, external_reserve >> 20,
        total >= SWITCH_EXPANDED_MEMORY_TOTAL ? "expanded-memory" : "stock-memory");

    if (new_region == cur_region) {
        LOG_INFO("Heap already spans the target region (0x{:X} bytes); no repartition needed", cur_region);
        return;
    }

    const char *const direction = new_region > cur_region ? "grown" : "trimmed";
    void *addr = nullptr;
    const Result rc = svcSetHeapSize(&addr, new_region);
    if (R_FAILED(rc)) {
        LOG_WARN("Heap not {}: svcSetHeapSize(0x{:X}) failed rc=0x{:X}", direction, new_region, rc);
        return;
    }
    g_switch_loader_heap_base = heap_base;
    g_switch_loader_heap_size = cur_region;
    g_switch_trimmed_heap_size = new_region;
    // Region shrunk; let newlib grow up to the new top (its active window near
    // fake_heap_start stays mapped since new_region >> current usage).
    fake_heap_end = reinterpret_cast<char *>(heap_base + new_region);

    u64 total_after = 0, used_after = 0;
    svcGetInfo(&total_after, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_after, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    LOG_INFO("Heap {} {} MiB->{} MiB; used {} MiB->{} MiB, {} MiB of the budget left uncommitted",
        direction, cur_region >> 20, new_region >> 20, used_before >> 20, used_after >> 20,
        total_after > used_after ? (total_after - used_after) >> 20 : 0);
}

// Mesa and NVK's shader compiler report failures on stderr, which Horizon
// points at a null device - a NAK internal compiler error would otherwise reach
// the log as a bare vk::Result. Route stderr into the emulator log.
namespace {

std::mutex g_stderr_mutex;
std::string g_stderr_line;

ssize_t stderr_to_log(struct _reent *, void *, const char *ptr, size_t len) {
    // A logger that ever wrote to stderr itself would re-enter this endlessly.
    static thread_local bool reentered = false;
    if (reentered)
        return static_cast<ssize_t>(len);
    reentered = true;

    {
        const std::lock_guard<std::mutex> lock(g_stderr_mutex);
        for (size_t i = 0; i < len; i++) {
            if (ptr[i] == '\n') {
                if (!g_stderr_line.empty())
                    LOG_ERROR("[stderr] {}", g_stderr_line);
                g_stderr_line.clear();
            } else if (ptr[i] != '\r') {
                g_stderr_line.push_back(ptr[i]);
            }
        }
    }

    reentered = false;
    return static_cast<ssize_t>(len);
}

// Writes arrive as raw bytes with no file handle, exactly as libnx's own
// console device expects, so no open/close hook is needed.
const devoptab_t g_stderr_devoptab = {
    .name = "stderr",
    .structSize = 0,
    .write_r = stderr_to_log,
};

ssize_t discard_write(struct _reent *, void *, const char *, size_t len) {
    return static_cast<ssize_t>(len);
}

const devoptab_t g_null_devoptab = {
    .name = "null",
    .structSize = 0,
    .write_r = discard_write,
};

} // namespace

SwitchStdioDevices switch_detach_console_output() {
    SwitchStdioDevices previous = { devoptab_list[STD_OUT], devoptab_list[STD_ERR] };
    devoptab_list[STD_OUT] = &g_null_devoptab;
    devoptab_list[STD_ERR] = &g_stderr_devoptab;
    return previous;
}

void switch_restore_console_output(const SwitchStdioDevices &devices) {
    // Whatever stdio buffered meanwhile belongs to the detached devices.
    std::fflush(stdout);
    std::fflush(stderr);
    devoptab_list[STD_OUT] = static_cast<const devoptab_t *>(devices.out);
    devoptab_list[STD_ERR] = static_cast<const devoptab_t *>(devices.err);
}

void switch_capture_stderr() {
    devoptab_list[STD_ERR] = &g_stderr_devoptab;
}

bool switch_restore_loader_heap() {
    if (g_switch_loader_heap_size == 0 || g_switch_trimmed_heap_size == 0)
        return true;

    u64 total_before = 0, used_before = 0;
    svcGetInfo(&total_before, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_before, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);

    void *addr = nullptr;
    const Result rc = svcSetHeapSize(&addr, g_switch_loader_heap_size);
    LOG_WARN("Heap resize returned rc=0x{:X}, base 0x{:X}", rc, reinterpret_cast<u64>(addr));
    if (R_FAILED(rc)) {
        LOG_ERROR("Loader heap restore 0x{:X}->0x{:X} failed rc=0x{:X} (used 0x{:X}/0x{:X})",
            g_switch_trimmed_heap_size, g_switch_loader_heap_size, rc, used_before, total_before);
        return false;
    }

    const u64 restored_base = reinterpret_cast<u64>(addr);
    if (restored_base != g_switch_loader_heap_base) {
        LOG_ERROR("Loader heap restore returned unexpected base 0x{:X} (expected 0x{:X})",
            restored_base, g_switch_loader_heap_base);
        return false;
    }

    // Keep newlib's view consistent until control returns to hbloader. hbloader
    // originally supplied this exact end address in EntryType_OverrideHeap.
    fake_heap_end = reinterpret_cast<char *>(g_switch_loader_heap_base + g_switch_loader_heap_size);

    u64 total_after = 0, used_after = 0;
    svcGetInfo(&total_after, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_after, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    LOG_INFO("Restored hbloader heap 0x{:X}->0x{:X} at 0x{:X}; used 0x{:X}->0x{:X}, free 0x{:X}",
        g_switch_trimmed_heap_size, g_switch_loader_heap_size, g_switch_loader_heap_base,
        used_before, used_after, total_after > used_after ? total_after - used_after : 0);

    g_switch_trimmed_heap_size = 0;
    return true;
}


// Phase-A initialisation. Mirrors the Android port's initialize_session(), with
// a writable SD-card root and read-only static assets from the libnx romfs.
// See switch_state.h. The once-only start-up block in init_switch_session sets
// the same values on existing configurations (keep the two together).
void switch_vista_defaults(Config &cfg) {
    cfg.http_enable = false;
    cfg.psn_signed_in = true;
    // The Vita's 960x544 is 0.7% narrower than the Switch's 16:9: stretched, the
    // difference cannot be seen and the thin bars at the sides go.
    cfg.stretch_the_display_area = true;
}

static std::string g_session_error;
static bool g_session_error_on_card = false;
static std::string g_session_folder_as_file;

const std::string &switch_session_error() {
    return g_session_error;
}

bool switch_session_error_on_card() {
    return g_session_error_on_card;
}

const std::string &switch_session_folder_as_file() {
    return g_session_folder_as_file;
}

// A folder of ours the Switch reads as a file (DBI shows it as a 0-byte file)
// while a PC still shows a folder: its FAT entry has the archive bit, the
// Switch's mark for a file split in parts, or is damaged. The one nearest the
// card's root, without "sdmc:/".
static std::string folder_seen_as_file(const fs::path &path) {
    std::string found;
    std::error_code ec;
    for (fs::path at = path; at.has_relative_path() && at != at.parent_path(); at = at.parent_path()) {
        std::string text = at.generic_string();
        while (text.size() > 1 && text.back() == '/')
            text.pop_back();
        if (text.size() <= 6 || text.find('/') == std::string::npos)
            break; // "sdmc:" and "sdmc:/" are the card itself
        if (fs::exists(at, ec) && !fs::is_directory(at, ec))
            found = text;
    }
    if (found.rfind("sdmc:/", 0) == 0)
        found.erase(0, 6);
    return found;
}

void switch_apply_logs(const Config &cfg) {
    logging::set_file_logging_enabled(cfg.file_logging);
    logging::set_level(cfg.file_logging ? static_cast<spdlog::level::level_enum>(cfg.log_level) : spdlog::level::off);
#ifdef VITA3K_SWITCH32
    switch32_set_logs(cfg.file_logging);
#endif
}

bool init_switch_session(const fs::path &storage_path, Root &root_paths,
    std::unique_ptr<EmuEnvState> &emuenv, bool install_mode) {
    g_session_error.clear();
    g_session_folder_as_file.clear();
    g_session_error_on_card = false;
    try {
        const fs::path vita_path = storage_path / "vita" / "";

#ifdef VITA3K_SWITCH32
        // Native 32-bit vista.nro carries its own RomFS (data, shaders-builtin, icons);
        // fall back to sdmc:/switch/vista/assets only for legacy ExeFS launches.
        if (!envIsNso())
            root_paths.set_static_assets_path(fs::path("romfs:/"));
        else
            root_paths.set_static_assets_path(storage_path / "assets" / "");
#else
        // Static (read-only) assets live in the romfs bundled into the .nro.
        root_paths.set_static_assets_path(fs::path("romfs:/"));
#endif
        root_paths.set_vita_fs_path(vita_path);
        root_paths.set_log_path(storage_path);
        root_paths.set_config_path(storage_path);
        root_paths.set_shared_path(storage_path);
        root_paths.set_cache_path(storage_path / "cache" / "");
        root_paths.set_patch_path(storage_path / "patch" / "");
        root_paths.set_cheat_path(storage_path / "cheats" / "");

        if (!fs::exists(root_paths.get_vita_fs_path()))
            fs::create_directories(root_paths.get_vita_fs_path());

        fs::create_directories(root_paths.get_config_path());
        fs::create_directories(root_paths.get_cache_path());
        fs::create_directories(root_paths.get_log_path() / "shaderlog");
        fs::create_directories(root_paths.get_log_path() / "texturelog");
        fs::create_directories(root_paths.get_patch_path());
        fs::create_directories(root_paths.get_cheat_path());
        fs::create_directories(root_paths.get_shared_path() / "textures");

        // Pre-create the ux0 tree so load_users / apps scanning never hits a
        // missing directory (io::init also creates these, but the sdmc: fsdev
        // has been observed to leave a just-created dir non-openable).
        const fs::path ux0 = vita_path / "ux0";
        fs::create_directories(ux0 / "user");
        fs::create_directories(ux0 / "app");
        fs::create_directories(ux0 / "appmeta");
        fs::create_directories(ux0 / "license");
        fs::create_directories(ux0 / "data");
#ifdef VITA3K_SWITCH32
        // Where things are put by hand, there to be found on the card: games to
        // install, taiHEN plugins (ux0:tai/config.txt), rePatch/reAddcont mods,
        // ur0:data for libshacccg.suprx (vitaGL homebrew), and pictures for the
        // home screen's wallpaper.
        {
            std::error_code error;
            for (const fs::path &folder : { storage_path / "install", storage_path / "wallpapers", ux0 / "tai", ux0 / "rePatch", ux0 / "reAddcont", vita_path / "ur0" / "data" })
                fs::create_directories(folder, error);
            // install/Games, Homebrew, Themes and System software: only to sort things in.
            make_switch_install_folders();
        }
#endif

        // use_stdout=false: spdlog's stdout sink writes through the libnx software
        // console, which crashes once consoleExit runs or the renderer owns the
        // window. main_switch.cpp later redirects the session to a per-driver log.
        SWITCH32_BOOT_NOTE("session: folders made");
#ifdef VITA3K_SWITCH32
        // A game's session ends in a restart into the menu, whose log would
        // replace the game's: keep the previous session's as vista-previous.log.
        // (Before beta 2 they were vita3k.log and vita3k-previous.log: the old
        // ones go, so a report cannot send a stale one.)
        // (config.yml, which turns the logs off, is only read further down)
        logging::set_file_logging_enabled(switch32_logs_on());
        if (switch32_logs_on()) {
            const fs::path log = storage_path / "vista.log";
            const fs::path previous = storage_path / "vista-previous.log";
            const fs::path older = storage_path / "vista-previous-2.log";
            std::error_code ec;
            if (fs::is_regular_file(log, ec) && !ec && fs::file_size(log, ec) > 0 && !ec) {
                if (fs::is_regular_file(previous, ec) && !ec) {
                    std::remove(older.string().c_str());
                    std::rename(previous.string().c_str(), older.string().c_str());
                }
                std::remove(previous.string().c_str());
                std::rename(log.string().c_str(), previous.string().c_str());
            }
            std::remove((storage_path / "vita3k.log").string().c_str());
            std::remove((storage_path / "vita3k-previous.log").string().c_str());
        }
#endif
        if (logging::init(root_paths, false) != Success)
            return false;
        SWITCH32_BOOT_NOTE("session: log open");
        // Logging is synchronous on Switch (see logging.cpp) so a hard guest
        // crash cannot lose the last lines naming what was executing.

        // Bound the newlib heap so the process leaves headroom; the guest memory
        // pool is later carved from this heap. Install mode never runs guest code,
        // so it reserves nothing - leaving the address space clean for the chainload.
#ifndef __SWITCH2__ // (libounce's allocator owns the Switch 2 heap)
        if (!install_mode) {
            switch_configure_heap();
        }
#endif

        // OpenSSL 3.x on Horizon does not auto-activate its built-in providers,
        // so EVP_*_fetch("AES-...") returns null and all SCE/PKG decryption fails.
        // Load them explicitly and keep them for the process lifetime. (default =
        // AES/SHA/etc.; legacy = older ciphers some Vita content still uses.)
        static OSSL_PROVIDER *s_default_provider = OSSL_PROVIDER_load(nullptr, "default");
        static OSSL_PROVIDER *s_legacy_provider = OSSL_PROVIDER_load(nullptr, "legacy");
        if (!s_default_provider)
            LOG_ERROR("Failed to load OpenSSL default provider — decryption will not work");
        else
            LOG_INFO("OpenSSL providers loaded (default={}, legacy={})",
                s_default_provider != nullptr, s_legacy_provider != nullptr);

        LOG_INFO("{}", window_title);
        LOG_INFO("Vita3K Switch port starting up");
        LOG_INFO("Switch frontend restart revision 4 active");

        SWITCH32_BOOT_NOTE("session: OpenSSL providers %d %d", s_default_provider != nullptr, s_legacy_provider != nullptr);
        emuenv = std::make_unique<EmuEnvState>();
        SWITCH32_BOOT_NOTE("session: emulator state made");

        Config cfg{};
        char arg0[] = "vita3k";
        char *argv[] = { arg0, nullptr };
        if (config::init_config(cfg, 1, argv, root_paths, false) != Success) {
            LOG_ERROR("Failed to initialise config.");
            emuenv.reset();
            return false;
        }
#ifdef VITA3K_SWITCH32
        switch_apply_logs(cfg);
#endif

#ifdef VITA3K_SWITCH32
        // Applied once to every existing config.yml: HTTP off keeps games from
        // waiting on network requests. The setting stays changeable after.
        {
            const fs::path marker = root_paths.get_config_path() / ".defaults-naga-2026-11";
            std::error_code ec;
            if (!fs::exists(marker, ec)) {
                cfg.http_enable = false; // (switch_vista_defaults too)
                if (!cfg.config_path.empty() && config::serialize_config(cfg, cfg.config_path) != Success)
                    LOG_WARN("Could not save config.yml after applying the new defaults");
                std::ofstream(marker).close();
                LOG_INFO("Applied new default once: http-enable off");
            }
            // Games see a signed-in (offline) PSN account by default: most stop
            // asking to sign in, and leaderboards show the user's online ID.
            const fs::path psn_marker = root_paths.get_config_path() / ".defaults-psn-2026-11";
            if (!fs::exists(psn_marker, ec)) {
                cfg.psn_signed_in = true;
                if (!cfg.config_path.empty() && config::serialize_config(cfg, cfg.config_path) != Success)
                    LOG_WARN("Could not save config.yml after signing in to PSN by default");
                std::ofstream(psn_marker).close();
                LOG_INFO("Applied new default once: PSN signed in (offline)");
            }
            // The picture fills the screen: the Vita's 960x544 is 0.7% narrower
            // than 16:9, too little to see stretched, but it left thin bars.
            const fs::path stretch_marker = root_paths.get_config_path() / ".defaults-stretch-2026-11";
            if (!fs::exists(stretch_marker, ec)) {
                cfg.stretch_the_display_area = true;
                if (!cfg.config_path.empty() && config::serialize_config(cfg, cfg.config_path) != Success)
                    LOG_WARN("Could not save config.yml after turning on Stretch to screen");
                std::ofstream(stretch_marker).close();
                LOG_INFO("Applied new default once: Stretch to screen on");
            }
        }
#endif

        if (!install_mode) {
            // Reserve the page-table backing before Vulkan and worker threads
            // fragment Horizon's address regions.
            if (!switch_reserve_guest_region())
                LOG_ERROR("Early guest page-table reservation failed; will retry at game launch");
        }

#ifdef VITA3K_SWITCH32
        // The folder was sdmc:/switch/vita3k32 (vista_move.h): settings that still
        // name it (the Vita drive, a wallpaper of one's own) name the new one. A Vita
        // drive left in the old folder opened empty, and the home screen's remake of
        // the HOME menu shortcuts found no games: it is asked for again.
        {
            static const std::string old_dir = "sdmc:/switch/vita3k32/", new_dir = VITA3K_SWITCH_SD_DIR;
            bool moved = false;
            for (std::string *value : { &cfg.vita_fs_path, &cfg.switch_home_wallpaper }) {
                if (value->rfind(old_dir, 0) == 0) {
                    *value = new_dir + value->substr(old_dir.size());
                    moved = true;
                }
            }
            if (moved) {
                if (!cfg.config_path.empty() && config::serialize_config(cfg, cfg.config_path) != Success)
                    LOG_WARN("Could not save config.yml with the new folder");
                std::error_code ec;
                if (fs::is_directory(VITA3K_SWITCH_SD_DIR "forwarders", ec))
                    std::ofstream(VITA3K_SWITCH_SD_DIR ".remake_shortcuts", std::ios::app).close(); // keeps the ones made
                LOG_INFO("Settings: paths in the old folder now name {}", new_dir);
                SWITCH32_BOOT_NOTE("session: settings moved to the new folder");
            }
        }
#endif

        fs::create_directories(cfg.get_vita_fs_path());

        SWITCH32_BOOT_NOTE("session: config read");
        if (!app::init(*emuenv, cfg, root_paths, install_mode)) {
            LOG_ERROR("Failed to initialise emulated environment.");
            emuenv.reset();
            return false;
        }

        // Install mode stops here: cfg + filesystem paths are set, which is all the
        // installer touches. Everything below stands up heavyweight runtime state
        // (Vulkan, HLE tables, apps/users) that must not exist during the chainload.
        if (install_mode)
            return true;

        SWITCH32_BOOT_NOTE("session: file system and motion up");
        // The Vulkan devices are listed when a game starts (main_switch.cpp), not here: the
        // home screen draws with OpenGL, and opening the GPU for NVK this early, right after
        // the previous process, sometimes never came back (libnx's nv clean-up waiting on
        // its transfer memory: a start black for good).
        emuenv->vulkan_device_info.reset();

        if (emuenv->cfg.controller_binds.empty() || emuenv->cfg.controller_binds.size() != 15
            || emuenv->cfg.controller_axis_binds.empty() || emuenv->cfg.controller_axis_binds.size() != 6) {
            app::reset_controller_binding(*emuenv);
        }

        SWITCH32_BOOT_NOTE("session: emulator initialised");
        init_libraries(*emuenv);
        SWITCH32_BOOT_NOTE("session: HLE libraries registered");

        if (!app::init_apps_list(*emuenv))
            LOG_ERROR("Failed to initialise apps list.");

        app::load_users(*emuenv);
        if (!app::ensure_current_user(*emuenv)) {
            LOG_ERROR("Failed to initialize active user.");
            return false;
        }
        compat::load_from_disk(emuenv->compat, std::filesystem::path(emuenv->cache_path.string()));
        return true;
    } catch (const std::exception &error) {
        SWITCH32_BOOT_NOTE("session: exception: %s", error.what());
        g_session_error = error.what();
        const auto *fs_error = dynamic_cast<const fs::filesystem_error *>(&error);
        g_session_error_on_card = fs_error != nullptr;
        if (fs_error) {
            g_session_folder_as_file = folder_seen_as_file(fs_error->path1());
            if (!g_session_folder_as_file.empty())
                SWITCH32_BOOT_NOTE("session: the Switch reads the folder %s as a file", g_session_folder_as_file.c_str());
        }
        LOG_ERROR("Failed to initialize Switch storage path '{}': {}", storage_path, error.what());
        emuenv.reset();
        return false;
    }
}

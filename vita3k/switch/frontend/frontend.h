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

// The 32-bit Switch build's home screen, after the Vita's: the games as
// bubbles on pages, and each game's own LiveArea, from which it starts. It
// runs before a game, on an OpenGL context the host provides, and is gone
// (textures, buffers, threads) when run() returns.

#pragma once

#include "fe_font.h"
#include "fe_sound.h"

#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace vfe {

enum Button : uint32_t {
    BUTTON_UP = 1u << 0,
    BUTTON_DOWN = 1u << 1,
    BUTTON_LEFT = 1u << 2,
    BUTTON_RIGHT = 1u << 3,
    BUTTON_A = 1u << 4,
    BUTTON_B = 1u << 5,
    BUTTON_X = 1u << 6,
    BUTTON_Y = 1u << 7,
    BUTTON_L = 1u << 8,
    BUTTON_R = 1u << 9,
    BUTTON_PLUS = 1u << 10,
    BUTTON_MINUS = 1u << 11,
};

struct Input {
    uint32_t held = 0; // Button bits
    float stick_x = 0, stick_y = 0; // -1..1, y up
    bool touching = false;
    float touch_x = 0, touch_y = 0; // logical 1280x720
};

struct Status {
    int hour = -1, minute = 0; // local time, hour -1 when unknown
    int year = 0, month = 0, day = 0; // month 1-12, day 1-31; 0 when unknown
    int weekday = -1; // 0 Sunday
    bool hours_24 = false; // the System settings' time format
    int date_format = 2; // 0 YYYY/MM/DD, 1 DD/MM/YYYY, 2 MM/DD/YYYY
    int battery = -1; // percent, -1 when unknown
    bool charging = false;
};

// How the home screen looks (the Theme settings).
struct Theme {
    // A wallpaper of the home screen's own (aero, aurora, lagoon, dusk,
    // graphite), "game" for the focused game's picture, or an image file.
    std::string wallpaper = "aero";
    std::string accent = "aqua"; // aqua, green, violet, amber, rose
    bool moving_bubbles = true;
    bool music = true; // the home screen's music (fe_music.h)
    std::string music_file; // one song played in Vista's music's place (a Vita theme's or the player's), or "vista"
    bool square_icons = false; // square tiles in a grid, not the Vita's bubbles
    int icon_size = 1; // 0 small (more to a row), 1 medium, 2 large (fewer)
    bool flat_icons = false; // no glossy shine on the bubbles and tiles

    // A Vita theme's look, when the wallpaper is its first picture (the host
    // reads its theme.xml, see Host::vita_theme_look): a picture for each page of
    // the home screen in turn (the first is `wallpaper`) and the colour of the
    // words on each (0xRRGGBB, -1 for Vista's own white), its Settings icon, and
    // its information bar's colour and the colour of what is on it.
    std::vector<std::string> page_wallpapers;
    std::vector<int> page_text_colors;
    std::string settings_icon;
    int bar_color = -1, indicator_color = -1;
    std::string vita_accent; // the accent nearest its colours (nearest_accent), empty for none
    // Whether that look is for this wallpaper (a wallpaper chosen since is not).
    bool vita_look() const { return !page_wallpapers.empty() && page_wallpapers.front() == wallpaper; }
};

// Emulator settings as the settings screen shows them: pages of options, each
// a list of choices. The host builds them from its configuration and writes
// back the chosen values.
struct SettingChoice {
    std::string label;
    std::string value;
};

struct Setting {
    std::string key;
    std::string label;
    std::vector<SettingChoice> choices;
    int value = 0; // the current choice
    int global = -1; // a game's settings: the global choice, to mark differences
    // Typed rather than chosen (the PSN online ID): its one choice is the text,
    // and A opens the console's keyboard.
    bool text = false;
    bool secret = false; // shown as dots and its last few letters (an API key)
    bool action = false; // A does something (no choices to pick from)
    bool status = false; // read-only status indicator (no picker, not saved)
    int max_length = 16;
    std::string locked; // why it cannot be turned on now: it is off and greyed, and A says this
    std::string shown_with; // only there while this off/on setting of its page is on
    std::string shown_with_value; // ... or while it has this value
    std::string hidden_with_value; // ... or while it has any other value
    std::string subpage; // opens the nested SettingsPage with this title
};

struct SettingsPage {
    std::string title;
    std::vector<Setting> settings;
    // A page that is a screen of its own rather than a list ("update": Software Update).
    std::string screen;
    bool subpage = false; // opened from inside another page rather than shown at level 0
};

struct SettingsScope {
    std::string title_id; // empty: the global settings
    bool own = false; // a game with its own settings (else it follows the global ones)
    std::vector<SettingsPage> pages;
};

// The Library: what waits in the install folder, and how much the installed
// games and the card hold.
struct LibraryItem {
    std::string path; // the file (or a dumped game's folder) in the install folder
    std::string kind; // Game, Update, Add-on, Homebrew, Archive, Firmware
    std::string title, title_id, version;
    uint64_t size = 0;
    std::string icon; // a picture file for it, if there is one
    std::string note; // what it is for, or why it cannot install yet
    bool blocked = false; // installing it would fail (no licence, no game for an update)
    bool download = false; // not a file here: installing it downloads it (path names what)
    bool folder = false; // a game dumped as its folder (NoNpDrm, FAGDec), not a file
    std::string source; // optional source tag ("USB · Drive", "SMB · Share"), empty for SD
    bool can_delete = true; // false for USB, SMB, and custom user scan folders
};

struct Library {
    std::vector<LibraryItem> pending;
    // Installed games' status: title ID -> 0 nothing .. 6 playable (Vita3K's
    // CompatibilityState). From Vista's own list (aks796/vista-compatibility,
    // tested on the Switch) where it has the game, else from Vita3K's PC list.
    // Not listed: absent.
    std::map<std::string, int> compat;
    // Vista's list's note for a game (how fast it runs, what to know).
    std::map<std::string, std::string> compat_note;
    bool compat_switch = false; // some status came from Vista's own list
    std::map<std::string, uint64_t> sizes; // installed title ID -> bytes
    // Installed title ID -> seconds played, when last played and when
    // installed (Unix times); a game never played is not in the first two.
    std::map<std::string, int64_t> played, last_played, added;
    bool sizes_known = false;
    uint64_t free_bytes = 0, total_bytes = 0;
};

// Work the host does on a thread of its own while the screen waits.
// find_icons: SteamGridDB's choices for a game (take_icon_choices); set_icon:
// "<title id>\n<url>" (no url: the game's own icon again); rename_game:
// "<title id>\n<name>" (no name: the game's own again).
// store_download: "<repo>\n<asset>" from the Store into the install folder
// (job_output names the file);
// download_firmware: Sony's system software into the install folder;
// download_compiler: the shader compiler into ur0:data (job_progress says how far).
// theme_download: StoreTheme::line() of a theme into the install folder's Themes
// (job_output names the file).
// patch_on, patch_off: "<title id>\n<GamePatch::id>": a patch installed (downloaded
// first) or turned on for a game, and removed or turned off.
enum class Job { delete_game, delete_saves, delete_file, add_shortcut, find_icons, set_icon, rename_game, download_firmware, download_compiler, store_download, theme_download, delete_theme, patch_on, patch_off };

// Software Update (Settings): this Vista, the newest on GitHub, and Xenosphere
// on this Switch. The host checks at the home screen's start (nothing happens
// offline); take_update gives what it knows whenever that changes.
struct SoftwareUpdate {
    std::string version; // this Vista: "1.0 RC2", a beta "1.0 RC2 beta (r117)"
    std::string build; // its core's build id ("3e5cb129"), when known
    bool checking = false; // a check is on its way
    bool reached = false; // GitHub has answered, now or not long before
    int64_t checked = 0; // when (Unix time)
    bool newer = false; // GitHub has a newer Vista: the release below
    bool installable = false; // ... which installs here (it is signed)
    bool current = false; // the release below is this very Vista
    std::string name, tag, notes, page, published; // GitHub's newest release
    uint64_t size = 0;
    // Xenosphere for the Atmosphère this Switch runs: 0 not known, 1 the newest
    // build, 2 an older build, 3 Atmosphère without it.
    int xenosphere = 0;
    std::string atmosphere;
    std::string xenosphere_key; // what is new about it (its notice is shown once for each)
};

// The Store: Vita ports on GitHub (the "Vita Ports" list), which of them are
// installed and which have a newer release.
struct StoreAsset {
    std::string name, url, title_id, app_ver;
    uint64_t size = 0;
};

// One release of a port, for its version history.
struct StoreRelease {
    std::string tag, name, published; // published as "YYYY-MM-DD..."
    std::string notes; // its release notes as plain text
};

struct StorePort {
    std::string repo, name, title, author, description, url;
    std::string tag, published; // its newest release ("" : none yet), published as "YYYY-MM-DD..."
    // vpk: installs here; pc: put together on a computer; source: no release yet.
    std::string kind;
    std::vector<StoreAsset> assets; // the VPKs of the newest release
    std::string icon; // a picture file
    std::string art; // a wider picture (its LiveArea's background), or none
    // What it is and what the player brings, from its README: the files it
    // needs, about how big they are, and where they go (ux0:data/...).
    std::string summary, needs, needs_size, data_folder;
    uint64_t downloads = 0; // its releases' downloads on GitHub, added up
    bool free = false; // the game itself costs nothing (freeware, a shareware demo)
    // What kind of port: android (an Android game's own code on a .so loader),
    // decomp (built from a decompilation or a static recompilation), native
    // (a source port, an engine remake, a PC game's data on a Vita runner).
    std::string category;
    // How its official art is looked up when it has no picture (SteamGridDB),
    // or when its picture says little of the game (prefer_official).
    long steam_app = 0;
    std::string art_search;
    int art_year = 0;
    bool prefer_official = false;
    // Its place on the Store LiveArea's wall of pictures (1 first; 0: by downloads).
    int showcase = 0;
    // `art` is the game's official art (a logo across it): shown whole, not
    // cropped as a LiveArea background is.
    bool art_whole = false;
    // Installed, but the player's own game files are not in its data folder yet.
    bool data_missing = false;
    std::vector<StoreRelease> releases; // the newest first (catalog, then what GitHub said since)
    bool installed = false; // one of its VPKs' games is installed
    bool update = false; // a newer release than the one installed (or followed)
    bool followed = false; // a port made on a computer whose releases are watched
};

struct Store {
    std::vector<StorePort> ports;
    bool checked = false; // newer releases were looked for online
};

// The Store's Themes: custom Vita themes from PSVita Custom Themes (psvt.ovh,
// Red Squirrel's free repository), a page of its list at a time. Official
// PlayStation themes are left out.
struct StoreTheme {
    std::string id; // the site's ID of this version of it (its download and its picture)
    std::string title, tags; // tags: as the site lists them, comma separated
    uint64_t downloads = 0;
    std::string preview; // its picture, once it is on the card (a file)
    bool installed = false;
    // One line of it (and back), to pass it through a job or a restart.
    std::string line() const;
    static bool from_line(const std::string &line, StoreTheme &out);
};

inline constexpr const char *THEME_SORT_KEYS[] = { "popular", "downloads", "id", "trending" };
inline constexpr int THEME_SORTS = 4;

struct ThemeList {
    int sort = 0; // THEME_SORT_KEYS
    std::string search;
    std::vector<StoreTheme> themes;
    int pages_read = 0, pages = 0; // the site's pages of this list (0: not known yet)
    bool busy = false; // a page is being read
    bool failed = false; // the last page could not be read
    bool more() const { return !busy && (pages == 0 || pages_read < pages); }
};

// A game's patches (its options' Patches): Vista's patch list (aks796/vista-patches)
// and Vita3K's (Vita3K/vita3k-patches).
struct GamePatch {
    std::string id; // "vita3k:<key>" Vita3K's, else the list's
    std::string name, author, summary;
    // code: a change to the game's code (Vita3K's list), on or off; plugin: a taiHEN
    // plugin; files: files the game reads in place of its own (rePatch, reAddcont)
    std::string kind;
    std::string version; // the release it is (plugin, files)
    std::string source; // where it is from ("github.com/<owner>/<repo>", a site)
    uint64_t size = 0; // its download
    bool recommended = false;
    bool on = false; // installed, or turned on
    bool update = false; // installed, and the list has a newer release
    std::string blocked; // the patch that has to come off first (only one can have files in the game)
    std::string needs_update; // the game's update it needs, when an older one is installed
};
struct GamePatches {
    // Installed title ID -> its patches, the recommended first. Games with none are not in it.
    std::map<std::string, std::vector<GamePatch>> games;
    bool checked = false; // the lists came from GitHub this time (else the card's copies)
};
// One of SteamGridDB's icons for a game: its picture (RGBA) and where it is.
struct IconChoice {
    int width = 0, height = 0;
    std::vector<uint8_t> rgba;
    std::string url;
};

// A SteamGridDB key already on the card: where it was found (another homebrew
// app's settings, or the file setup names) and the key.
struct FoundKey {
    std::string source;
    std::string key;
};

// What NaGaa95's Vita3K-nx has on the SD card that Vista lacks, to bring over
// (moved: the same card), game by game. The install screen does the moving:
// Result's install_path is bring_over_path() of what stays behind.
struct BringOverTitle {
    std::string title_id;
    std::string name; // its param.sfo's, else the title ID
    std::string icon; // its icon0.png, or empty
    bool game = false, update = false, addons = false, save = false, licences = false;
    int trophies = 0;
};
struct BringOver {
    std::vector<BringOverTitle> titles;
    int data = 0; // ux0:data folders (ports and homebrew), and trophy sets of no game
    bool firmware = false; // the system software, when Vista has none
    bool compiler = false; // the shader compiler, likewise
    bool any() const { return !titles.empty() || data || firmware || compiler; }
};
inline constexpr const char *BRING_OVER_VITA3K_NX = "bring-over:vita3k-nx";
// What stays in Vita3K-nx, after BRING_OVER_VITA3K_NX: "?left=" and title IDs,
// or these for the rest, comma separated.
inline constexpr const char *BRING_OVER_DATA = "ux0:data";
inline constexpr const char *BRING_OVER_FIRMWARE = "system";
inline constexpr const char *BRING_OVER_COMPILER = "compiler";
std::string bring_over_path(const std::vector<std::string> &left);
// False when `path` is not a bring over; `left` gets what stays behind.
bool parse_bring_over_path(const std::string &path, std::vector<std::string> &left);

// File Explorer (SD, USB, SMB) and Library scan folders.
struct ExplorerUsb {
    std::string id;
    std::string label;
    std::string fs_name;
    std::string root_path; // e.g. "ums0:/"
    uint64_t capacity = 0;
};

struct ExplorerSmb {
    std::string id;
    std::string name;
    std::string server;
    std::string share;
    std::string path;
    std::string user;
    std::string password;
    std::string domain;
    bool auto_mount = true;
    int state = 0; // 0 disconnected, 1 connecting, 2 connected, 3 failed
    std::string error;
    std::string root_path;   // e.g. "vsmb_pc:/"
    std::string browse_path; // e.g. "vsmb_pc:/PSVita"
};

struct ExplorerScanFolder {
    int source = 0; // 0 SD, 1 USB, 2 SMB
    std::string label;
    std::string resolved_path; // empty when USB unplugged or SMB disconnected
    bool builtin = false;
};

struct ExplorerEntry {
    std::string name;
    std::string path;
    std::string kind;   // "", "PKG", "VPK", "ZIP", "7Z", "VCI", "PUP", "SYS", "GAME"
    std::string detail; // title ID, "NoNpDrm dump", "work.bin next to file", etc.
    uint64_t size = 0;
    bool directory = false;
    bool installable = false; // direct installable file or detected Vita dump folder
    bool game_dump = false;
    bool scanned = false; // subfolder currently in Library scan list
};

struct ExplorerState {
    std::vector<ExplorerUsb> usb;
    std::vector<ExplorerSmb> smb;
    std::vector<ExplorerScanFolder> scan_folders;
    uint64_t generation = 0;
};

struct ExplorerListing {
    std::string path;
    std::string error;
    std::vector<ExplorerEntry> entries;
    bool busy = false;
    bool is_builtin_scan = false;
    bool is_custom_scan = false;
    bool can_scan = false;
    bool has_installables = false;
};

// Lossless.dll in Vista's own folder: not there, only there, or in the shared one too.
enum class LosslessFile { none, own, both };

class Host {
public:
    virtual ~Host() = default;
    // Reads this frame's input; false when the system asks the program to end.
    virtual bool poll(Input &input) = 0;
    virtual void present() = 0;
    virtual void drawable_size(int &width, int &height) = 0;
    virtual Status status() = 0;
    virtual double seconds() = 0; // a monotonic clock

    // Settings: a game's (title_id) or the global ones (empty). False when the
    // host has none.
    virtual bool load_settings(const std::string &title_id, SettingsScope &out) { return false; }
    // Saves a scope; for a game, this gives it its own settings.
    virtual void save_settings(const SettingsScope &scope) {}
    // A game goes back to the global settings.
    virtual void reset_settings(const std::string &title_id) {}
    // The global settings' values as Vista comes, into `scope` (only the
    // settings default_kept() leaves alone keep theirs). False: not available.
    virtual bool default_settings(SettingsScope &scope) { return false; }
    // What Vita3K-nx has that Vista lacks (nothing is moved yet).
    virtual BringOver find_vita3k_nx() { return {}; }
    // The console's keyboard; false when nothing was typed (cancelled). The
    // hint shows while the field is empty.
    virtual bool edit_text(const std::string &title, std::string &text, int max_length, const std::string &hint = {}, bool any_script = false) { return false; }
    // Small choices the screen remembers (the Library's order).
    virtual std::string preference(const std::string &key) { return {}; }
    // SteamGridDB keys found on the card (setup offers them), each key once.
    virtual std::vector<FoundKey> find_steamgriddb_keys() { return {}; }
    virtual void set_preference(const std::string &key, const std::string &value) {}
    // Lossless.dll in Vista's own folder: moving it to the one homebrew shares, or
    // deleting it when that has one already.
    virtual LosslessFile lossless_file() { return LosslessFile::none; }
    virtual bool share_lossless() { return false; }
    virtual bool delete_own_lossless() { return false; }

    // Sound: the host plays what `mixer` renders until stop_audio.
    virtual void start_audio(Mixer &mixer) {}
    // The player's own songs for the home screen (place 0) or the Store (1),
    // from SD card > switch/vista/music/home and /store; none: Vista's own
    // music plays there.
    virtual std::vector<std::string> music_files(int place) { return {}; }
    // One of them, decoded as it plays (Ogg here; the console adds MP3 and
    // M4A); nullptr when it cannot be read. Called on the music's own thread.
    virtual std::unique_ptr<MusicSource> open_music(const std::string &path) { return open_ogg(path); }
    virtual void stop_audio() {}
    // The "Menu sounds" setting, which can change while the screen is up.
    virtual bool sounds_enabled() { return true; }

    virtual void log(const std::string &line) {}

    // The home screen's look (Theme settings).
    virtual Theme theme() { return {}; }
    // Fills in the look of the Vita theme whose first picture is the theme's
    // wallpaper (pages, colours, Settings icon), and clears it for any other.
    virtual void vita_theme_look(Theme &theme) {}

    // The Library: a scan runs on the host's own thread; take_library gives
    // what it has found whenever there is more (sizes come last).
    virtual void scan_library() {}
    virtual bool take_library(Library &out) { return false; }
    // Deleting: a game (with its updates and add-ons), its saved data, or a
    // file in the install folder. job_finished is true once it is done.
    virtual bool start_job(Job job, const std::string &target) { return false; }
    virtual bool job_finished(bool &ok) {
        ok = false;
        return true;
    }
    // Stops a job that downloads; job_finished comes soon after.
    virtual void cancel_job() {}
    // Why the last job failed, when it says.
    virtual std::string job_message() { return {}; }
    // Games can go on the HOME menu as shortcuts of their own.
    virtual bool shortcuts_available() { return false; }
    // Vista was started over a game from the Homebrew Menu (no icon of its own).
    virtual bool started_over_game() { return false; }
    // After a find_icons job: what it found.
    virtual bool take_icon_choices(std::vector<IconChoice> &out) { return false; }
    // The icon the player chose for a game (empty: its own).
    virtual std::string app_icon(const std::string &title_id) { return {}; }
    // The installed games' patches (scan_patches, then take_patches when they are
    // known, and again when the lists came from GitHub). Jobs patch_on and patch_off.
    virtual void scan_patches() {}
    virtual bool take_patches(GamePatches &out) { return false; }
    // The Store's ports (scan_store, then take_store when they are known).
    virtual void scan_store() {}
    virtual bool take_store(Store &out) { return false; }
    // Watch a port made on a computer for new releases (or stop).
    virtual void follow_port(const std::string &repo, bool follow) {}
    // A web page in the console's browser. False when it cannot be shown.
    virtual bool open_web_page(const std::string &url) { return false; }
    // What the last job made (a store_download's file).
    virtual std::string job_output() { return {}; }
    // The Store's themes: find_themes starts a list over (an order, a search),
    // more_themes reads its next page; take_themes when something has changed
    // (a page read, a picture come).
    virtual void find_themes(int sort, const std::string &search) {}
    virtual void more_themes() {}
    virtual bool take_themes(ThemeList &out) { return false; }
    // An installed Vita theme from the Store (StoreTheme::line) on the home
    // screen: its first picture as the wallpaper, and its music. False when it
    // is not installed.
    virtual bool use_vita_theme(const std::string &theme) { return false; }

    // Software Update: what the host knows (true when it has changed since the
    // last call), and a check of GitHub now (Software Update's page opened).
    virtual bool take_update(SoftwareUpdate &out) { return false; }
    virtual void check_update() {}
    // The newest Vista downloaded and installed over this one, on a thread of its
    // own while the home screen goes on; Vista starts again after (Action::restart).
    // Its progress (0..1, below 0 not known yet) and step ("Downloading",
    // "Installing"), whether it has finished, and why it failed.
    virtual bool start_update() { return false; }
    virtual float update_progress(std::string &step) {
        step.clear();
        return -1.f;
    }
    virtual bool update_finished(bool &ok) {
        ok = false;
        return true;
    }
    virtual std::string update_message() { return {}; }

    // A download job's share done (0..1, below 0: not known yet) and its step.
    virtual float job_progress(std::string &label) {
        label.clear();
        return -1.f;
    }

    // The setup screens, on the first start (and from Settings).
    virtual bool setup_wanted() { return false; }
    virtual void setup_finished(const Theme &theme) {}
    virtual bool system_software_installed() { return true; }
    virtual bool system_software_waiting() { return false; } // downloaded, not installed yet
    virtual bool shader_compiler_installed() { return true; }
    virtual std::string user_name() { return {}; }
    virtual void set_user_name(const std::string &name) {}
    // Whether the console can reach the internet now (the setup offers what
    // to put on the SD card from a computer when it cannot).
    virtual bool online() { return true; }
    // The Vita's system language (SceSystemParamLang: 1 English (US), 0
    // Japanese, ...): what games show. Before the setup has run, the
    // console's own language.
    virtual int system_language() { return 1; }
    virtual void set_system_language(int language) {}
    // Whether the system gives Vista the Vita's memory layout (Xenosphere, the
    // Atmosphère Vista needs for games), and Atmosphère's version ("1.12.2", or
    // empty when it cannot be read): setup and a game's start say where to get it.
    virtual bool vita_layout() { return true; }
    virtual std::string atmosphere_version() { return {}; }
    // The line System Settings shows for the system's version ("22.5.0|AMS 1.11.2|E"),
    // or empty: Xenosphere's download page opens at the build for it.
    virtual std::string system_line() { return {}; }
    // A game copied into ux0:app as it was dumped (NoNpDrm) is still encrypted
    // and cannot start: 0 it is not, 1 it is and its work.bin is there to decrypt
    // it with (folder: where it is, for the installer), 2 it is without one.
    virtual int app_encryption(const std::string &title_id, std::string &folder) { return 0; }

    // File Explorer (SD, USB, SMB) and custom Library scan folders.
    virtual bool explorer_available() { return false; }
    virtual uint64_t explorer_generation() { return 0; }
    virtual ExplorerState explorer_state() { return {}; }
    virtual void explorer_browse(const std::string &path) {}
    virtual bool explorer_take_listing(ExplorerListing &out) { return false; }
    virtual bool explorer_toggle_scan(const std::string &path) { return false; }
    virtual bool explorer_remove_scan(size_t custom_index) { return false; }
    virtual bool explorer_eject_usb(const std::string &volume_id, std::string &error) { return false; }
    virtual void explorer_smb_connect(const std::string &id) {}
    virtual bool explorer_smb_disconnect(const std::string &id, std::string &error) { return false; }
    virtual void explorer_smb_save_and_test(const ExplorerSmb &share) {}
    virtual bool explorer_smb_test_done(bool &ok, std::string &message, std::string &saved_id) { return false; }
    virtual void explorer_smb_cancel() {}
    virtual bool explorer_smb_delete(const std::string &id) { return false; }
};

struct AppInfo {
    std::string title_id;
    std::string title; // the name the player gave it, else its own
    std::string own_title; // its param.sfo's
    std::string version;
    std::string app_dir; // the host path of ux0:app/<id>
    std::string icon; // an icon the player chose (SteamGridDB), else its icon0.png
    bool own_settings = false; // has its own settings
    bool settings_app = false; // the system's Settings bubble (the frontend adds it)
    bool store_app = false; // the Store's bubble (the frontend adds it, after Settings)
    bool folder = false; // a folder on the Games page (the frontend adds it)
    std::vector<int> inside; // the apps in it, by their place in the frontend's list
};

struct Options {
    std::vector<FontSource> regular_fonts;
    std::vector<FontSource> bold_fonts;
    std::string focus_title_id; // the bubble to start on
    std::string notice; // shown for a few seconds at the start
    std::string install_dir; // what the empty library points to
    // The installed firmware's vs0 (host path), for the system's own pictures:
    // the Settings app's bubble, LiveArea and background, the home wallpapers.
    std::string system_dir;
    bool open_library = false; // start on the Library (after an install)
    bool open_store = false; // start on the Store (after one of its installs)
    std::string store_theme; // ...on this theme's page (StoreTheme::line), after it installed
    std::string cache_dir; // where the home screen keeps what it made (its wallpapers)
    std::string sounds_file; // the sounds as made with the app (read when none are kept yet)
    std::string app_icon; // Vista's own icon (data/home/icon.jpg, the NRO's), on setup's welcome card
    std::string xenosphere_icon; // Xenosphere's (data/home/xenosphere.png, its repo's assets/icon-256.png), on its card
    std::string setup_icons; // the setup steps' icons (data/home/setup, made by switch32/setup_icons/make.sh)
    std::string support_qr; // a QR code of Vista's Ko-fi page (data/home/kofi-qr.png, switch32/branding/make_qr.swift)
    std::string discord_qr; // and of its Discord (data/home/discord-qr.png)
    // Discord's icon on the Report a problem card (data/home/discord.png: the
    // Discord app's own icon, cropped to its tile; Discord's brand guidelines
    // allow it to point to a server).
    std::string discord_icon;
    // The screen's words and the Store's descriptions in the Vita's languages (fe_lang.h).
    std::vector<std::string> lang_dirs;
};

// restart: Vista starts again (a Software Update installed).
enum class Action { launch, install, exit, restart };

struct Result {
    Action action = Action::exit;
    std::string title_id;
    std::string install_path; // install: one file or folder (empty: install all waiting)
    bool from_store = false; // install: the Store's download (back to the Store after)
    bool from_setup = false; // install: what setup's end brings (back to the games after, not the Library)
    std::string store_theme; // install: a theme from the Store (StoreTheme::line), its page after
    std::string install_zrif; // optional zRIF typed from File Explorer for a .pkg
};

// "•••• 1a2b": a secret setting as its list shows it.
inline std::string secret_label(const std::string &value) {
    return value.size() <= 4 ? std::string("\u2022\u2022\u2022\u2022") : "\u2022\u2022\u2022\u2022 " + value.substr(value.size() - 4);
}

// The GL context is current and its functions are loaded when this is called.
Result run(Host &host, const std::vector<AppInfo> &apps, const Options &options);

} // namespace vfe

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

#pragma once

// Games' patches, for the home screen's Patches (vfe::GamePatches):
//  - Vista's patch list, patches.json in the public aks796/vista-patches
//    repository: taiHEN plugins (written to ux0:tai and tai/config.txt) and
//    files a game reads in place of its own (unpacked into ux0:rePatch and
//    ux0:reAddcont), each downloaded from where its author put it;
//  - Vita3K's patch list (Vita3K/vita3k-patches, patchlist.xml): changes to a
//    game's code, on or off in patch/patch_config.xml (patch/patch.h).
// 60 fps is not a patch here: it is the game's Vblank rate setting
// (modules/guest_code_fixes.cpp).
// The lists are read from the card at once and fetched again on a thread of
// their own (not more than every few hours); what a patch put on the card is
// written down (patches/installed.yml), so removing it takes exactly that away
// and puts back any file of the player's it covered.

#include "frontend/frontend.h"

#include <util/fs.h>

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// A patch of Vista's list (patches.json): {"id", "name", "author", "summary",
// "kind": "plugin" | "files", "titles": [...], "recommended", "version", "url",
// "size", "sha256", "source", "map": [{"from", "to"}]}. A plugin is one .suprx;
// files are an archive (zip or 7z) or one file. A map's "from" is a folder in
// the archive ("" all of it), its "to" where that goes ("ux0:rePatch/{title}/":
// {title} is the installed game's ID); without a map, rePatch/<id>/ and
// reAddcont/<id>/ in the archive go to the game's, else a <title id>/ folder in it (or,
// without one, everything) to its rePatch. "needs_update" is the game's update it was
// made for ("1.03"): with an older one installed it stays off.
struct PatchListEntry {
    std::string id, name, author, summary, kind, version, url, sha256, source, needs_update;
    std::vector<std::string> titles;
    std::vector<std::pair<std::string, std::string>> map;
    uint64_t size = 0;
    bool recommended = false;
};
bool parse_patch_list(const std::string &json, std::vector<PatchListEntry> &out);

class PatchWorker {
public:
    // A game the worker knows: its folder in ux0:app and its version (param.sfo).
    struct Game {
        std::string app_path, version;
    };
    // `bundled` is the list as Vista came with it (data/patches/patches.json),
    // `state_dir` what the worker keeps (switch/vista/patches/), `vita_dir` the
    // Vita's drives (vita/: ux0, ur0), `patch_dir` Vita3K's patch folder.
    PatchWorker(std::string bundled, std::string state_dir, std::string vita_dir, std::string patch_dir,
        std::map<std::string, Game> games);
    ~PatchWorker();

    void scan();
    bool take(vfe::GamePatches &out);

    // Jobs: a patch put on a game (downloaded and installed) or taken off.
    bool start(const std::string &title_id, const std::string &patch_id, bool on);
    void cancel() { m_cancel = true; }
    bool finished(bool &ok);
    float progress(std::string &label);
    std::string message();

private:
    void run_scan(bool fetch);
    void build(vfe::GamePatches &out);
    void publish(const vfe::GamePatches &patches);
    bool run_job(const std::string &title_id, const std::string &patch_id, bool on, std::string &error);
    fs::path backup_path(const std::string &title_id, const std::string &patch_id, const std::string &rel) const;
    bool install(const PatchListEntry &entry, const std::string &title_id, std::string &error);
    bool remove(const std::string &title_id, const std::string &patch_id, std::string &error);
    bool set_code_patch(const std::string &title_id, const std::string &key, bool on, std::string &error);
    void set_progress(float value, const std::string &label);

    std::string m_bundled, m_state_dir, m_vita_dir, m_patch_dir;
    std::map<std::string, Game> m_games;
    std::thread m_scan_thread, m_job_thread;
    std::atomic<bool> m_stop{ false }, m_cancel{ false }, m_scanning{ false };
    std::mutex m_mutex;
    std::vector<PatchListEntry> m_list; // Vista's list as last read (guarded by m_mutex)
    vfe::GamePatches m_patches;
    bool m_fetched = false;
    int m_published = 0, m_taken = 0;
    std::atomic<bool> m_done{ true }, m_ok{ false };
    float m_progress = -1.f;
    std::string m_label, m_message;
};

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

// The home screen's Store: Vita ports from GitHub. The catalog ships with the
// app (data/store/ports.json, made by switch32/store/make_store.py from the
// "Vita Ports" star list); newer releases of what is installed are asked of
// GitHub on a thread of its own, and downloads go to the install folder.

#include "frontend/frontend.h"

#include <atomic>
#include <map>
#include <mutex>
#include <string>
#include <thread>

// Release notes (Markdown) as plain text, at most `limit` bytes: the Store's
// and Software Update's.
std::string release_notes_text(const std::string &markdown, size_t limit);

class StoreWorker {
public:
    // `catalog_dir` holds ports.json and its icons; `state_dir` what the Store
    // keeps (what it installed, what is followed, the releases it last saw);
    // `apps` the installed games: title ID -> their folder (ux0:app/<id>).
    // `vita_dir` is the Vita's drives (vita/: ux0, ur0), where ports' data goes.
    StoreWorker(std::string catalog_dir, std::string state_dir, std::string install_dir, std::string vita_dir,
        std::map<std::string, std::string> apps);
    ~StoreWorker();

    // The player's SteamGridDB key, for the art of ports with no picture (before scan()).
    void set_griddb_key(const std::string &key);
    void scan();
    bool take(vfe::Store &out);
    void follow(const std::string &repo, bool follow);

    bool start_download(const std::string &repo, const std::string &asset);
    void cancel() { m_cancel = true; }
    bool download_finished(bool &ok);
    float progress(std::string &label);
    std::string message();
    std::string output();

private:
    void run_scan();
    void fetch_art(vfe::Store &store);
    std::string art_path(const std::string &repo) const;
    std::string icon_path(const std::string &repo) const;
    void run_download(const std::string &repo, const std::string &asset);
    void publish(const vfe::Store &store);

    std::string m_catalog_dir, m_state_dir, m_install_dir, m_vita_dir, m_griddb_key;
    std::map<std::string, std::string> m_apps;
    std::thread m_scan_thread, m_download_thread;
    std::atomic<bool> m_stop{ false }, m_cancel{ false }, m_scan_again{ false };
    bool m_scanning = false; // (m_mutex)
    std::map<std::string, bool> m_follow_changes; // since the scan began (m_mutex)
    std::mutex m_mutex;
    vfe::Store m_store; // the last scan
    int m_published = 0, m_taken = 0;
    std::atomic<bool> m_done{ true }, m_ok{ false };
    float m_progress = -1.f;
    std::string m_label, m_message, m_output;
};

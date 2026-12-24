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

// Vista's Software Update: whether GitHub has a newer Vista (aks796/Vista's
// newest release) and whether this Switch runs the newest Xenosphere build for
// its Atmosphère (aks796/xenosphere's tools/package3_ids.json, against the
// card's atmosphere/package3). Asked on a thread of its own at the home
// screen's start; offline nothing happens and nothing is shown.
//
// An update installs here only when its release carries vista.nro.sig: the
// NRO's size and SHA-256 signed with Vista's update key (Ed25519; the public
// half is in switch_update.cpp, switch32/sign_update.sh makes the file). The
// web requests check no certificates, so the signature is what says the file
// is Vista's own.

#include <atomic>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

namespace switch_update {

// This Vista as shown: "1.0 RC2", a beta of it "1.0 RC2 beta (r117)".
std::string current_name();
// A release's tag ("v1.0.0-rc3") as shown: "1.0 RC3".
std::string version_name(const std::string &tag);

struct Release {
    std::string tag; // "v1.0.0-rc3"
    std::string name; // "1.0 RC3"
    std::string notes; // its release notes, as plain text
    std::string page; // its page on GitHub
    std::string published; // "2026-12-09"
    std::string nro_url, sig_url;
    uint64_t size = 0; // vista.nro's
};

// Xenosphere on this Switch, for the Atmosphère it runs.
enum class Xenosphere { unknown, newest, older, missing };

struct Status {
    bool reached = false; // GitHub answered: this time, or not long before (kept on the card)
    int64_t checked = 0; // when it last answered (Unix time)
    bool newer = false; // a newer Vista than this one
    bool installable = false; // ... with its signature, so it installs here
    bool current = false; // the newest release is this very Vista (not a beta of it)
    Release release; // the newest release (when GitHub has answered)
    Xenosphere xenosphere = Xenosphere::unknown;
    std::string atmosphere; // "1.12.2"
    std::string xenosphere_key; // what is new about it, for "seen" (empty: nothing)
};

class Checker {
public:
    ~Checker();
    // On its own thread. GitHub is asked unless it answered within `fresh`
    // seconds (the saved answer counts then) or the console is offline.
    void start(const std::string &cache_dir, bool online, bool vita_layout, const std::string &atmosphere, int fresh);
    bool busy() const { return m_busy; }
    // The result, once per check.
    bool take(Status &out);

private:
    void run(std::string cache_dir, bool online, bool vita_layout, std::string atmosphere, int fresh);
    std::thread m_thread;
    std::atomic<bool> m_busy{ false };
    std::mutex m_mutex;
    bool m_ready = false;
    Status m_status;
};

// Puts a vista.nro that Updater has downloaded in place of this one. At the start of Vista, before its RomFS is mounted: the SD card
// does not rename a file that is open. True: done, and what runs is the old one.
bool put_downloaded_in_place();

// Downloads a release and checks it. It takes this Vista's place at the next start.
class Updater {
public:
    ~Updater();
    bool start(const Release &release);
    bool finished(bool &ok);
    float progress(std::string &label);
    std::string message();

private:
    bool run(Release release);
    void set(float progress, const std::string &label);
    std::thread m_thread;
    std::atomic<bool> m_done{ true }, m_ok{ false };
    std::mutex m_mutex;
    float m_progress = -1.f;
    std::string m_label, m_message;
};

} // namespace switch_update

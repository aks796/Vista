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

// The installer's screen, in the home screen's look: the installer works on a
// thread of its own and reports here; show_install draws what it reports.

#include "frontend.h"

#include <condition_variable>
#include <mutex>
#include <string>
#include <vector>

namespace vfe {

enum class Outcome { installed, skipped, failed, info };

class InstallReport {
public:
    // The installer's side (any thread).

    // Something new to install: what it is ("Game", "Update", "Firmware"...),
    // its name, a detail line (title ID or file name) and where its icon is
    // or will be (the first of them that loads is used).
    void begin(const std::string &kind, const std::string &title, const std::string &detail,
        const std::vector<std::string> &icons = {});
    // What is happening now. Its bar starts again from the next progress().
    void phase(const std::string &text);
    void progress(float fraction); // 0..1
    // How something ended, under the card.
    void result(Outcome outcome, const std::string &name, const std::string &text);
    // The installer is finished; the summary stays up until it is seen.
    void finish(const std::string &title, const std::string &text, bool success);
    // A question: true for yes. It waits for the screen's answer (no when the
    // screen has gone).
    bool ask(const std::string &prompt, const std::string &yes, const std::string &no);

    // The screen's side.
    struct Row {
        Outcome outcome = Outcome::info;
        std::string name, text;
    };
    struct State {
        int item = 0; // counts begin()
        std::string kind, title, detail, phase;
        std::vector<std::string> icons;
        float progress = -1.f; // below 0: none yet in this phase
        std::vector<Row> rows;
        bool asking = false;
        int question = 0; // counts questions
        std::string prompt, yes, no;
        bool finished = false, success = true;
        std::string finish_title, finish_text;
    };
    State snapshot();
    void answer(bool yes);
    // The screen is gone: questions are answered no from now on.
    void abandon();

private:
    std::mutex m_mutex;
    std::condition_variable m_answered;
    State m_state;
    bool m_has_answer = false, m_answer = false, m_abandoned = false;
};

// Draws the install screen until the report is finished and its summary has
// been seen, or the system asks the program to end. The GL context is current,
// as for run().
void show_install(Host &host, const Options &options, InstallReport &report);

} // namespace vfe

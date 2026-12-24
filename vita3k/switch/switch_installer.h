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

#include <string>
#include <vector>

struct EmuEnvState;

// What the installer shows as it works: the text console, a framebuffer, or the
// home screen's own install screen.
class SwitchInstallerUI {
public:
    virtual ~SwitchInstallerUI() = default;
    // Something new to install: what it is ("Game", "Update", "Firmware"...),
    // its name, a detail line (title ID or file name) and where its icon is or
    // will be once unpacked. Steps after it are its phases.
    virtual void item(const std::string &kind, const std::string &title, const std::string &detail,
        const std::vector<std::string> &icons) {
        step(kind + ": " + title);
    }
    // Begin work on a new file/step; `label` is the on-screen line.
    virtual void step(const std::string &label) = 0;
    // Throttled 0..100 progress for the current step.
    virtual void progress(int pct) = 0;
    // One-off informational/result line (also logged).
    virtual void note(const std::string &line) = 0;
    // Final screen, showing the run's outcome; returns when the user continues
    // or after a timeout.
    virtual void done(const std::string &summary) = 0;
    // Ask a yes/no question: A = yes, B = no, with the on-screen legend for each.
    // Returns true only on an explicit A; defaults to false (no) on timeout, so a
    // destructive action is never taken without a deliberate press.
    virtual bool confirm(const std::string &prompt, const char *yes_label, const char *no_label) = 0;
};

// The note for a Vitamin dump (a .vpk with Vitamin's sce_module/steroid.suprx
// plugin), which Vita3K refuses to install; the home screen's install screen
// gives it its own words.
inline constexpr const char *SWITCH_INSTALL_VITAMIN_NOTE = "FAILED: a Vitamin dump, which Vita3K cannot run";

// On-device installer for the Switch build. Scans "sdmc:/switch/vita3k/install/"
// and installs any firmware (.pup), licenses (work.bin / .rif), packages (.pkg)
// and homebrew archives (.vpk) it finds, then returns. Renders progress on the
// libnx text console (the caller must not hold the Vulkan window). This exists
// because the Switch build has no Qt/Compose GUI to drive install_pup/install_pkg.
void run_switch_installer(EmuEnvState &emuenv);

// The same, reporting to `ui`; it may run on a thread of its own (the caller
// keeps the screen and the applet's messages going).
void run_switch_installer(EmuEnvState &emuenv, SwitchInstallerUI &ui);

// Removes what installs and downloads that were cut off have left (closed from the HOME
// menu, a full card); a game they had set aside goes back when it is missing.
void switch_clean_up_installs(const EmuEnvState &emuenv);

// The folders an so_loader port's .vpk brings to ux0:data (its game data), for
// the Library to say so.
std::vector<std::string> switch_port_data_folders(const std::string &vpk_path);

// install/ and its helper folders (Games, Homebrew, Themes, System software),
// where things wait to be installed: the helpers only sort, and whatever is in
// one is installed as if it were in install/ itself. The existing ones, install/ first.
std::vector<std::string> switch_install_folders();
// Staging folders plus any user-added Library scan folders that are currently
// available (SD, plugged-in USB drives, mounted SMB shares).
std::vector<std::string> switch_scan_folders();
// 1: `folder` is install/ or one of its helper folders.
bool switch_is_install_folder(const std::string &folder);
// Makes install/ and the helper folders it does not have yet.
void make_switch_install_folders();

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

// HOME menu shortcuts: a Vita game on the Switch's HOME menu, starting
// straight into it (switch_forwarder.cpp).

#include <cstdint>
#include <string>
#include <vector>

// The shortcut's title id for a game (the same every time).
uint64_t switch_shortcut_tid(const std::string &title_id);
// Makes (or remakes) the game's shortcut: its name and its icon0.png. Needs
// the console's signature patches, as any installed homebrew title does.
bool switch_shortcut_create(const std::string &title_id, const std::string &name, const std::string &icon_path,
    std::string &error);
bool switch_shortcut_exists(const std::string &title_id);
// Made by RC13 or older (empty: Vista's own icon): it goes on starting that version's core until it is made again.
bool switch_shortcut_has_old_core(const std::string &title_id);
// Takes the game's shortcut off the HOME menu (nothing to do: true).
bool switch_shortcut_remove(const std::string &title_id);
// A shortcut deleted in System Settings (Data Management) leaves its files on the
// card: those of shortcuts the HOME menu no longer has go, so nothing makes them
// again. Returns how many went, or -1 if the HOME menu's list could not be read.
int switch_shortcut_forget_removed();
// Vista's own icon, from a 256x256 JPEG.
bool switch_vista_icon_create(const std::vector<uint8_t> &icon_jpeg, std::string &error);
bool switch_vista_icon_exists();

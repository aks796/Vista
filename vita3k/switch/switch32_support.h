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

// The 32-bit build's start-up support (switch32_support.c).

#include <switch.h>

#ifdef __cplusplus
extern "C" {
#endif

// What __appInit brought up (Result codes; 0 = success).
typedef struct {
    bool window_reserved;
    Result applet, hid, time, fs, sdmc;
} Switch32InitResults;

extern Switch32InitResults g_switch32_init;

// Appends one line to sd:/switch/vista/boot.log.
void switch32_boot_note(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// Whether logs are written: as config.yml has it, until it is set.
int switch32_logs_on(void);
void switch32_set_logs(int on);

// Arms (1, from the main thread) or disarms (0) the start-up watchdog: while
// armed, 5 s without a boot note writes where the main thread is to boot.log.
void switch32_boot_watch(int on);
// The watchdog over a game's teardown: on_stuck runs on its thread after 15 s without a
// step; NULL stops watching.
void switch32_teardown_watch(void (*on_stuck)(void));

// 1: the icon's NRO carries another build and the override was removed, so
// a restart runs the launcher. 0: nothing to do.
int switch32_update_from_nro(void);

// Vista started over a game from the Homebrew Menu (no icon of its own; see
// switch32/launcher/source/vista_takeover.h). At the start of main: 1 when the
// player started that game from the HOME menu instead, Vista has left it, and
// a restart starts the game; 0: run Vista.
int switch32_takeover_start(void);

// 1: this Vista runs over a game.
int switch32_takeover_active(void);

// Restarts this program into Vista again. Every restart of Vista's own goes
// through here: over a game, the next start would otherwise give the game back.
Result switch32_restart_program(void);

// A HOME menu shortcut's game (its title id), from the shortcut's .cfg. 0: this
// process is one; -1: it is not.
int switch32_shortcut_title(char *out, size_t cap);

// This core as the ExeFS override of forwarder title `tid` (from this icon's
// own override). 0: written.
int switch32_install_core_for(uint64_t tid);

// Opens the GPU's service (nvdrv) for the process, trying again for up to 5 s:
// right after the previous Vista process it may not open yet, and Mesa (OpenGL
// and NVK) gives up at once. The service stays open; Mesa's own opening then
// finds it open. 0: open.
int switch32_gpu_open(void);

// Vista's own updates (switch_update.cpp).
// Records argv[0] from main() so switch32_vista_nro() knows which NRO launched us.
void switch32_set_nro_path(const char *path);
// The NRO this Vista came from: argv[0], else its icon's, else where it usually is.
// 0: found; -1: none there (out has the usual place).
int switch32_vista_nro(char *out, size_t cap);
// This core's build id ("3e5cb129": the NSO's module id, as boot.log says it). 0: known.
int switch32_core_build(char *out, size_t cap);
// What the NRO at `nro` carries, installed over this Vista as its launcher would:
// its assets over sdmc:/switch/vista/assets (the stamp last), then its core as
// this program's ExeFS override. progress(user, done, total) after each file.
// 0: done, a restart runs it. -1: `why` says what failed; the next start from
// the Homebrew Menu or the icon finishes it from the NRO.
int switch32_install_from_nro(const char *nro, void (*progress)(void *user, int done, int total), void *user, char *why, size_t why_cap);

#ifdef __cplusplus
}
#endif

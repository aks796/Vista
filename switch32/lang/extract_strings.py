#!/usr/bin/env python3
"""The home screen's words, for translation: every string literal in its sources
that is shown on the screen (literals split over lines joined), without setting
keys, paths, file names, log lines or other text that is never drawn.

Writes switch32/lang/strings.json: {"english": "file:line, ..."}, the list the
translations in data/home/lang/<code>.json are made from (fe_lang.h)."""

import json
import os
import re
import sys

ROOT = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..")
SOURCES = ["vita3k/switch/frontend/frontend.cpp", "vita3k/switch/frontend/fe_shop.inc", "vita3k/switch/frontend/fe_explorer.inc", "vita3k/switch/frontend/fe_settings.cpp",
           "vita3k/switch/frontend/fe_look.cpp", "vita3k/switch/frontend/fe_install.cpp", "vita3k/switch/frontend/fe_update.inc", "vita3k/switch/frontend/fe_home.inc", "vita3k/switch/main_switch.cpp",
           "vita3k/switch/switch_store.cpp", "vita3k/switch/switch_themes.cpp", "vita3k/overlay/src/pause_overlay.cpp"]
# Lines whose literals are never drawn.
SKIP_LINE = re.compile(r"LOG_|m_host\.log|snprintf|fopen|fprintf|printf\(|get_proc|glGet|#include|std::getenv|preference\(\"|"
                       r"set_preference|setting\.key ==|key == \"|magic == |\.attribute\(|\.child\(|text\(node|node\[|throw |assert")
# Patterns made of parts only, which the filter below would drop.
ALWAYS = {"{0} {1}, {2}", "12-hour", "24-hour",
          # the quick menu's hints ("A: open    B: back"), one action each
          "change", "back", "toggle", "save", "open"}
# Files read only for their messages to the player (the rest is the site's page markup and such).
ONLY_LINES = {"vita3k/switch/switch_themes.cpp": re.compile(r"m_message = \"")}
KEYLIKE = re.compile(r"^[a-z0-9_.:/+-]*$")


def literals(path):
    text = open(os.path.join(ROOT, path), encoding="utf-8").read()
    lines = text.split("\n")
    out = []
    # Adjacent literals ("a" "b", over lines) are one string.
    token = re.compile(r'"((?:[^"\\\n]|\\.)*)"')
    i = 0
    while i < len(lines):
        line = lines[i]
        stripped = line.strip()
        if stripped.startswith("//") or SKIP_LINE.search(line) or (path in ONLY_LINES and not ONLY_LINES[path].search(line)):
            i += 1
            continue
        pos = 0
        while True:
            m = token.search(line, pos)
            if not m:
                break
            # A character literal's quote ('"') is not a string.
            if m.start() > 0 and line[m.start() - 1] == "'":
                pos = m.end()
                continue
            parts = [m.group(1)]
            end = m.end()
            j = i
            rest = line[end:]
            # Joined literals: only whitespace between them, on this line or the next.
            while True:
                mm = re.match(r'\s*"((?:[^"\\\n]|\\.)*)"', rest)
                if mm:
                    parts.append(mm.group(1))
                    end += mm.end()
                    rest = rest[mm.end():]
                    continue
                if rest.strip() == "" and j + 1 < len(lines):
                    nxt = lines[j + 1]
                    mm = re.match(r'\s*"((?:[^"\\\n]|\\.)*)"', nxt)
                    if mm:
                        parts.append(mm.group(1))
                        j += 1
                        line = nxt
                        rest = nxt[mm.end():]
                        end = mm.end()
                        continue
                break
            out.append(("".join(parts), path, i + 1))
            pos = end if j == i else len(line)
            if j != i:
                i = j
                break
        i += 1
    return out


def decode(s):
    # C++ escapes as JSON keys hold them: \uXXXX, \n, \", \\.
    s = re.sub(r"\\u([0-9a-fA-F]{4})", lambda m: chr(int(m.group(1), 16)), s)
    return s.replace('\\"', '"').replace("\\n", "\n").replace("\\t", "\t").replace("\\\\", "\\")


# Text that is never drawn (logs, headers, fragments of sentences made in parts) and
# names that stay as they are (each language's own name, file names).
NOT_SHOWN = {
    "^http", "Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28", "a non-std exception", "no active exception", "quick menu thread",
    "quick menu entry list and pause_overlay label count disagree", "session torn down", "shutting down SDL", "stopping overlay reporting",
    "stopping the app session", "stopping the session", "stopping vibration", "releasing the emulator state",
    "releasing the guest memory reservation", "releasing the JIT code pool", "restoring the hbloader heap", "main thread",
    "a key", "no file", "no key in it", " (tico's vault is encrypted: its keys cannot be read)", "could not be written",
    "were written but do not read back", "written and read back", "a LiveArea", "the games", "the Library", "tabs moving to the games",
    "tabs moving to the Library", "Store opening or closing", "Store, ", "Store, a port's page", "Store, a port's version history", "Store, a theme's page",
    "Store, turning to ", "deleting the file", "deleting the game", "deleting the theme", ", but it could not be marked: ", "; marked .installed", ", but the file could not be written", "the rear touchpad at", "the screen at",
    "damaged: a freeze or a power cut while the card is being written can do that.\nCheck the card on a computer (Windows: chkdsk with /f, Mac: Disk Utility >\nFirst Aid), then start Vista again.\n\n", "deleting the saved data of", "downloading the shader compiler",
    "downloading the system software", "finding icons for", "making a HOME menu shortcut for", "setting the icon of",
    "PSP2UPDAT_font.PUP", "PSP2UPDAT_preinst.PUP", "PSVUPDAT.PUP", "Zink", "  ·  SteamGridDB", "Downloading ", " and ", " packages",
    "Dansk", "Deutsch", "English (US)", "Español", "Français", "Italiano", "Nederlands", "Norsk", "Polski", "Português",
    "Português (Brasil)", "Suomi", "Svenska", "Türkçe", "Русский", "日本語", "한국어", "繁體中文", "简体中文", "English (UK)",
    # log lines and fragments of messages the host makes in parts
    "choosing the return path", "ended with an error (see ", "ERROR:", "exit %d", "forwarders/%016llx.cfg", "home: %d games",
    "home: installing", "home: installing on the install screen", "home: starting %s in a fresh start", "menu: %d games",
    "menu: install done, %d games", "menu: installing", "menu returned '%s'", "HOME menu shortcut for %s", "its own, config/config_",
    "the global ones", "sdmc:/Nintendo/Album", "session %s", "sockets 0x%X", "starting the session", "tico's accounts.ini {}{}",
    "update check done", "vista.log)", ".VPK", "OpenGL", "Vulkan", "Vulkan (NVK)", "Deko3D", "60 Hz", "120 Hz", "SKIPPED:", " closed because of an error. The details are in ",
    " installed", "Version ", "The installer stopped. The details are in ", "The reasons are above. The details are in ",
    "game ended (exit code %d): restarting into the menu", "game: graphics up", "game: load_and_run returned false", "game: renderer up",
    "game: runtime up (guest memory ready), loading", "game: starting %s", "game: Vulkan failed (%s), using OpenGL",
    "game: listing Vulkan devices", "game: Vulkan devices listed", "game: PowerVR driver port, Vulkan renderer",
    " green pixels of ", "); its tile shows the icon", "github.com/aks796/Vista", "github.com/aks796/Vista/issues",
    "discord.gg/aZfS5TEeTh", "ko-fi.com/aks796", ", and the system software or shader compiler", "Wrapper/SteamGridDBKey",
    ", the shader compiler", ", the system software", "?left=", "?ams=", "?line=", "a single left Joy-Con", "a single right Joy-Con",
    "the console (handheld)", "the Pro Controller", "the left Joy-Con of a pair", "the right Joy-Con of a pair", "reads it",
    "does not read it (now)", "home: restarting into the new Vista", "letting the screen dim again", "{}.{}.{}|AMS {}", "Vista ",
    "A PC may still show it as a folder. To fix it, with the SD card in a PC:\n 1. Copy that folder to the PC: saves and settings are in it.\n 2. Delete it from the card.\n 3. Check the card (Windows: chkdsk with /f, Mac: Disk Utility > First Aid).\n 4. Copy the folder back to the same place.\nThen start Vista again.\n\n",
    "Setup made in %d ms: language %d, wallpapers %d, Vista's icon and the system %d, Vita3K-nx %d, icons %d", "  \u2014 aks796",
    " \u00b7 No work.bin", "$recycle.bin", "system volume information", "No work.bin",
    "SD Card \u203a switch \u203a vista \u203a install",
    "LoadExec: %s starts %.100s in a fresh start", "LoadExec: %s's next program",
    "Lossless.dll", "LSFG + MAKO", "MAKO SMAA", "Welcome Park", "{} FPS", "60 FPS", "90 FPS", "120 FPS", "a game's Patches",
    "pd0/app/NPXS10007/sce_sys/param.sfo", "ux0/license/NPXS10007", "sdmc:/Nintendo/",
}


def shown(s):
    if s in ALWAYS:
        return True
    if s in NOT_SHOWN or s.startswith(("shortcut %s", "terminate:", "teardown: ", "watchdog: ", "Home screen: %", "Store: %")):
        return False
    if not re.search(r"[A-Za-z]{2}", s) or re.fullmatch(r"(\\x[0-9a-fA-F]{2})+", s):
        return False  # no words, or bytes written as \x escapes (a BOM, a minus sign)
    if KEYLIKE.match(s):  # keys, values, paths: lowercase without spaces
        return False
    if re.fullmatch(r"[A-Z0-9_]+", s) and len(s) > 1 and not re.fullmatch(r"(NEWEST|FEATURED|UPDATE|INSTALLED|VISTA|STORAGE)", s):
        return False  # constants, title IDs
    if re.fullmatch(r"#?[0-9a-fA-F]{6}", s) or s.startswith("%") or "{:" in s:
        return False
    if re.search(r"https?://|\.(cpp|h|so|suprx|vpk|pkg|nro)$", s):
        return False
    return True


def main():
    found = {}
    for path in SOURCES:
        for raw, src, line in literals(path):
            s = decode(raw)
            if shown(s):
                found.setdefault(s, []).append(f"{os.path.basename(src)}:{line}")
    out = {k: ", ".join(v[:4]) for k, v in sorted(found.items(), key=lambda kv: kv[0].lower())}
    dest = sys.argv[1] if len(sys.argv) > 1 else os.path.join(os.path.dirname(os.path.abspath(__file__)), "strings.json")
    with open(dest, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=1, ensure_ascii=False)
    print(f"{len(out)} strings -> {dest}")


if __name__ == "__main__":
    main()

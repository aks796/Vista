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

// The Store's Themes: custom Vita themes from PSVita Custom Themes
// (https://psvt.ovh, Red Squirrel's free theme repository). The site has no
// API, so its list pages are read as a browser reads them, one page at a time
// as the player goes down the list, and each theme's picture is kept on the
// card. A download is the site's own download of the theme's .zip, put in the
// install folder's Themes for the installer. Official PlayStation themes the
// site also lists are left out. The site has no adult flag, so only themes
// someone has looked at and found fit for the Store are shown:
// data/store/themes.txt lists them (made by
// switch32/store/make_themes.py); any other theme, a newly uploaded one too,
// stays out until it is looked at.

#include "frontend/frontend.h"

#include <atomic>
#include <condition_variable>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

namespace switch_themes {

// One list page of the site: its themes that are in `shown` (by their number on the
// site, theme.php?id=; nothing official or tagged suggestive either way) and how
// many pages the list has (0 when the page shows none).
void parse_list_page(const std::string &html, const std::set<uint64_t> &shown, std::vector<vfe::StoreTheme> &themes, int &pages);
// The numbers in a list like data/store/themes.txt (one a line, # for notes).
std::set<uint64_t> read_theme_numbers(const std::string &path);
// The list's page `page` (from 1) in an order (THEME_SORT_KEYS) with a search.
std::string list_url(int sort, const std::string &search, int page);
// A theme's picture (made a JPEG by the image service the site itself uses),
// and the site's own PNG when that service cannot be reached.
std::string preview_url(const std::string &id);
std::string preview_fallback_url(const std::string &id);
std::string download_url(const std::string &id);
// A theme's title as installed: its theme.xml's (in the .zip), else empty.
std::string zip_theme_title(const std::string &zip_path);

// A custom theme's .zip as the installer reads it (its shallowest theme.xml;
// nothing with an app's param.sfo): its name, the folder it installs to
// (ux0/theme/<id>, the ID picked as Vita3K picks it) and its theme.xml. With
// `icon_out`, its picture for the Library is written there: the theme's own
// (its package image), else its home screen's preview, else its first page.
struct ZipTheme {
    std::string title, id, xml;
    bool icon = false;
};
bool read_zip_theme(const std::string &zip_path, ZipTheme &theme, const std::string &icon_out = {});

} // namespace switch_themes

class ThemeWorker {
public:
    // `shown_list` is data/store/themes.txt; `cache_dir` keeps the pictures and
    // what each download turned out to be; downloads go to `install_dir`.
    ThemeWorker(const std::string &shown_list, std::string cache_dir, std::string install_dir);
    ~ThemeWorker();

    // The titles of the Vita themes installed now (theme.xml's), to mark the list.
    void set_installed(const std::vector<std::string> &titles);
    // What a downloaded theme's theme.xml calls it (empty: not downloaded here).
    std::string known_title(const std::string &id);

    void find(int sort, const std::string &search);
    void more();
    bool take(vfe::ThemeList &out);

    bool start_download(const std::string &theme_line);
    void cancel() { m_cancel = true; }
    bool download_finished(bool &ok);
    float progress(std::string &label);
    std::string message();
    std::string output();

private:
    void run_list();
    void run_download(const vfe::StoreTheme &theme);
    void mark_installed(vfe::ThemeList &list);
    bool get(const std::string &url, std::vector<uint8_t> &body, std::string &error, size_t max_bytes);

    std::string m_cache_dir, m_install_dir;
    std::thread m_list_thread, m_download_thread;
    std::atomic<bool> m_stop{ false }, m_cancel{ false };
    std::mutex m_mutex;
    std::condition_variable m_wake;
    // The list as asked for (m_generation counts new lists) and as read so far.
    int m_generation = 0, m_want_pages = 0;
    vfe::ThemeList m_list;
    bool m_changed = false;
    std::set<std::string> m_installed; // lowercased titles
    std::map<std::string, std::string> m_known; // a downloaded theme's ID -> its theme.xml title
    std::set<std::string> m_no_picture; // themes whose picture could not be had (not asked again)
    std::set<uint64_t> m_shown; // the themes that may be shown (data/store/themes.txt)
    int m_read_on = 0; // pages read on in a row because most of a page was not shown
    // The download.
    std::atomic<bool> m_done{ true }, m_ok{ false };
    float m_progress = -1.f;
    std::string m_label, m_message, m_output;
};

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

#include "switch_themes.h"
#include "switch_download.h"

#include <util/log.h>
#include <util/vita_theme_utils.h>

#include <miniz.h>
#include <pugixml.hpp>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>

namespace fs = std::filesystem;

namespace switch_themes {

namespace {

constexpr const char *SITE = "https://psvt.ovh/";

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

std::string trim(const std::string &text) {
    size_t a = 0, b = text.size();
    while (a < b && std::isspace(static_cast<unsigned char>(text[a])))
        a++;
    while (b > a && std::isspace(static_cast<unsigned char>(text[b - 1])))
        b--;
    return text.substr(a, b - a);
}

void append_utf8(std::string &out, unsigned long code) {
    if (code < 0x80) {
        out += static_cast<char>(code);
    } else if (code < 0x800) {
        out += static_cast<char>(0xC0 | (code >> 6));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x10000) {
        out += static_cast<char>(0xE0 | (code >> 12));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    } else if (code < 0x110000) {
        out += static_cast<char>(0xF0 | (code >> 18));
        out += static_cast<char>(0x80 | ((code >> 12) & 0x3F));
        out += static_cast<char>(0x80 | ((code >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (code & 0x3F));
    }
}

// The page's text as it reads: its entities (&amp;, &#039;, &#x2019;) undone.
std::string unescape(const std::string &html) {
    std::string out;
    out.reserve(html.size());
    for (size_t i = 0; i < html.size(); i++) {
        if (html[i] != '&') {
            out += html[i];
            continue;
        }
        const size_t end = html.find(';', i);
        if (end == std::string::npos || end - i > 10) {
            out += '&';
            continue;
        }
        const std::string name = html.substr(i + 1, end - i - 1);
        if (name == "amp")
            out += '&';
        else if (name == "lt")
            out += '<';
        else if (name == "gt")
            out += '>';
        else if (name == "quot")
            out += '"';
        else if (name == "apos")
            out += '\'';
        else if (name == "nbsp")
            out += ' ';
        else if (!name.empty() && name[0] == '#') {
            const bool hex = name.size() > 1 && (name[1] == 'x' || name[1] == 'X');
            append_utf8(out, std::strtoul(name.c_str() + (hex ? 2 : 1), nullptr, hex ? 16 : 10));
        } else {
            out += html.substr(i, end - i + 1);
        }
        i = end;
    }
    return out;
}

// The text between `open` (after `from`) and `close`, within [from, limit).
std::string between(const std::string &html, const std::string &open, const std::string &close, size_t from, size_t limit) {
    const size_t a = html.find(open, from);
    if (a == std::string::npos || a >= limit)
        return {};
    const size_t start = a + open.size();
    const size_t b = html.find(close, start);
    if (b == std::string::npos || b > limit)
        return {};
    return html.substr(start, b - start);
}

std::string url_encoded(const std::string &text) {
    static const char *const HEX = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : text) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else if (c == ' ') {
            out += '+';
        } else {
            out += '%';
            out += HEX[c >> 4];
            out += HEX[c & 15];
        }
    }
    return out;
}

bool is_sha1(const std::string &text) {
    return text.size() == 40 && std::all_of(text.begin(), text.end(), [](unsigned char c) { return std::isdigit(c) || (c >= 'a' && c <= 'f'); });
}

// An official PlayStation theme the site also lists (tagged "official"): left out.
bool official(const vfe::StoreTheme &theme) {
    const std::string tags = lower(theme.tags);
    for (size_t at = 0; at <= tags.size();) {
        const size_t comma = tags.find(',', at);
        if (trim(tags.substr(at, comma == std::string::npos ? std::string::npos : comma - at)) == "official")
            return true;
        if (comma == std::string::npos)
            break;
        at = comma + 1;
    }
    const std::string title = lower(theme.title);
    return title.find("(official)") != std::string::npos || title.find("official theme") != std::string::npos;
}

// A theme made to be suggestive, as its tags or name say: left out too (the
// site marks none as adult, so this goes by the words its uploaders use).
bool mature(const vfe::StoreTheme &theme) {
    // Whole tags.
    static const char *const TAGS[] = { "nsfw", "hentai", "ecchi", "nude", "nudity", "naked", "18+", "r18", "r-18", "adult", "adults only", "lewd",
        "sexy", "sex", "porn", "xxx", "hot", "hot girl", "hot girls", "erotic", "erotica", "oppai", "boobs", "breasts", "butt", "ass", "thicc",
        "lingerie", "underwear", "panties", "bikini", "swimsuit", "swimwear", "fanservice", "fan service", "waifu", "waifus", "seductive",
        "succubus", "bunny girl", "bunnygirl", "milf", "yuri", "ahegao", "gravure", "pin-up", "pinup", "big boobs", "busty", "babe", "babes" };
    // Words anywhere in its name or its tags.
    static const char *const WORDS[] = { "sexy", "nsfw", "hentai", "ecchi", "18+", "nude", "naked", "lewd", "porn", "xxx", "lingerie", "boob",
        "bikini", "swimsuit", "waifu", "oppai", "erotic", "thicc", "busty", "succubus", "ahegao", "panties", "fanservice",
        // Series made around it.
        "dead or alive", "doa ", "doa:", "senran kagura", "taimanin", "criminal girls", "brown dust", "gal*gun", "gal gun", "valkyrie drive",
        "monster monpiece", "omega labyrinth", "nekopara", "kandagawa", "akiba's trip", "queen's blade", "ikki tousen", "highschool dxd",
        "high school dxd", "prison school", "kill la kill", "goddess of victory", "nikke", "honey select", "koikatsu" };
    const std::string tags = lower(theme.tags), title = lower(theme.title);
    for (size_t at = 0; at <= tags.size();) {
        const size_t comma = tags.find(',', at);
        const std::string tag = trim(tags.substr(at, comma == std::string::npos ? std::string::npos : comma - at));
        for (const char *word : TAGS)
            if (tag == word)
                return true;
        if (comma == std::string::npos)
            break;
        at = comma + 1;
    }
    const std::string text = title + " | " + tags;
    for (const char *word : WORDS)
        if (text.find(word) != std::string::npos)
            return true;
    return false;
}

} // namespace

void parse_list_page(const std::string &html, const std::set<uint64_t> &shown, std::vector<vfe::StoreTheme> &themes, int &pages) {
    pages = 0;
    // "... of 188</span>": the list's pages (in its page picker).
    const std::string of = "<span class=\"small ms-1 text-nowrap\">of ";
    if (const size_t at = html.find(of); at != std::string::npos)
        pages = std::atoi(html.c_str() + at + of.size());
    // Each theme is a link to its page holding its picture, name, tags and downloads.
    const std::string link = "<a href=\"theme.php?id=";
    for (size_t at = html.find(link); at != std::string::npos;) {
        const size_t next = html.find(link, at + link.size());
        const size_t end = std::min(html.find("</a>", at), next);
        // Its number on the site (theme.php?id=): only themes looked at are shown.
        const uint64_t number = std::strtoull(html.c_str() + at + link.size(), nullptr, 10);
        if (!shown.contains(number)) {
            at = next;
            continue;
        }
        vfe::StoreTheme theme;
        // The picture's name is the version's ID, the same as its download's.
        const std::string picture = between(html, "psvt.ovh/themes/", ".png", at, end);
        theme.id = is_sha1(picture) ? picture : std::string();
        theme.title = trim(unescape(between(html, "fw-bold\">", "</h5>", at, end)));
        theme.tags = trim(unescape(between(html, "text-muted small\">", "</p>", at, end)));
        std::string count = between(html, "fs-6\">", "<", at, end);
        count.erase(std::remove_if(count.begin(), count.end(), [](unsigned char c) { return !std::isdigit(c); }), count.end());
        theme.downloads = count.empty() ? 0 : std::strtoull(count.c_str(), nullptr, 10);
        if (!theme.id.empty() && !theme.title.empty() && !official(theme) && !mature(theme))
            themes.push_back(std::move(theme));
        at = next;
    }
    if (pages == 0 && !themes.empty())
        pages = 1;
}

std::set<uint64_t> read_theme_numbers(const std::string &path) {
    std::set<uint64_t> numbers;
    std::ifstream in(path);
    for (std::string line; std::getline(in, line);) {
        line = line.substr(0, line.find('#'));
        const size_t digit = line.find_first_of("0123456789");
        if (digit != std::string::npos)
            numbers.insert(std::strtoull(line.c_str() + digit, nullptr, 10));
    }
    return numbers;
}

std::string list_url(int sort, const std::string &search, int page) {
    const char *order = vfe::THEME_SORT_KEYS[std::clamp(sort, 0, vfe::THEME_SORTS - 1)];
    std::string url = std::string(SITE) + "index.php?m=list&p=" + std::to_string(page) + "&o=" + order;
    if (!search.empty())
        url += "&s=" + url_encoded(search);
    return url;
}

std::string preview_url(const std::string &id) {
    return "https://wsrv.nl/?url=psvt.ovh/themes/" + id + ".png&w=480&output=jpg&q=85";
}

std::string preview_fallback_url(const std::string &id) {
    return std::string(SITE) + "themes/" + id + ".png";
}

std::string download_url(const std::string &id) {
    return std::string(SITE) + "download.php?id=" + id;
}

std::string zip_theme_title(const std::string &zip_path) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0))
        return {};
    std::string title;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count && title.empty(); i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || mz_zip_reader_is_file_a_directory(&zip, i))
            continue;
        const std::string name = stat.m_filename;
        if (name != "theme.xml" && !(name.size() > 10 && name.compare(name.size() - 10, 10, "/theme.xml") == 0))
            continue;
        size_t size = 0;
        void *data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        if (!data)
            continue;
        pugi::xml_document doc;
        if (doc.load_buffer(data, size))
            title = trim(doc.child("theme").child("InfomationProperty").child("m_title").child("m_default").text().as_string());
        if (title.empty() && doc.child("theme"))
            title = "?"; // a theme, its name unknown
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    return title;
}

bool read_zip_theme(const std::string &zip_path, ZipTheme &theme, const std::string &icon_out) {
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_file(&zip, zip_path.c_str(), 0))
        return false;
    const auto lower = [](std::string text) {
        std::replace(text.begin(), text.end(), '\\', '/');
        std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return text;
    };
    std::vector<std::pair<std::string, mz_uint>> files; // lowercased name, index
    int xml_index = -1;
    std::string prefix;
    bool app = false;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || mz_zip_reader_is_file_a_directory(&zip, i))
            continue;
        const std::string name = stat.m_filename;
        files.emplace_back(lower(name), i);
        if (name.ends_with("sce_sys/param.sfo"))
            app = true;
        if ((name == "theme.xml" || name.ends_with("/theme.xml")) && (xml_index < 0 || name.size() < prefix.size() + 9)) {
            xml_index = static_cast<int>(i);
            prefix = name.substr(0, name.size() - 9);
        }
    }
    bool ok = false;
    size_t size = 0;
    void *data = !app && xml_index >= 0 ? mz_zip_reader_extract_to_heap(&zip, xml_index, &size, 0) : nullptr;
    if (data) {
        ok = true;
        theme.xml.assign(static_cast<const char *>(data), size);
        mz_free(data);
        pugi::xml_document doc;
        std::string content_id;
        if (doc.load_buffer(theme.xml.data(), theme.xml.size())) {
            const pugi::xml_node info = doc.child("theme").child("InfomationProperty");
            content_id = info.child("m_contentId").text().as_string();
            theme.title = trim(info.child("m_title").child("m_default").text().as_string());
        }
        // The folder it installs to, as Vita3K names it (interface.cpp's set_theme_name):
        // its content ID, else the folder it is in here, else its title, else a hash.
        std::string folder = prefix;
        while (!folder.empty() && folder.back() == '/')
            folder.pop_back();
        folder = folder.substr(folder.find_last_of('/') == std::string::npos ? 0 : folder.find_last_of('/') + 1);
        theme.id = vita_theme_utils::resolve_theme_id(content_id, folder, theme.title,
            reinterpret_cast<const std::uint8_t *>(theme.xml.data()), theme.xml.size());

        // Its picture: the first of these the .zip has (the names as theme.xml gives them,
        // without minding case, as a Vita does not).
        std::vector<std::string> pictures;
        const pugi::xml_node info = doc.child("theme").child("InfomationProperty");
        pictures.push_back(info.child("m_packageImageFilePath").text().as_string());
        pictures.push_back(info.child("m_homePreviewFilePath").text().as_string());
        for (const pugi::xml_node page : doc.child("theme").child("HomeProperty").child("m_bgParam").children())
            if (const std::string path = page.child("m_imageFilePath").text().as_string(); !path.empty()) {
                pictures.push_back(path);
                break;
            }
        for (std::string picture : pictures) {
            if (icon_out.empty() || theme.icon)
                break;
            picture = lower(trim(picture));
            while (!picture.empty() && picture.front() == '/')
                picture.erase(0, 1);
            if (picture.empty() || picture.find("..") != std::string::npos)
                continue;
            const std::string wanted = lower(prefix) + picture;
            const auto found = std::find_if(files.begin(), files.end(), [&](const auto &file) { return file.first == wanted; });
            if (found == files.end())
                continue;
            size_t picture_size = 0;
            void *bytes = mz_zip_reader_extract_to_heap(&zip, found->second, &picture_size, 0);
            if (bytes && picture_size > 0 && picture_size < 8 * 1024 * 1024) {
                std::error_code error;
                std::filesystem::create_directories(std::filesystem::path(icon_out).parent_path(), error);
                if (FILE *out = std::fopen(icon_out.c_str(), "wb")) {
                    theme.icon = std::fwrite(bytes, 1, picture_size, out) == picture_size;
                    std::fclose(out);
                }
            }
            if (bytes)
                mz_free(bytes);
        }
    }
    mz_zip_reader_end(&zip);
    return ok;
}

} // namespace switch_themes

namespace {

std::string lowered(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())))
        text.pop_back();
    while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())))
        text.erase(text.begin());
    return text;
}

// A theme's title as a file name in the install folder.
std::string file_name(const std::string &title) {
    std::string out;
    for (unsigned char c : title)
        out += (std::isalnum(c) || c == ' ' || c == '-' || c == '_' || c == '.' || c >= 0x80) ? static_cast<char>(c) : '_';
    while (!out.empty() && (out.back() == ' ' || out.back() == '.'))
        out.pop_back();
    if (out.size() > 80)
        out.resize(80);
    return out.empty() ? std::string("theme") : out;
}

} // namespace

ThemeWorker::ThemeWorker(const std::string &shown_list, std::string cache_dir, std::string install_dir)
    : m_cache_dir(std::move(cache_dir))
    , m_install_dir(std::move(install_dir))
    , m_shown(switch_themes::read_theme_numbers(shown_list)) {
    if (m_shown.empty())
        LOG_ERROR("Themes: {} could not be read: no theme will be shown", shown_list);
    std::ifstream known(m_cache_dir + "known.txt");
    for (std::string line; std::getline(known, line);) {
        const size_t tab = line.find('\t');
        if (tab != std::string::npos)
            m_known[line.substr(0, tab)] = line.substr(tab + 1);
    }
    m_list_thread = std::thread([this] { run_list(); });
}

ThemeWorker::~ThemeWorker() {
    m_stop = true;
    m_wake.notify_all();
    if (m_list_thread.joinable())
        m_list_thread.join();
    if (m_download_thread.joinable())
        m_download_thread.join();
}

void ThemeWorker::set_installed(const std::vector<std::string> &titles) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_installed.clear();
    for (const std::string &title : titles)
        m_installed.insert(lowered(title));
    mark_installed(m_list);
    m_changed = true;
}

std::string ThemeWorker::known_title(const std::string &id) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    const auto it = m_known.find(id);
    return it == m_known.end() ? std::string() : it->second;
}

// By its name on the site, or by what its download turned out to be called.
void ThemeWorker::mark_installed(vfe::ThemeList &list) {
    for (vfe::StoreTheme &theme : list.themes) {
        const auto known = m_known.find(theme.id);
        theme.installed = m_installed.contains(lowered(theme.title)) || (known != m_known.end() && m_installed.contains(lowered(known->second)));
    }
}

void ThemeWorker::find(int sort, const std::string &search) {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_generation++;
        m_want_pages = 1;
        m_read_on = 0;
        m_list = {};
        m_list.sort = sort;
        m_list.search = search;
        m_list.busy = true;
    }
    LOG_INFO("Themes: the list by {}{}", vfe::THEME_SORT_KEYS[std::clamp(sort, 0, vfe::THEME_SORTS - 1)],
        search.empty() ? std::string() : ", searched for \"" + search + "\"");
    m_wake.notify_all();
}

void ThemeWorker::more() {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        if (m_list.pages > 0 && m_list.pages_read >= m_list.pages)
            return;
        m_want_pages = std::max(m_want_pages, m_list.pages_read + 1);
        m_list.busy = true;
        m_list.failed = false;
    }
    m_wake.notify_all();
}

bool ThemeWorker::take(vfe::ThemeList &out) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_changed)
        return false;
    m_changed = false;
    out = m_list;
    return true;
}

bool ThemeWorker::get(const std::string &url, std::vector<uint8_t> &body, std::string &error, size_t max_bytes) {
    return switch_download::https_get(url, body, [this](uint64_t, uint64_t) { return !m_stop.load(); }, error, max_bytes);
}

// Pages as they are wanted, then the pictures of what they listed; a new list
// (m_generation) drops what is under way.
void ThemeWorker::run_list() {
    std::error_code ec;
    fs::create_directories(m_cache_dir, ec);
    for (;;) {
        int generation = 0, page = 0, sort = 0;
        std::string search;
        {
            std::unique_lock<std::mutex> lock(m_mutex);
            m_wake.wait(lock, [this] { return m_stop || m_want_pages > m_list.pages_read; });
            if (m_stop)
                return;
            generation = m_generation;
            page = m_list.pages_read + 1;
            sort = m_list.sort;
            search = m_list.search;
        }
        const std::string url = switch_themes::list_url(sort, search, page);
        std::vector<uint8_t> body;
        std::string error;
        const bool ok = get(url, body, error, 4u * 1024 * 1024);
        std::vector<vfe::StoreTheme> found;
        int pages = 0;
        if (ok)
            switch_themes::parse_list_page(std::string(body.begin(), body.end()), m_shown, found, pages);
        size_t added = 0;
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (generation != m_generation)
                continue; // a new list was asked for meanwhile
            if (!ok) {
                LOG_WARN("Themes: page {} could not be read: {}", page, error);
                m_list.failed = true;
                m_list.busy = false;
                m_want_pages = m_list.pages_read; // until asked again
                m_changed = true;
                continue;
            }
            m_list.pages_read = page;
            m_list.pages = pages > 0 ? pages : page; // a page with none is the end
            for (vfe::StoreTheme &theme : found)
                if (std::none_of(m_list.themes.begin(), m_list.themes.end(), [&](const vfe::StoreTheme &t) { return t.id == theme.id; })) {
                    // A picture already on the card shows at once.
                    const std::string kept = m_cache_dir + theme.id + ".jpg";
                    if (fs::is_regular_file(kept, ec))
                        theme.preview = kept;
                    m_list.themes.push_back(std::move(theme));
                    added++;
                }
            mark_installed(m_list);
            // A page whose themes were mostly not shown (new ones not looked at yet, at
            // the top of Newest): the next is read too, so that the list still grows.
            if (added < 12 && page < m_list.pages && m_read_on < 8) {
                m_read_on++;
                m_want_pages = std::max(m_want_pages, page + 1);
            } else
                m_read_on = 0;
            m_list.busy = m_want_pages > m_list.pages_read && m_list.pages_read < m_list.pages;
            m_list.failed = false;
            m_changed = true;
        }
        LOG_INFO("Themes: page {} of {}: {} themes", page, pages, added);
        // The cards' pictures, in order, each shown as it comes (those a later page
        // interrupted too).
        for (size_t i = 0;; i++) {
            std::string id;
            {
                const std::lock_guard<std::mutex> lock(m_mutex);
                if (m_stop || generation != m_generation || i >= m_list.themes.size() || m_want_pages > m_list.pages_read)
                    break; // gone, done, or the next page is wanted first (its pictures come after)
                if (!m_list.themes[i].preview.empty() || m_no_picture.contains(m_list.themes[i].id))
                    continue;
                id = m_list.themes[i].id;
            }
            const std::string file = m_cache_dir + id + ".jpg";
            std::vector<uint8_t> picture;
            std::string why;
            bool got = get(switch_themes::preview_url(id), picture, why, 2u * 1024 * 1024) && picture.size() > 3 && picture[0] == 0xFF && picture[1] == 0xD8;
            if (!got) {
                picture.clear();
                got = get(switch_themes::preview_fallback_url(id), picture, why, 4u * 1024 * 1024) && picture.size() > 8 && picture[1] == 'P';
            }
            if (!got) {
                LOG_WARN("Themes: no picture for {}: {}", id, why);
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_no_picture.insert(id);
                continue;
            }
            // (A PNG kept under .jpg reads the same: the loader looks at the bytes.)
            {
                std::ofstream out(file + ".part", std::ios::binary | std::ios::trunc);
                out.write(reinterpret_cast<const char *>(picture.data()), static_cast<std::streamsize>(picture.size()));
            }
            fs::rename(file + ".part", file, ec);
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (generation == m_generation && i < m_list.themes.size() && m_list.themes[i].id == id) {
                m_list.themes[i].preview = file;
                m_changed = true;
            }
        }
    }
}

bool ThemeWorker::start_download(const std::string &theme_line) {
    vfe::StoreTheme theme;
    if (!vfe::StoreTheme::from_line(theme_line, theme))
        return false;
    if (m_download_thread.joinable())
        m_download_thread.join();
    m_done = false;
    m_ok = false;
    m_cancel = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_progress = -1.f;
        m_label.clear();
        m_message.clear();
        m_output.clear();
    }
    m_download_thread = std::thread([this, theme] {
        try {
            run_download(theme);
        } catch (const std::exception &e) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_message = e.what();
        }
        m_done = true;
    });
    return true;
}

void ThemeWorker::run_download(const vfe::StoreTheme &theme) {
    std::error_code ec;
    const std::string dir = m_install_dir + "Themes/";
    fs::create_directories(dir, ec);
    const std::string path = dir + file_name(theme.title) + ".zip";
    const std::string label = "Downloading " + theme.title;
    LOG_INFO("Themes: downloading {} ({})", theme.title, switch_themes::download_url(theme.id));
    std::string message;
    const bool ok = switch_download::https_download_file(
        switch_themes::download_url(theme.id), path, 0, "",
        [&](uint64_t done, uint64_t total) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_progress = total ? static_cast<float>(done) / static_cast<float>(total) : -1.f;
            m_label = label;
            return !m_stop && !m_cancel;
        },
        message);
    if (!ok) {
        LOG_ERROR("Themes: {}: {}", theme.title, message);
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_message = message;
        return;
    }
    // A theme's .zip has its theme.xml; anything else (a page, an error) is not kept.
    const std::string installed_title = switch_themes::zip_theme_title(path);
    if (installed_title.empty()) {
        fs::remove(path, ec);
        LOG_ERROR("Themes: {}: the download is not a theme", theme.title);
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_message = "What came is not a theme. It may have been updated on the site: look for it again.";
        return;
    }
    LOG_INFO("Themes: {} is in {} (its theme.xml calls it \"{}\")", theme.title, path, installed_title);
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_known[theme.id] = installed_title;
    {
        std::ofstream known(m_cache_dir + "known.txt", std::ios::trunc);
        for (const auto &[id, title] : m_known)
            known << id << '\t' << title << '\n';
    }
    m_output = path;
    m_ok = true;
}

bool ThemeWorker::download_finished(bool &ok) {
    if (!m_done)
        return false;
    ok = m_ok;
    return true;
}

float ThemeWorker::progress(std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    label = m_label;
    return m_progress;
}

std::string ThemeWorker::message() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_message;
}

std::string ThemeWorker::output() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_output;
}

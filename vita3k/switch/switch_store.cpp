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

#include "switch_store.h"
#include "switch_download.h"
#include "switch_griddb.h"

#include <util/log.h>

#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/stat.h>

namespace fs = std::filesystem;

namespace {

// Newer releases are asked of GitHub at most this often (its API allows a
// console 60 questions an hour; a scan asks one per installed port).
constexpr time_t CHECK_EVERY = 6 * 3600;

std::string text(const YAML::Node &node, const char *key) {
    const YAML::Node value = node[key];
    return value && value.IsScalar() ? value.as<std::string>() : std::string();
}

// "2026-11-19T12:34:56Z" as seconds since 1970 (0 when it is not one).
time_t parse_time(const std::string &iso) {
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (std::sscanf(iso.c_str(), "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3 || mo < 1 || mo > 12)
        return 0;
    y -= mo <= 2;
    const long era = (y >= 0 ? y : y - 399) / 400;
    const long yoe = y - era * 400;
    const long doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const long doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    const long days = era * 146097 + doe - 719468;
    return static_cast<time_t>(days) * 86400 + h * 3600 + mi * 60 + se;
}

time_t file_time(const std::string &path) {
    struct stat st{};
    return stat(path.c_str(), &st) == 0 ? st.st_mtime : 0;
}

// What the Store installed: repo -> the release, the game and when.
struct Ledger {
    std::string tag, title_id;
    time_t at = 0;
};

std::map<std::string, std::vector<std::string>> read_lines(const std::string &path) {
    std::map<std::string, std::vector<std::string>> out;
    std::ifstream file(path);
    for (std::string line; std::getline(file, line);) {
        std::vector<std::string> fields;
        std::stringstream in(line);
        for (std::string field; std::getline(in, field, '\t');)
            fields.push_back(field);
        if (fields.size() >= 2)
            out[fields[0]] = std::vector<std::string>(fields.begin() + 1, fields.end());
    }
    return out;
}

void write_lines(const std::string &path, const std::map<std::string, std::vector<std::string>> &lines) {
    const std::string part = path + ".part";
    bool written = false;
    {
        std::ofstream file(part, std::ios::trunc);
        for (const auto &[key, fields] : lines) {
            file << key;
            for (const std::string &field : fields)
                file << '\t' << field;
            file << '\n';
        }
        written = static_cast<bool>(file.flush());
    }
    if (!written) { // a full card
        LOG_ERROR("Store: {} could not be written", path);
        std::remove(part.c_str());
        return;
    }
    std::remove(path.c_str());
    std::rename(part.c_str(), path.c_str());
}

// Release notes (Markdown) as plain text: no marks, links as their words,
// no pictures, tables or rules; at most `limit` bytes.
std::string plain_notes(const std::string &markdown, size_t limit = 900) {
    std::string text;
    std::istringstream in(markdown);
    std::string line;
    bool blank = false;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        const size_t first = line.find_first_not_of(" \t");
        line = first == std::string::npos ? std::string() : line.substr(first);
        if (!line.empty() && (line[0] == '|' || line.find_first_not_of("-=*_ ") == std::string::npos))
            continue;
        while (!line.empty() && line[0] == '#')
            line.erase(line.begin());
        if (line.size() > 1 && (line[0] == '-' || line[0] == '*' || line[0] == '+') && line[1] == ' ')
            line = "\u2022 " + line.substr(2);
        std::string out;
        for (size_t i = 0; i < line.size(); i++) {
            const char c = line[i];
            if (c == '!' && i + 1 < line.size() && line[i + 1] == '[') { // a picture: skipped
                const size_t close = line.find(')', i);
                i = close == std::string::npos ? line.size() : close;
                continue;
            }
            if (c == '[') { // a link: its words
                const size_t mid = line.find("](", i), close = mid == std::string::npos ? mid : line.find(')', mid);
                if (close != std::string::npos) {
                    out += line.substr(i + 1, mid - i - 1);
                    i = close;
                    continue;
                }
            }
            if (c == '<') { // HTML
                const size_t close = line.find('>', i);
                if (close != std::string::npos) {
                    i = close;
                    continue;
                }
            }
            if (c == '`' || (c == '*' && i + 1 < line.size() && line[i + 1] == '*'))
                continue;
            out += c;
        }
        if (out.find_first_not_of(" *") == std::string::npos)
            out.clear();
        if (out.empty()) {
            blank = !text.empty();
            continue;
        }
        if (!text.empty())
            text += blank ? "\n\n" : "\n";
        blank = false;
        text += out;
        if (text.size() > limit)
            break;
    }
    if (text.size() > limit) {
        text.resize(limit);
        const size_t space = text.find_last_of(' ');
        if (space != std::string::npos)
            text.resize(space);
        text += "\u2026";
    }
    return text;
}

// The newest release of a repository, from GitHub's API. `answered`: GitHub
// replied at all (a repository without releases is a 404, a busy GitHub a 403).
bool fetch_latest(const std::string &repo, vfe::StorePort &out, bool &answered) {
    std::vector<uint8_t> body;
    int status = 0;
    std::string error;
    const bool replied = switch_download::https_request("https://api.github.com/repos/" + repo + "/releases/latest",
        { "Accept: application/vnd.github+json", "X-GitHub-Api-Version: 2022-11-28" }, true, body, status, {}, error, 4u << 20);
    answered = replied && status != 0;
    if (!replied || status != 200) {
        LOG_INFO("Store: {}: no release information ({})", repo, error.empty() ? "HTTP " + std::to_string(status) : error);
        return false;
    }
    try {
        const YAML::Node release = YAML::Load(std::string(body.begin(), body.end()));
        out.tag = text(release, "tag_name");
        out.published = text(release, "published_at");
        out.releases = { { out.tag, text(release, "name"), out.published, plain_notes(text(release, "body")) } };
        out.assets.clear();
        for (const YAML::Node &asset : release["assets"]) {
            vfe::StoreAsset a;
            a.name = text(asset, "name");
            a.url = text(asset, "browser_download_url");
            a.size = asset["size"] ? asset["size"].as<uint64_t>(0) : 0;
            std::string lower = a.name;
            std::transform(lower.begin(), lower.end(), lower.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
            if (lower.ends_with(".vpk") && !a.url.empty())
                out.assets.push_back(std::move(a));
        }
        return !out.tag.empty();
    } catch (const std::exception &e) {
        LOG_WARN("Store: {}: GitHub's answer was not understood ({})", repo, e.what());
        return false;
    }
}

} // namespace

std::string release_notes_text(const std::string &markdown, size_t limit) {
    return plain_notes(markdown, limit);
}

StoreWorker::StoreWorker(std::string catalog_dir, std::string state_dir, std::string install_dir, std::string vita_dir,
    std::map<std::string, std::string> apps)
    : m_catalog_dir(std::move(catalog_dir))
    , m_state_dir(std::move(state_dir))
    , m_install_dir(std::move(install_dir))
    , m_vita_dir(std::move(vita_dir))
    , m_apps(std::move(apps)) {}

StoreWorker::~StoreWorker() {
    m_stop = true;
    if (m_scan_thread.joinable())
        m_scan_thread.join();
    if (m_download_thread.joinable())
        m_download_thread.join();
}

void StoreWorker::set_griddb_key(const std::string &key) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_griddb_key = key;
}

// Never waits: a scan that is running starts over.
void StoreWorker::scan() {
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_scan_again = m_scanning;
        if (m_scanning)
            return;
        m_scanning = true;
    }
    if (m_scan_thread.joinable())
        m_scan_thread.join();
    m_scan_thread = std::thread([this] {
        for (;;) {
            try {
                run_scan();
            } catch (const std::exception &e) {
                LOG_ERROR("Store: {}", e.what());
            }
            const std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop || !m_scan_again) {
                m_scanning = false;
                return;
            }
            m_scan_again = false;
        }
    });
}

bool StoreWorker::take(vfe::Store &out) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_published == m_taken)
        return false;
    m_taken = m_published;
    out = m_store;
    return true;
}

void StoreWorker::publish(const vfe::Store &store) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_store = store;
    // Watched (or not) since the scan began
    for (vfe::StorePort &port : m_store.ports)
        if (const auto change = m_follow_changes.find(port.repo); change != m_follow_changes.end()) {
            port.followed = change->second;
            port.update = port.update && port.installed;
        }
    m_published++;
}

void StoreWorker::follow(const std::string &repo, bool follow) {
    std::error_code error;
    fs::create_directories(m_state_dir, error);
    const std::string path = m_state_dir + "followed.txt";
    auto followed = read_lines(path);
    std::string tag;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (vfe::StorePort &port : m_store.ports)
            if (port.repo == repo) {
                tag = port.tag;
                port.followed = follow;
                port.update = false;
            }
        m_follow_changes[repo] = follow;
        m_published++;
    }
    if (follow)
        followed[repo] = { tag.empty() ? "-" : tag };
    else
        followed.erase(repo);
    write_lines(path, followed);
}

// Where a port's fetched art is kept (store/art/<owner>_<name>.img).
std::string StoreWorker::art_path(const std::string &repo) const {
    std::string name = repo;
    std::replace(name.begin(), name.end(), '/', '_');
    return m_state_dir + "art/" + name + ".img";
}

std::string StoreWorker::icon_path(const std::string &repo) const {
    std::string name = repo;
    std::replace(name.begin(), name.end(), '/', '_');
    return m_state_dir + "icons/" + name + ".img";
}

// The official art of ports whose VPK has no picture, from SteamGridDB with
// the player's own key (none: nothing is fetched), each kept once fetched.
// A game it has nothing for is asked about again after two weeks.
void StoreWorker::fetch_art(vfe::Store &store) {
    std::string key;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        key = m_griddb_key;
    }
    if (key.empty())
        return;
    std::error_code fs_error;
    fs::create_directories(m_state_dir + "art", fs_error);
    const time_t now = std::time(nullptr);
    int fetched = 0;
    for (vfe::StorePort &port : store.ports) {
        if (m_stop || m_scan_again)
            return;
        if (port.art_whole || (!port.art.empty() && !port.prefer_official) || (port.steam_app <= 0 && port.art_search.empty()))
            continue;
        const std::string path = art_path(port.repo), none = path + ".none";
        if (file_time(none) > 0 && now - file_time(none) < 14 * 24 * 3600)
            continue;
        std::string url;
        const int found = griddb_wide_art(key, port.steam_app, port.art_search, port.art_year, url);
        if (found == GRIDDB_NO_KEY || found == GRIDDB_NO_NET) {
            LOG_INFO("Store: no art from SteamGridDB now ({})", found == GRIDDB_NO_KEY ? "the key was refused" : "not online");
            return;
        }
        if (found != GRIDDB_OK || !griddb_download(url, path)) {
            FILE *const f = found == GRIDDB_NOT_FOUND ? std::fopen(none.c_str(), "w") : nullptr;
            if (f)
                std::fclose(f);
            continue;
        }
        port.art = path;
        port.art_whole = true;
        fetched++;
        publish(store);
    }
    if (fetched)
        LOG_INFO("Store: fetched the art of {} ports from SteamGridDB", fetched);

    // A square icon for ports whose VPK has none (not the wide art squeezed into it).
    fs::create_directories(m_state_dir + "icons", fs_error);
    int icons = 0;
    for (vfe::StorePort &port : store.ports) {
        if (m_stop || m_scan_again)
            return;
        if (!port.icon.empty() || (port.steam_app <= 0 && port.art_search.empty()))
            continue;
        const std::string path = icon_path(port.repo), none = path + ".none";
        if (file_time(none) > 0 && now - file_time(none) < 14 * 24 * 3600)
            continue;
        std::string url;
        const int found = griddb_square_art(key, port.steam_app, port.art_search, port.art_year, url);
        if (found == GRIDDB_NO_KEY || found == GRIDDB_NO_NET)
            return;
        if (found != GRIDDB_OK || !griddb_download(url, path)) {
            FILE *const f = found == GRIDDB_NOT_FOUND ? std::fopen(none.c_str(), "w") : nullptr;
            if (f)
                std::fclose(f);
            continue;
        }
        port.icon = path;
        icons++;
        publish(store);
    }
    if (icons)
        LOG_INFO("Store: fetched the icons of {} ports from SteamGridDB", icons);
}

void StoreWorker::run_scan() {
    vfe::Store store;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_follow_changes.clear();
    }
    // The catalog.
    try {
        const YAML::Node root = YAML::LoadFile(m_catalog_dir + "ports.json");
        for (const YAML::Node &node : root["ports"]) {
            vfe::StorePort port;
            port.repo = text(node, "repo");
            port.name = text(node, "name");
            port.title = text(node, "title");
            port.author = text(node, "author");
            port.description = text(node, "description");
            port.url = text(node, "url");
            port.kind = text(node, "kind");
            port.tag = text(node, "tag");
            port.published = text(node, "published");
            const std::string icon = text(node, "icon");
            if (!icon.empty())
                port.icon = m_catalog_dir + icon;
            const std::string art = text(node, "art");
            if (!art.empty())
                port.art = m_catalog_dir + art;
            port.summary = text(node, "summary");
            port.needs = text(node, "needs");
            port.needs_size = text(node, "needs_size");
            port.data_folder = text(node, "data_folder");
            port.needs_bytes = node["needs_bytes"] ? node["needs_bytes"].as<uint64_t>(0) : 0;
            port.downloads = node["downloads"] ? node["downloads"].as<uint64_t>(0) : 0;
            port.stars = node["stars"] ? node["stars"].as<int>(0) : 0;
            port.free = text(node, "free") == "true";
            port.category = text(node, "category");
            port.steam_app = node["steam"] ? node["steam"].as<long>(0) : 0;
            port.art_search = text(node, "art_search");
            port.art_year = node["art_year"] ? node["art_year"].as<int>(0) : 0;
            port.prefer_official = text(node, "prefer_official") == "true";
            port.showcase = node["showcase"] ? node["showcase"].as<int>(0) : 0;
            for (const YAML::Node &r : node["releases"])
                port.releases.push_back({ text(r, "tag"), text(r, "name"), text(r, "published"), text(r, "notes") });
            for (const YAML::Node &a : node["assets"]) {
                vfe::StoreAsset asset;
                asset.name = text(a, "name");
                asset.url = text(a, "url");
                asset.title_id = text(a, "title_id");
                asset.app_ver = text(a, "app_ver");
                asset.size = a["size"] ? a["size"].as<uint64_t>(0) : 0;
                port.assets.push_back(std::move(asset));
            }
            if (!port.repo.empty())
                store.ports.push_back(std::move(port));
        }
    } catch (const std::exception &e) {
        LOG_ERROR("Store: the catalog {}ports.json could not be read ({})", m_catalog_dir, e.what());
    }

    std::error_code fs_error;
    fs::create_directories(m_state_dir, fs_error);
    const std::string latest_path = m_state_dir + "latest.yml";
    const auto ledger_lines = read_lines(m_state_dir + "installed.txt");
    const auto followed_lines = read_lines(m_state_dir + "followed.txt");

    // Newer releases seen online before: they replace the catalog's.
    std::map<std::string, vfe::StorePort> latest;
    try {
        if (fs::exists(latest_path, fs_error))
            for (const YAML::Node &node : YAML::LoadFile(latest_path)) {
                vfe::StorePort release;
                release.tag = text(node, "tag");
                release.published = text(node, "published");
                release.releases = { { release.tag, text(node, "name"), release.published, text(node, "notes") } };
                for (const YAML::Node &a : node["assets"])
                    release.assets.push_back({ text(a, "name"), text(a, "url"), "", "", a["size"] ? a["size"].as<uint64_t>(0) : 0 });
                latest[text(node, "repo")] = std::move(release);
            }
    } catch (const std::exception &) {
        latest.clear();
    }

    const auto apply_latest = [&](vfe::StorePort &port) {
        const auto it = latest.find(port.repo);
        if (it == latest.end() || it->second.tag.empty() || it->second.tag == port.tag
            || parse_time(it->second.published) < parse_time(port.published))
            return;
        // The new release's VPKs keep the games the catalog knows them by.
        std::vector<vfe::StoreAsset> assets = it->second.assets;
        for (size_t i = 0; i < assets.size(); i++) {
            const auto same = std::find_if(port.assets.begin(), port.assets.end(), [&](const vfe::StoreAsset &a) { return a.name == assets[i].name; });
            const vfe::StoreAsset *known = same != port.assets.end() ? &*same : (i < port.assets.size() ? &port.assets[i] : nullptr);
            if (!known && !port.assets.empty())
                known = &port.assets.front();
            if (known) {
                assets[i].title_id = known->title_id;
                assets[i].app_ver = known->app_ver;
            }
        }
        port.tag = it->second.tag;
        port.published = it->second.published;
        // Its notes head the version history (the catalog's come after).
        if (!it->second.releases.empty() && (port.releases.empty() || port.releases.front().tag != port.tag))
            port.releases.insert(port.releases.begin(), it->second.releases.front());
        if (!assets.empty()) {
            port.assets = std::move(assets);
            if (port.kind == "source")
                port.kind = "vpk";
        } else if (port.kind == "source") {
            port.kind = "pc";
        }
    };

    // Installed, and whether a newer release is out: exactly, for what the
    // Store installed (its release is noted); else by date (a release out
    // after the game's files were written).
    const auto judge = [&](vfe::StorePort &port) {
        port.installed = false;
        port.update = false;
        std::string title_id;
        for (const vfe::StoreAsset &asset : port.assets)
            if (!asset.title_id.empty() && m_apps.contains(asset.title_id)) {
                title_id = asset.title_id;
                break;
            }
        const auto followed = followed_lines.find(port.repo);
        port.followed = followed != followed_lines.end();
        if (!title_id.empty()) {
            const time_t written = file_time(m_apps[title_id] + "/eboot.bin");
            port.installed = written > 0; // (it can have been deleted since the start)
            const auto noted = ledger_lines.find(port.repo);
            const bool exact = noted != ledger_lines.end() && noted->second.size() >= 3 && noted->second[1] == title_id
                && written + 120 >= static_cast<time_t>(std::atoll(noted->second[2].c_str()));
            if (exact)
                port.update = port.installed && !port.tag.empty() && noted->second[0] != port.tag;
            else
                port.update = written > 0 && parse_time(port.published) > written + 3600;
        } else if (port.followed) {
            port.update = !port.tag.empty() && followed->second.front() != port.tag;
        }
        // Installed without the player's own game files: its data folder
        // (as its README names it, ux0:data/...) is missing or empty.
        port.data_missing = false;
        if (port.installed && !port.data_folder.empty()) {
            std::string folder = port.data_folder, device = "ux0";
            if (folder.size() > 4 && folder[3] == ':') {
                device = folder.substr(0, 3);
                folder = folder.substr(4);
            }
            while (!folder.empty() && folder.front() == '/')
                folder.erase(folder.begin());
            const fs::path dir = fs::path(m_vita_dir) / device / folder;
            std::error_code error;
            port.data_missing = !fs::is_directory(dir, error) || fs::is_empty(dir, error);
        }
    };

    for (vfe::StorePort &port : store.ports) {
        apply_latest(port);
        judge(port);
    }
    // Ports with no icon or picture of their own: the official ones fetched before.
    for (vfe::StorePort &port : store.ports) {
        if (port.icon.empty() && file_time(icon_path(port.repo)) > 0)
            port.icon = icon_path(port.repo);
        if ((port.art.empty() || port.prefer_official) && file_time(art_path(port.repo)) > 0) {
            port.art = art_path(port.repo);
            port.art_whole = true;
        }
    }
    publish(store);
    fetch_art(store);

    // Then, now and then, GitHub: the newest releases of what is installed
    // or followed.
    const std::string stamp = m_state_dir + "checked";
    const time_t now = std::time(nullptr);
    if (now - file_time(stamp) < CHECK_EVERY && file_time(stamp) > 0) {
        store.checked = true;
        publish(store);
        return;
    }
    int asked = 0;
    bool changed = false, answered = false;
    for (const vfe::StorePort &port : store.ports) {
        if (m_stop || m_scan_again)
            return;
        if (!port.installed && !port.followed)
            continue;
        vfe::StorePort release;
        asked++;
        bool replied = false;
        const bool got = fetch_latest(port.repo, release, replied);
        answered |= replied;
        if (!got)
            continue;
        latest[port.repo] = release;
        changed = true;
    }
    // Not when GitHub could not be reached at all (no connection): the next start
    // asks again, rather than six hours later.
    if (asked == 0 || answered)
        if (FILE *f = std::fopen(stamp.c_str(), "w"))
            std::fclose(f);
    if (changed) {
        YAML::Emitter out;
        out << YAML::BeginSeq;
        for (const auto &[repo, release] : latest) {
            const vfe::StoreRelease notes = release.releases.empty() ? vfe::StoreRelease{} : release.releases.front();
            out << YAML::BeginMap << YAML::Key << "repo" << YAML::Value << repo << YAML::Key << "tag" << YAML::Value << release.tag
                << YAML::Key << "published" << YAML::Value << release.published << YAML::Key << "name" << YAML::Value << notes.name
                << YAML::Key << "notes" << YAML::Value << YAML::Literal << notes.notes << YAML::Key << "assets" << YAML::Value << YAML::BeginSeq;
            for (const vfe::StoreAsset &a : release.assets)
                out << YAML::BeginMap << YAML::Key << "name" << YAML::Value << a.name << YAML::Key << "url" << YAML::Value << a.url
                    << YAML::Key << "size" << YAML::Value << a.size << YAML::EndMap;
            out << YAML::EndSeq << YAML::EndMap;
        }
        out << YAML::EndSeq;
        std::ofstream(latest_path, std::ios::trunc) << out.c_str();
        for (vfe::StorePort &port : store.ports) {
            apply_latest(port);
            judge(port);
        }
    }
    LOG_INFO("Store: asked GitHub about {} ports", asked);
    store.checked = true;
    publish(store);
}

bool StoreWorker::start_download(const std::string &repo, const std::string &asset) {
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
    if (m_download_thread.joinable())
        m_download_thread.join();
    m_download_thread = std::thread([this, repo, asset] {
        try {
            run_download(repo, asset);
        } catch (const std::exception &e) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_message = e.what();
        }
        m_done = true;
    });
    return true;
}

void StoreWorker::run_download(const std::string &repo, const std::string &asset_name) {
    vfe::StorePort port;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const vfe::StorePort &p : m_store.ports)
            if (p.repo == repo)
                port = p;
    }
    const auto asset = std::find_if(port.assets.begin(), port.assets.end(), [&](const vfe::StoreAsset &a) { return a.name == asset_name; });
    if (asset == port.assets.end()) {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_message = "That file is not in its newest release any more.";
        return;
    }
    std::error_code error;
    fs::create_directories(m_install_dir, error);
    const std::string path = m_install_dir + asset->name;
    const std::string label = "Downloading " + (port.title.empty() ? port.name : port.title);
    LOG_INFO("Store: downloading {} {} ({})", repo, port.tag, asset->url);
    std::string message;
    const bool ok = switch_download::https_download_file(
        asset->url, path, asset->size, "",
        [&](uint64_t done, uint64_t total) {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_progress = total ? static_cast<float>(done) / static_cast<float>(total) : -1.f;
            m_label = label;
            return !m_stop && !m_cancel;
        },
        message);
    if (!ok) {
        LOG_ERROR("Store: {}: {}", repo, message);
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_message = message;
        return;
    }
    // Noted, so its next release shows as an update.
    auto ledger = read_lines(m_state_dir + "installed.txt");
    ledger[repo] = { port.tag.empty() ? "-" : port.tag, asset->title_id.empty() ? "-" : asset->title_id, std::to_string(std::time(nullptr)) };
    fs::create_directories(m_state_dir, error);
    write_lines(m_state_dir + "installed.txt", ledger);
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_output = path;
    m_ok = true;
}

bool StoreWorker::download_finished(bool &ok) {
    if (!m_done)
        return false;
    ok = m_ok;
    return true;
}

float StoreWorker::progress(std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    label = m_label;
    return m_progress;
}

std::string StoreWorker::message() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_message;
}

std::string StoreWorker::output() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_output;
}

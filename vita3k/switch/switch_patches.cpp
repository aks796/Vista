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

#include "switch_patches.h"
#include "seven_zip.h"
#include "switch_download.h"

#include <patch/patch.h>
#include <patch/util.h>
#include <util/fs.h>
#include <util/fs_remove.h>
#include <util/log.h>

#include <miniz.h>
#include <yaml-cpp/yaml.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>
#include <sys/stat.h>

namespace {

// Vista's list: a public file on GitHub, edited there (pull requests welcome).
constexpr const char *PATCH_LIST_URL = "https://raw.githubusercontent.com/aks796/vista-patches/main/patches.json";
// Asked again after this long (the home screen starts again after each game).
constexpr int64_t FETCH_EVERY_SECONDS = 6 * 60 * 60;

// Vita3K's patches Vista does not offer: 60 fps is the Vblank rate setting (modules/guest_code_fixes.cpp),
// and the Switch has no ultrawide screen.
bool offered(const std::string &name) {
    return !name.starts_with("60") && name.find("21:9") == std::string::npos;
}

std::string text(const YAML::Node &node, const char *key) {
    const YAML::Node value = node[key];
    return value && value.IsScalar() ? value.as<std::string>("") : std::string();
}

std::string read_file(const std::string &path) {
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return {};
    return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
}

bool write_file(const std::string &path, const std::string &data) {
    std::error_code error;
    fs::create_directories(fs::path(path).parent_path(), error);
    const std::string part = path + ".part";
    {
        std::ofstream file(part, std::ios::binary | std::ios::trunc);
        if (!file || !file.write(data.data(), data.size()))
            return false;
    }
    std::remove(path.c_str());
    return std::rename(part.c_str(), path.c_str()) == 0;
}

int64_t file_age(const std::string &path) {
    struct stat st;
    if (stat(path.c_str(), &st) != 0)
        return INT64_MAX;
    return static_cast<int64_t>(std::time(nullptr)) - static_cast<int64_t>(st.st_mtime);
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string trim(const std::string &s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
        ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
        --b;
    return s.substr(a, b - a);
}

// Whether a game's version ("01.02") is this one ("1.02") or a later one. One that is not known counts as it.
bool has_update(const std::string &version, const std::string &needed) {
    int a = 0, b = 0, c = 0, d = 0;
    if (std::sscanf(version.c_str(), "%d.%d", &a, &b) != 2 || std::sscanf(needed.c_str(), "%d.%d", &c, &d) != 2)
        return true;
    return a != c ? a > c : b >= d;
}

bool is_title_id(const std::string &s) {
    return s.size() == 9 && std::all_of(s.begin(), s.begin() + 4, [](unsigned char c) { return std::isalpha(c); })
        && std::all_of(s.begin() + 4, s.end(), [](unsigned char c) { return std::isdigit(c); });
}

// A path in an archive with forward slashes and no way out of where it is unpacked; empty when it has one.
std::string clean_member(std::string name) {
    std::replace(name.begin(), name.end(), '\\', '/');
    while (!name.empty() && name.front() == '/')
        name.erase(0, 1);
    std::stringstream parts(name);
    std::string part;
    while (std::getline(parts, part, '/'))
        if (part == "..")
            return {};
    return name;
}

// "ux0:rePatch/{title}/" as a path under vita/ ("ux0/rePatch/PCSA00011/").
std::string vita_path(std::string path, const std::string &title_id) {
    for (size_t at; (at = path.find("{title}")) != std::string::npos;)
        path.replace(at, 7, title_id);
    if (const size_t colon = path.find(':'); colon != std::string::npos && colon <= 4)
        path.replace(colon, 1, "/");
    return clean_member(path);
}

bool in_title_folder(const std::string &member) {
    const size_t slash = member.find('/');
    return slash != std::string::npos && is_title_id(member.substr(0, slash));
}

// Where a file of an archive goes (under vita/), or empty: left out.
std::string destination(const PatchListEntry &entry, const std::string &member, const std::string &title_id, bool has_folders) {
    if (member.empty() || member.starts_with("__MACOSX/") || member.ends_with("/.DS_Store") || member == ".DS_Store"
        || lower(member).ends_with("thumbs.db"))
        return {};
    if (!entry.map.empty()) {
        for (const auto &[from, to] : entry.map) {
            std::string prefix = clean_member(from);
            if (!prefix.empty() && prefix.back() != '/')
                prefix += '/';
            if (member.starts_with(prefix)) {
                std::string target = vita_path(to, title_id);
                if (target.empty())
                    return {};
                if (target.back() != '/')
                    target += '/';
                return target + member.substr(prefix.size());
            }
        }
        return {};
    }
    // rePatch/<id>/ and reAddcont/<id>/ anywhere in it (under ux0/ or the archive's own folder)
    static const char *const folders[] = { "repatch/", "readdcont/" };
    static const char *const names[] = { "rePatch", "reAddcont" };
    const std::string low = lower(member);
    for (int i = 0; i < 2; ++i) {
        size_t at = low.find(folders[i]);
        if (at != std::string::npos && (at == 0 || low[at - 1] == '/')) {
            const size_t id_start = at + std::strlen(folders[i]);
            const size_t id_end = member.find('/', id_start);
            if (id_end == std::string::npos)
                return {};
            return std::string("ux0/") + names[i] + "/" + title_id + member.substr(id_end);
        }
    }
    // A folder named as the game, else the archive as it is
    if (in_title_folder(member))
        return "ux0/rePatch/" + title_id + member.substr(member.find('/'));
    if (has_folders)
        return {}; // a readme beside its folders
    return "ux0/rePatch/" + title_id + "/" + member;
}

// Whether an archive has its files in folders for the Vita (rePatch, reAddcont, the game's title ID).
bool has_folders(const std::vector<std::string> &members) {
    return std::any_of(members.begin(), members.end(), [](const std::string &m) {
        if (in_title_folder(m))
            return true;
        const std::string low = lower(m);
        for (const char *folder : { "repatch/", "readdcont/" }) {
            const size_t at = low.find(folder);
            if (at != std::string::npos && (at == 0 || low[at - 1] == '/'))
                return true;
        }
        return false;
    });
}

// What a patch of Vista's list put on the card (patches/installed.yml).
struct Installed {
    std::string version;
    std::string name, author, kind, source; // as the list had them: it may leave the list while it is on
    std::vector<std::string> files; // under vita/
    std::vector<std::string> backups; // the player's files it covered, kept under patches/backup/
    std::string plugin; // under vita/ ("ux0/tai/x.suprx")
    std::string tai_config; // the config.txt written (under vita/), its section and line
    std::string tai_line;
    bool tai_section_added = false;
};
using Ledger = std::map<std::string, std::map<std::string, Installed>>; // title ID -> patch ID -> what

Ledger read_ledger(const std::string &path) {
    Ledger ledger;
    const std::string data = read_file(path);
    if (data.empty())
        return ledger;
    try {
        const YAML::Node root = YAML::Load(data);
        for (const auto &game : root) {
            const std::string title = game.first.as<std::string>("");
            for (const auto &patch : game.second) {
                Installed in;
                const YAML::Node &n = patch.second;
                in.version = text(n, "version");
                in.name = text(n, "name");
                in.author = text(n, "author");
                in.kind = text(n, "kind");
                in.source = text(n, "source");
                in.plugin = text(n, "plugin");
                in.tai_config = text(n, "tai-config");
                in.tai_line = text(n, "tai-line");
                in.tai_section_added = n["tai-section-added"] && n["tai-section-added"].as<bool>(false);
                for (const auto &f : n["files"])
                    in.files.push_back(f.as<std::string>(""));
                for (const auto &f : n["backups"])
                    in.backups.push_back(f.as<std::string>(""));
                ledger[title][patch.first.as<std::string>("")] = std::move(in);
            }
        }
    } catch (const std::exception &e) {
        LOG_WARN("Patches: {} was not understood ({})", path, e.what());
    }
    return ledger;
}

bool write_ledger(const std::string &path, const Ledger &ledger) {
    YAML::Emitter out;
    out << YAML::BeginMap;
    for (const auto &[title, patches] : ledger) {
        if (patches.empty())
            continue;
        out << YAML::Key << title << YAML::Value << YAML::BeginMap;
        for (const auto &[id, in] : patches) {
            out << YAML::Key << id << YAML::Value << YAML::BeginMap;
            out << YAML::Key << "version" << YAML::Value << in.version;
            out << YAML::Key << "name" << YAML::Value << in.name << YAML::Key << "author" << YAML::Value << in.author;
            out << YAML::Key << "kind" << YAML::Value << in.kind << YAML::Key << "source" << YAML::Value << in.source;
            if (!in.plugin.empty())
                out << YAML::Key << "plugin" << YAML::Value << in.plugin;
            if (!in.tai_config.empty())
                out << YAML::Key << "tai-config" << YAML::Value << in.tai_config << YAML::Key << "tai-line" << YAML::Value << in.tai_line
                    << YAML::Key << "tai-section-added" << YAML::Value << in.tai_section_added;
            out << YAML::Key << "files" << YAML::Value << YAML::BeginSeq;
            for (const std::string &f : in.files)
                out << f;
            out << YAML::EndSeq << YAML::Key << "backups" << YAML::Value << YAML::BeginSeq;
            for (const std::string &f : in.backups)
                out << f;
            out << YAML::EndSeq << YAML::EndMap;
        }
        out << YAML::EndMap;
    }
    out << YAML::EndMap;
    return write_file(path, out.c_str());
}

// The tai config Vista reads (modules/taiHEN): ux0's when there is one (even empty), else ur0's.
std::string tai_config_in_use(const std::string &vita_dir) {
    std::error_code error;
    if (!fs::is_regular_file(vita_dir + "ux0/tai/config.txt", error) && fs::is_regular_file(vita_dir + "ur0/tai/config.txt", error))
        return "ur0/tai/config.txt";
    return "ux0/tai/config.txt";
}

std::vector<std::string> split_lines(const std::string &data) {
    std::vector<std::string> lines;
    std::stringstream in(data);
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r')
            line.pop_back();
        lines.push_back(line);
    }
    return lines;
}

std::string join_lines(const std::vector<std::string> &lines) {
    std::string out;
    for (const std::string &line : lines)
        out += line + "\n";
    return out;
}

// The plugin's line under the game's section (*<title id>), added when it is not there yet
// (without `write`, only whether it and the section would be).
bool add_tai_line(const std::string &path, const std::string &title_id, const std::string &line, bool write, bool &section_added, bool &line_added) {
    std::vector<std::string> lines = split_lines(read_file(path));
    const std::string header = "*" + title_id;
    size_t section = lines.size();
    for (size_t i = 0; i < lines.size(); ++i)
        if (trim(lines[i]) == header) {
            section = i;
            break;
        }
    section_added = section == lines.size();
    line_added = true;
    if (section_added) {
        lines.push_back(header);
        lines.push_back(line);
    } else {
        size_t end = section + 1;
        while (end < lines.size() && !trim(lines[end]).starts_with("*")) {
            if (lower(trim(lines[end])) == lower(line))
                line_added = false;
            ++end;
        }
        if (line_added)
            lines.insert(lines.begin() + static_cast<std::ptrdiff_t>(end), line);
    }
    return !write || !line_added || write_file(path, join_lines(lines));
}

bool remove_tai_line(const std::string &path, const std::string &title_id, const std::string &line, bool section_added) {
    std::vector<std::string> lines = split_lines(read_file(path));
    const std::string header = "*" + title_id;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (trim(lines[i]) != header)
            continue;
        size_t end = i + 1;
        while (end < lines.size() && !trim(lines[end]).starts_with("*"))
            ++end;
        for (size_t j = i + 1; j < end; ++j)
            if (lower(trim(lines[j])) == lower(line)) {
                lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(j));
                --end;
                break;
            }
        const bool empty = std::all_of(lines.begin() + static_cast<std::ptrdiff_t>(i) + 1, lines.begin() + static_cast<std::ptrdiff_t>(end),
            [](const std::string &l) { return trim(l).empty(); });
        if (section_added && empty)
            lines.erase(lines.begin() + static_cast<std::ptrdiff_t>(i), lines.begin() + static_cast<std::ptrdiff_t>(end));
        break;
    }
    return write_file(path, join_lines(lines));
}

// Empty folders left behind, up to (not including) the game's own rePatch or tai folder.
void prune(const std::string &vita_dir, std::string rel) {
    std::error_code error;
    while (true) {
        const size_t slash = rel.find_last_of('/');
        if (slash == std::string::npos)
            return;
        rel.resize(slash);
        if (std::count(rel.begin(), rel.end(), '/') < 1) // ux0/rePatch
            return;
        const fs::path dir = fs::path(vita_dir) / rel;
        if (!fs::is_directory(dir, error) || !fs::is_empty(dir, error))
            return;
        fs::remove(dir, error);
    }
}

std::string file_name_of_url(const std::string &url) {
    std::string name = url.substr(url.find_last_of('/') + 1);
    if (const size_t query = name.find_first_of("?#"); query != std::string::npos)
        name.resize(query);
    for (char &c : name)
        if (c == ':' || c == '\\' || c == '"' || c == '*' || c == '?' || c == '<' || c == '>' || c == '|')
            c = '_';
    return name.empty() ? std::string("patch") : name;
}

} // namespace

bool parse_patch_list(const std::string &json, std::vector<PatchListEntry> &out) {
    std::string data = json;
    if (data.starts_with("\xef\xbb\xbf"))
        data.erase(0, 3);
    std::replace(data.begin(), data.end(), '\t', ' ');
    std::vector<PatchListEntry> list;
    try {
        const YAML::Node root = YAML::Load(data);
        const YAML::Node patches = root.IsMap() ? root["patches"] : YAML::Node();
        if (!patches || !patches.IsSequence())
            return false;
        for (const YAML::Node &p : patches) {
            PatchListEntry e;
            e.id = text(p, "id");
            e.name = text(p, "name");
            e.author = text(p, "author");
            e.summary = text(p, "summary").substr(0, 300);
            e.kind = text(p, "kind");
            e.version = text(p, "version");
            e.url = text(p, "url");
            e.sha256 = lower(text(p, "sha256"));
            e.source = text(p, "source");
            e.needs_update = text(p, "needs_update");
            e.size = p["size"] ? p["size"].as<uint64_t>(0) : 0;
            e.recommended = p["recommended"] && p["recommended"].as<bool>(false);
            for (const YAML::Node &t : p["titles"])
                e.titles.push_back(t.as<std::string>(""));
            for (const YAML::Node &m : p["map"])
                e.map.emplace_back(text(m, "from"), text(m, "to"));
            const bool known_kind = e.kind == "plugin" || e.kind == "files";
            const bool safe_id = !e.id.empty() && e.id.find_first_of("\n:/\\") == std::string::npos;
            if (!safe_id || !known_kind || e.name.empty() || e.titles.empty() || !e.url.starts_with("https://") || e.sha256.size() != 64) {
                LOG_WARN("Patches: \"{}\" in the list is left out (no ID, name, games, https link or SHA-256, or a kind Vista does not know)", e.id);
                continue;
            }
            list.push_back(std::move(e));
        }
    } catch (const std::exception &e) {
        LOG_WARN("Patches: the list was not understood ({})", e.what());
        return false;
    }
    out = std::move(list);
    return true;
}

PatchWorker::PatchWorker(std::string bundled, std::string state_dir, std::string vita_dir, std::string patch_dir, std::map<std::string, Game> games)
    : m_bundled(std::move(bundled))
    , m_state_dir(std::move(state_dir))
    , m_vita_dir(std::move(vita_dir))
    , m_patch_dir(std::move(patch_dir))
    , m_games(std::move(games)) {
    if (!m_vita_dir.empty() && m_vita_dir.back() != '/')
        m_vita_dir += '/';
    if (!m_patch_dir.empty() && m_patch_dir.back() != '/')
        m_patch_dir += '/';
}

PatchWorker::~PatchWorker() {
    m_stop = true;
    if (m_scan_thread.joinable())
        m_scan_thread.join();
    if (m_job_thread.joinable())
        m_job_thread.join();
}

void PatchWorker::scan() {
    if (m_scanning)
        return;
    if (m_scan_thread.joinable())
        m_scan_thread.join();
    const bool fetch = !m_fetched;
    m_fetched = true;
    m_scanning = true;
    m_scan_thread = std::thread([this, fetch] {
        try {
            run_scan(fetch);
        } catch (const std::exception &e) {
            LOG_WARN("Patches: {}", e.what());
        }
        m_scanning = false;
    });
}

bool PatchWorker::take(vfe::GamePatches &out) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    if (m_taken == m_published)
        return false;
    m_taken = m_published;
    out = m_patches;
    return true;
}

void PatchWorker::publish(const vfe::GamePatches &patches) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_patches = patches;
    ++m_published;
}

void PatchWorker::run_scan(bool fetch) {
    // The card's copies at once: the list kept from GitHub, else the one Vista came with
    const std::string kept = m_state_dir + "patches.json";
    std::vector<PatchListEntry> list;
    if (!parse_patch_list(read_file(kept), list))
        parse_patch_list(read_file(m_bundled), list);
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_list = list;
    }
    vfe::GamePatches patches;
    build(patches);
    publish(patches);
    if (!fetch || m_stop)
        return;

    bool changed = false;
    if (file_age(kept) > FETCH_EVERY_SECONDS) {
        std::vector<uint8_t> body;
        std::string error;
        if (switch_download::https_get_verified(PATCH_LIST_URL, body, {}, error, 4u << 20)) {
            const std::string json(body.begin(), body.end());
            std::vector<PatchListEntry> fresh;
            if (parse_patch_list(json, fresh)) {
                write_file(kept, json);
                LOG_INFO("Patches: Vista's list has {} patches", fresh.size());
                const std::lock_guard<std::mutex> lock(m_mutex);
                m_list = std::move(fresh);
                changed = true;
            }
        } else {
            LOG_INFO("Patches: Vista's list was not fetched ({})", error);
        }
    }
    const std::string vita3k_list = patchlist_xml_path(fs::path(m_patch_dir)).string();
    if (!m_stop && file_age(vita3k_list) > FETCH_EVERY_SECONDS) {
        std::vector<uint8_t> body;
        std::string error;
        PatchEntries entries;
        if (switch_download::https_get_verified(PATCHLIST_XML_URL, body, {}, error, 8u << 20)
            && parse_patch_entries(std::string(body.begin(), body.end()), entries)) {
            write_file(vita3k_list, std::string(body.begin(), body.end()));
            LOG_INFO("Patches: Vita3K's list has {} patches", entries.size());
            changed = true;
        } else {
            LOG_INFO("Patches: Vita3K's list was not fetched ({})", error.empty() ? "not understood" : error);
        }
    }
    if (changed && !m_stop) {
        build(patches);
        patches.checked = true;
        publish(patches);
    }
}

void PatchWorker::build(vfe::GamePatches &out) {
    out.games.clear();
    std::vector<PatchListEntry> list;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        list = m_list;
    }
    const Ledger ledger = read_ledger(m_state_dir + "installed.yml");
    const PatchEntries code = load_patch_entries(fs::path(m_patch_dir));
    const EnabledPatches enabled = load_enabled_patches(fs::path(m_patch_dir));
    for (const auto &[title_id, game] : m_games) {
        std::vector<vfe::GamePatch> patches;
        const auto installed = ledger.find(title_id);
        std::string files_on; // the name of the patch whose files are on, if one's are
        if (installed != ledger.end())
            for (const auto &[id, in] : installed->second) {
                if (in.kind == "files")
                    files_on = in.name;
                // On, and not in the list any more: still there to turn off
                if (std::any_of(list.begin(), list.end(), [&, id = id](const PatchListEntry &e) {
                        return e.id == id && std::find(e.titles.begin(), e.titles.end(), title_id) != e.titles.end();
                    }))
                    continue;
                vfe::GamePatch p;
                p.id = id;
                p.name = in.name.empty() ? id : in.name;
                p.author = in.author;
                p.kind = in.kind;
                p.version = in.version;
                p.source = in.source;
                p.on = true;
                patches.push_back(std::move(p));
            }
        for (const PatchListEntry &e : list) {
            if (std::find(e.titles.begin(), e.titles.end(), title_id) == e.titles.end())
                continue;
            vfe::GamePatch p;
            p.id = e.id;
            p.name = e.name;
            p.author = e.author;
            p.summary = e.summary;
            p.kind = e.kind;
            p.version = e.version;
            p.source = e.source;
            p.size = e.size;
            p.recommended = e.recommended;
            if (installed != ledger.end())
                if (const auto it = installed->second.find(e.id); it != installed->second.end()) {
                    p.on = true;
                    p.update = !e.version.empty() && it->second.version != e.version;
                }
            if (!p.on && e.kind == "files" && !files_on.empty())
                p.blocked = files_on;
            if (!p.on && !has_update(game.version, e.needs_update))
                p.needs_update = e.needs_update;
            patches.push_back(std::move(p));
        }
        // Vita3K's: made for the build of the game seen at its last start (patch/builds),
        // else for its version, and only those with a NID (Vita3K applies no other)
        std::string bin_seen, version_seen;
        uint32_t nid_seen = 0;
        const bool seen = read_patch_build(fs::path(m_patch_dir), title_id, bin_seen, version_seen, nid_seen);
        const std::string version = seen ? version_seen : game.version;
        for (const PatchEntry &e : code) {
            if (!offered(e.name) || std::find(e.title_ids.begin(), e.title_ids.end(), title_id) == e.title_ids.end())
                continue;
            const auto nid = parse_hex(e.nid);
            if (!nid)
                continue;
            if (!e.app_ver.empty() && !version.empty() && !patch_versions_equal(e.app_ver, version))
                continue;
            const std::string elf = lower(e.app_elf.substr(e.app_elf.find_last_of("/\\:") + 1));
            if (seen ? (*nid != nid_seen || elf != lower(bin_seen)) : elf != "eboot.bin")
                continue;
            vfe::GamePatch p;
            p.id = "vita3k:" + e.key();
            p.name = e.name;
            p.author = e.author.empty() ? "Vita3K patches" : e.author;
            p.summary = e.note;
            p.kind = "code";
            p.version = e.patch_ver;
            p.source = "github.com/Vita3K/vita3k-patches";
            p.on = enabled.contains(e.key());
            patches.push_back(std::move(p));
        }
        if (patches.empty())
            continue;
        const auto rank = [](const vfe::GamePatch &p) {
            return (p.recommended ? 0 : 10) + (p.kind == "plugin" ? 0 : p.kind == "files" ? 1 : 2);
        };
        std::stable_sort(patches.begin(), patches.end(), [&](const vfe::GamePatch &a, const vfe::GamePatch &b) { return rank(a) < rank(b); });
        out.games[title_id] = std::move(patches);
    }
}

bool PatchWorker::start(const std::string &title_id, const std::string &patch_id, bool on) {
    if (!m_done)
        return false;
    if (m_job_thread.joinable())
        m_job_thread.join();
    m_done = false;
    m_ok = false;
    m_cancel = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        m_progress = -1.f;
        m_label.clear();
        m_message.clear();
    }
    m_job_thread = std::thread([this, title_id, patch_id, on] {
        std::string error;
        bool ok = false;
        try {
            ok = run_job(title_id, patch_id, on, error);
        } catch (const std::exception &e) {
            error = e.what();
        }
        if (!ok)
            LOG_ERROR("Patches: {} {} for {}: {}", on ? "putting on" : "taking off", patch_id, title_id, error);
        {
            const std::lock_guard<std::mutex> lock(m_mutex);
            m_message = error;
        }
        // What the game's page shows now
        vfe::GamePatches patches;
        build(patches);
        publish(patches);
        m_ok = ok;
        m_done = true;
    });
    return true;
}

bool PatchWorker::finished(bool &ok) {
    if (!m_done)
        return false;
    ok = m_ok;
    return true;
}

float PatchWorker::progress(std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    label = m_label;
    return m_progress;
}

std::string PatchWorker::message() {
    const std::lock_guard<std::mutex> lock(m_mutex);
    return m_message;
}

void PatchWorker::set_progress(float value, const std::string &label) {
    const std::lock_guard<std::mutex> lock(m_mutex);
    m_progress = value;
    m_label = label;
}

bool PatchWorker::run_job(const std::string &title_id, const std::string &patch_id, bool on, std::string &error) {
    if (patch_id.starts_with("vita3k:"))
        return set_code_patch(title_id, patch_id.substr(7), on, error);
    if (!on)
        return remove(title_id, patch_id, error);
    PatchListEntry entry;
    bool found = false;
    {
        const std::lock_guard<std::mutex> lock(m_mutex);
        for (const PatchListEntry &e : m_list)
            if (e.id == patch_id) {
                entry = e;
                found = true;
            }
    }
    if (!found) {
        error = "That patch is not in the list any more.";
        return false;
    }
    return install(entry, title_id, error);
}

bool PatchWorker::set_code_patch(const std::string &title_id, const std::string &key, bool on, std::string &error) {
    EnabledPatches enabled = load_enabled_patches(fs::path(m_patch_dir));
    if (on)
        enabled.insert(key);
    else
        enabled.erase(key);
    std::error_code ec;
    fs::create_directories(m_patch_dir, ec);
    if (!save_enabled_patches(fs::path(m_patch_dir), enabled)) {
        error = "patch_config.xml could not be written.";
        return false;
    }
    LOG_INFO("Patches: {}'s code patch {} is {}", title_id, key, on ? "on" : "off");
    return true;
}

fs::path PatchWorker::backup_path(const std::string &title_id, const std::string &patch_id, const std::string &rel) const {
    return fs::path(m_state_dir) / "backup" / title_id / patch_id / rel;
}

bool PatchWorker::install(const PatchListEntry &entry, const std::string &title_id, std::string &error) {
    std::error_code ec;
    const std::string downloads = m_state_dir + "downloads/";
    fs::create_directories(downloads, ec);
    const std::string file = file_name_of_url(entry.url);
    const std::string download = downloads + file;
    std::string label = "Downloading " + entry.name;
    set_progress(-1.f, label);
    LOG_INFO("Patches: downloading {} {} for {} ({})", entry.id, entry.version, title_id, entry.url);
    if (!switch_download::https_download_file(entry.url, download, entry.size, entry.sha256,
            [&](uint64_t done, uint64_t total) {
                set_progress(total ? static_cast<float>(done) / static_cast<float>(total) : -1.f, label);
                return !m_stop && !m_cancel;
            },
            error))
        return false;
    struct Cleanup {
        std::string path;
        ~Cleanup() { std::remove(path.c_str()); }
    } cleanup{ download };
    label = "Installing " + entry.name;
    set_progress(-1.f, label);

    Installed done;
    done.name = entry.name;
    done.author = entry.author;
    done.kind = entry.kind;
    done.source = entry.source;
    // The files it has for the game: where each goes (under vita/) and what writes it there
    std::vector<std::pair<std::string, std::function<bool(const std::string &)>>> files;
    const auto copy = [&](const fs::path &from) {
        return [&ec, from](const std::string &target) { return fs::copy_file(from, target, fs::copy_options::overwrite_existing, ec); };
    };
    struct Zip {
        mz_zip_archive archive{};
        ~Zip() { mz_zip_reader_end(&archive); }
    } zip;
    std::unique_ptr<ExtractedSevenZip> extracted;
    const bool plugin = entry.kind == "plugin";
    if (plugin) {
        done.plugin = "ux0/tai/" + file;
        files.emplace_back(done.plugin, copy(download));
    } else {
        unsigned char magic[6] = {};
        if (FILE *f = std::fopen(download.c_str(), "rb")) {
            if (std::fread(magic, 1, sizeof(magic), f) != sizeof(magic))
                std::memset(magic, 0, sizeof(magic));
            std::fclose(f);
        }
        std::vector<std::string> members;
        if (std::memcmp(magic, "PK\x03\x04", 4) == 0) {
            if (!mz_zip_reader_init_file(&zip.archive, download.c_str(), 0)) {
                error = "The download is not a zip archive Vista can read.";
                return false;
            }
            for (mz_uint i = 0; i < mz_zip_reader_get_num_files(&zip.archive); ++i) {
                mz_zip_archive_file_stat stat;
                members.push_back(mz_zip_reader_file_stat(&zip.archive, i, &stat) && !mz_zip_reader_is_file_a_directory(&zip.archive, i)
                        ? clean_member(stat.m_filename)
                        : std::string());
            }
        } else if (std::memcmp(magic, "7z\xBC\xAF\x27\x1C", 6) == 0) {
            try {
                extracted = extract_seven_zip(download, downloads, [&](const std::string &, uint64_t done_bytes, uint64_t total) {
                    set_progress(total ? static_cast<float>(done_bytes) / static_cast<float>(total) : -1.f, label);
                });
            } catch (const std::exception &e) {
                error = e.what();
                return false;
            }
            for (const fs::path &f : extracted->files)
                members.push_back(clean_member(fs_utils::path_to_utf8(fs::relative(f, extracted->directory, ec))));
        } else {
            members.push_back(file); // one file: where the map says, else the game's rePatch
        }
        const bool folders = has_folders(members);
        std::set<std::string> taken; // the card does not tell upper from lower case
        for (size_t i = 0; i < members.size(); ++i) {
            const std::string rel = destination(entry, members[i], title_id, folders);
            if (rel.empty() || !taken.insert(lower(rel)).second)
                continue;
            if (extracted) {
                files.emplace_back(rel, [&ec, from = extracted->files[i]](const std::string &target) {
                    fs::rename(from, target, ec);
                    return !ec || fs::copy_file(from, target, fs::copy_options::overwrite_existing, ec);
                });
            } else if (zip.archive.m_zip_mode == MZ_ZIP_MODE_READING) {
                files.emplace_back(rel, [&zip, i](const std::string &target) {
                    return mz_zip_reader_extract_to_file(&zip.archive, static_cast<mz_uint>(i), target.c_str(), 0) != 0;
                });
            } else {
                files.emplace_back(rel, copy(download));
            }
        }
        if (files.empty()) {
            error = "The download has no files for this game.";
            return false;
        }
    }

    // A newer release goes on in place of the one installed, now that it is here
    if (!remove(title_id, entry.id, error))
        return false;

    // Written down before the first file is (without its version), so whatever stops this, all of it comes off again
    const std::string ledger_path = m_state_dir + "installed.yml";
    Ledger ledger = read_ledger(ledger_path);
    const bool plugin_there = plugin && std::any_of(ledger.begin(), ledger.end(), [&](const auto &game) {
        return std::any_of(game.second.begin(), game.second.end(), [&](const auto &patch) { return patch.second.plugin == done.plugin; });
    });
    for (const auto &[rel, write] : files) {
        if (!plugin)
            done.files.push_back(rel);
        if (!plugin_there && fs::exists(m_vita_dir + rel, ec)) // the player's own (another game's patch may have put a plugin there)
            done.backups.push_back(rel);
    }
    const std::string tai_line = "ux0:tai/" + file;
    if (plugin) {
        bool line_added = false;
        const std::string config = tai_config_in_use(m_vita_dir);
        add_tai_line(m_vita_dir + config, title_id, tai_line, false, done.tai_section_added, line_added);
        if (line_added) { // else the player had it there already
            done.tai_config = config;
            done.tai_line = tai_line;
        }
    }
    ledger[title_id][entry.id] = done;
    bool ok = write_ledger(ledger_path, ledger);
    if (!ok)
        error = "patches/installed.yml could not be written.";
    for (size_t i = 0; ok && i < files.size(); ++i) {
        const auto &[rel, write] = files[i];
        set_progress(static_cast<float>(i) / static_cast<float>(files.size()), label);
        const std::string target = m_vita_dir + rel;
        fs::create_directories(fs::path(target).parent_path(), ec);
        if (std::find(done.backups.begin(), done.backups.end(), rel) != done.backups.end()) {
            const fs::path backup = backup_path(title_id, entry.id, rel);
            fs::create_directories(backup.parent_path(), ec);
            fs::rename(target, backup, ec);
            if (ec) {
                error = "A file of the game's folder could not be moved aside: " + rel;
                ok = false;
                break;
            }
        }
        ec.clear();
        ok = write(target);
        if (!ok)
            error = "Could not write " + rel;
    }
    if (ok && !done.tai_config.empty()) {
        bool section_added = false, line_added = false;
        ok = add_tai_line(m_vita_dir + done.tai_config, title_id, tai_line, true, section_added, line_added);
        if (!ok)
            error = "tai/config.txt could not be written.";
    }
    if (ok) {
        done.version = entry.version;
        ledger[title_id][entry.id] = done;
        ok = write_ledger(ledger_path, ledger);
        if (!ok)
            error = "patches/installed.yml could not be written.";
    }
    if (!ok) {
        std::string ignored;
        remove(title_id, entry.id, ignored);
        return false;
    }
    LOG_INFO("Patches: {} is on {} ({} files{})", entry.id, title_id, done.files.size(), done.plugin.empty() ? "" : ", plugin " + done.plugin);
    return true;
}

bool PatchWorker::remove(const std::string &title_id, const std::string &patch_id, std::string &error) {
    Ledger ledger = read_ledger(m_state_dir + "installed.yml");
    const auto game = ledger.find(title_id);
    if (game == ledger.end() || !game->second.contains(patch_id))
        return true;
    const Installed in = game->second[patch_id];
    std::error_code ec;
    // A file of the player's that was never moved aside (an install that stopped before it) is still theirs
    const auto untouched = [&](const std::string &rel) {
        return std::find(in.backups.begin(), in.backups.end(), rel) != in.backups.end() && !fs::exists(backup_path(title_id, patch_id, rel), ec);
    };
    for (const std::string &rel : in.files) {
        if (untouched(rel))
            continue;
        fs::remove(fs::path(m_vita_dir) / rel, ec);
        prune(m_vita_dir, rel);
    }
    game->second.erase(patch_id);
    // The plugin, once no game's patch has it (the player's own copy, if it covered one, comes back)
    const bool plugin_used = !in.plugin.empty() && std::any_of(ledger.begin(), ledger.end(), [&](const auto &g) {
        return std::any_of(g.second.begin(), g.second.end(), [&](const auto &p) { return p.second.plugin == in.plugin; });
    });
    if (!in.plugin.empty() && !plugin_used && !untouched(in.plugin))
        fs::remove(fs::path(m_vita_dir) / in.plugin, ec);
    for (const std::string &rel : in.backups) {
        if (untouched(rel) || (plugin_used && rel == in.plugin))
            continue; // another game's patch still has a plugin: the player's copy stays kept
        const fs::path backup = backup_path(title_id, patch_id, rel);
        fs::create_directories((fs::path(m_vita_dir) / rel).parent_path(), ec);
        fs::rename(backup, fs::path(m_vita_dir) / rel, ec);
        if (ec)
            LOG_WARN("Patches: {} could not be put back ({})", rel, ec.message());
    }
    if (!plugin_used)
        fs_utils::remove_path(fs::path(m_state_dir) / "backup" / title_id / patch_id, ec);
    if (!in.tai_config.empty() && !remove_tai_line(m_vita_dir + in.tai_config, title_id, in.tai_line, in.tai_section_added)) {
        error = "tai/config.txt could not be written.";
        return false;
    }
    if (!write_ledger(m_state_dir + "installed.yml", ledger)) {
        error = "patches/installed.yml could not be written.";
        return false;
    }
    LOG_INFO("Patches: {} is off {}", patch_id, title_id);
    return true;
}

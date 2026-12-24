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

// SteamGridDB: a game's square artwork and icons, for its bubble and its HOME
// menu shortcut. From NaGaa95's Vita3K-nx (switch-launcher/source/griddb.cpp,
// GPL-2.0): its search, its API queries and its JSON reading, over this
// build's own HTTPS (switch_download) instead of curl.

#include "switch_griddb.h"

#include <utility>
#include "switch_download.h"

#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unordered_set>

namespace {

static std::string url_encode(const std::string &s) {
  static const char *hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') o += (char)c;
    else { o += '%'; o += hex[c >> 4]; o += hex[c & 15]; }
  }
  return o;
}

static void append_utf8(std::string &output, unsigned codepoint) {
  if (codepoint <= 0x7f) output += (char)codepoint;
  else if (codepoint <= 0x7ff) {
    output += (char)(0xc0 | (codepoint >> 6));
    output += (char)(0x80 | (codepoint & 0x3f));
  } else if (codepoint <= 0xffff) {
    output += (char)(0xe0 | (codepoint >> 12));
    output += (char)(0x80 | ((codepoint >> 6) & 0x3f));
    output += (char)(0x80 | (codepoint & 0x3f));
  } else if (codepoint <= 0x10ffff) {
    output += (char)(0xf0 | (codepoint >> 18));
    output += (char)(0x80 | ((codepoint >> 12) & 0x3f));
    output += (char)(0x80 | ((codepoint >> 6) & 0x3f));
    output += (char)(0x80 | (codepoint & 0x3f));
  }
}

static int hex_digit(char value) {
  if (value >= '0' && value <= '9') return value - '0';
  if (value >= 'a' && value <= 'f') return value - 'a' + 10;
  if (value >= 'A' && value <= 'F') return value - 'A' + 10;
  return -1;
}

static bool parse_json_string(const std::string &json, size_t position, std::string &output) {
  if (position >= json.size() || json[position] != '"') return false;
  std::string parsed;
  for (size_t index = position + 1; index < json.size(); ++index) {
    unsigned char value = (unsigned char)json[index];
    if (value == '"') { output.swap(parsed); return true; }
    if (value != '\\') { parsed += (char)value; continue; }
    if (++index >= json.size()) return false;
    char escaped = json[index];
    if (escaped == '"' || escaped == '\\' || escaped == '/') parsed += escaped;
    else if (escaped == 'b') parsed += '\b';
    else if (escaped == 'f') parsed += '\f';
    else if (escaped == 'n') parsed += '\n';
    else if (escaped == 'r') parsed += '\r';
    else if (escaped == 't') parsed += '\t';
    else if (escaped == 'u') {
      if (index + 4 >= json.size()) return false;
      unsigned codepoint = 0;
      for (int digit = 0; digit < 4; ++digit) {
        int part = hex_digit(json[++index]);
        if (part < 0) return false;
        codepoint = (codepoint << 4) | (unsigned)part;
      }
      if (codepoint >= 0xd800 && codepoint <= 0xdbff && index + 6 < json.size() &&
          json[index + 1] == '\\' && json[index + 2] == 'u') {
        unsigned low = 0;
        bool valid = true;
        for (int digit = 0; digit < 4; ++digit) {
          int part = hex_digit(json[index + 3 + digit]);
          if (part < 0) { valid = false; break; }
          low = (low << 4) | (unsigned)part;
        }
        if (valid && low >= 0xdc00 && low <= 0xdfff) {
          codepoint = 0x10000 + ((codepoint - 0xd800) << 10) + (low - 0xdc00);
          index += 6;
        }
      }
      append_utf8(parsed, codepoint);
    } else return false;
  }
  return false;
}

static std::vector<std::string> json_data_objects(const std::string &json, bool *complete = nullptr) {
  if (complete) *complete = false;
  std::vector<std::string> objects;
  size_t data = json.find("\"data\"");
  if (data == std::string::npos) return objects;
  size_t array = json.find('[', data + 6);
  if (array == std::string::npos) return objects;
  bool quoted = false, escaped = false;
  int depth = 0;
  size_t start = std::string::npos;
  for (size_t index = array + 1; index < json.size(); ++index) {
    char value = json[index];
    if (quoted) {
      if (escaped) escaped = false;
      else if (value == '\\') escaped = true;
      else if (value == '"') quoted = false;
      continue;
    }
    if (value == '"') { quoted = true; continue; }
    if (value == '{') {
      if (depth++ == 0) start = index;
    } else if (value == '}' && depth > 0) {
      if (--depth == 0 && start != std::string::npos) {
        objects.emplace_back(json.substr(start, index - start + 1));
        start = std::string::npos;
      }
    } else if (value == ']' && depth == 0) {
      if (complete) *complete = true;
      break;
    }
  }
  return objects;
}

static size_t json_field_value(const std::string &object, const char *field) {
  std::string key = std::string("\"") + field + "\"";
  size_t position = object.find(key);
  if (position == std::string::npos) return position;
  position = object.find(':', position + key.size());
  if (position == std::string::npos) return position;
  do { ++position; } while (position < object.size() && isspace((unsigned char)object[position]));
  return position;
}

static bool json_object_string(const std::string &object, const char *field, std::string &output) {
  size_t position = json_field_value(object, field);
  return position != std::string::npos && parse_json_string(object, position, output);
}

static bool json_object_number(const std::string &object, const char *field, long &output) {
  size_t position = json_field_value(object, field);
  if (position == std::string::npos) return false;
  char *end = nullptr;
  long value = strtol(object.c_str() + position, &end, 10);
  if (end == object.c_str() + position) return false;
  output = value;
  return true;
}

int status_error(int code) {
    if (code == 401 || code == 403)
        return GRIDDB_NO_KEY;
    if (code == 404)
        return GRIDDB_NOT_FOUND;
    if (code < 200 || code >= 300)
        return GRIDDB_ERROR;
    return GRIDDB_OK;
}

// A GET with the key; GRIDDB_OK and the body, or why not.
int get(const std::string &url, const std::string &key, std::string &out) {
    std::vector<uint8_t> body;
    int status = 0;
    std::string error;
    if (!switch_download::https_request(url, { "Authorization: Bearer " + key }, true, body, status, {}, error))
        return GRIDDB_NO_NET;
    out.assign(body.begin(), body.end());
    return status_error(status);
}

} // namespace

int griddb_search(const std::string &key, const std::string &title, std::vector<GridDbGame> &results) {
    results.clear();
    if (key.empty())
        return GRIDDB_NO_KEY;
    std::string response;
    const int error = get("https://www.steamgriddb.com/api/v2/search/autocomplete/" + url_encode(title), key, response);
    if (error)
        return error;
    std::unordered_set<long> seen;
    for (const auto &object : json_data_objects(response)) {
        long id = 0;
        std::string name;
        if (!json_object_number(object, "id", id) || id <= 0 || !json_object_string(object, "name", name) || name.empty()
            || !seen.insert(id).second)
            continue;
        long released = 0; // Unix time
        json_object_number(object, "release_date", released);
        results.push_back({ id, std::move(name), released > 0 ? 1970 + static_cast<int>(released / 31556952) : 0 });
        if (results.size() >= 16)
            break;
    }
    return results.empty() ? GRIDDB_NOT_FOUND : GRIDDB_OK;
}

// Square grids first (they fill a bubble), then icons; no animations, no
// nsfw or humour entries, the best scored first.
int griddb_icon_choices(const std::string &key, long game, std::vector<GridDbArtwork> &out) {
    out.clear();
    if (key.empty())
        return GRIDDB_NO_KEY;
    std::unordered_set<std::string> seen;
    int last_error = GRIDDB_NOT_FOUND;
    char url[384];
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 0)
            std::snprintf(url, sizeof(url),
                "https://www.steamgriddb.com/api/v2/grids/game/%ld?dimensions=1024x1024,512x512&types=static"
                "&mimes=image/png,image/jpeg&nsfw=false&humor=false",
                game);
        else
            std::snprintf(url, sizeof(url),
                "https://www.steamgriddb.com/api/v2/icons/game/%ld?types=static&mimes=image/png&nsfw=false&humor=false", game);
        std::string response;
        const int error = get(url, key, response);
        if (error) {
            if (error == GRIDDB_NO_KEY || error == GRIDDB_NO_NET)
                return error;
            last_error = error;
            continue;
        }
        for (const auto &object : json_data_objects(response)) {
            GridDbArtwork art;
            if (!json_object_string(object, "url", art.url) || art.url.empty() || !seen.insert(art.url).second)
                continue;
            if (!json_object_string(object, "thumb", art.thumbnail) || art.thumbnail.empty())
                art.thumbnail = art.url;
            out.push_back(std::move(art));
            if (out.size() >= 48)
                return GRIDDB_OK;
        }
    }
    return out.empty() ? last_error : GRIDDB_OK;
}

// The first picture of the given kinds for a game, found by its Steam app ID and by
// name (and year): each kind is an endpoint (grids, icons) and its query.
static int griddb_first_art(const std::string &key, long steam_app, const std::string &name, int year,
    const std::vector<std::pair<std::string, std::string>> &kinds, std::string &url) {
    url.clear();
    if (key.empty())
        return GRIDDB_NO_KEY;
    long game_id = 0;
    if (!name.empty()) {
        std::vector<GridDbGame> games;
        const int error = griddb_search(key, name, games);
        if (error == GRIDDB_NO_KEY || error == GRIDDB_NO_NET)
            return error;
        if (!games.empty()) {
            // The one from that year, else the first (the best match).
            const GridDbGame *pick = &games.front();
            for (const GridDbGame &game : games)
                if (year > 0 && game.year > 0 && std::abs(game.year - year) <= 1) {
                    pick = &game;
                    break;
                }
            game_id = pick->id;
        }
    }
    std::vector<std::string> lookups;
    for (const auto &[endpoint, query] : kinds) {
        if (steam_app > 0)
            lookups.push_back("https://www.steamgriddb.com/api/v2/" + endpoint + "/steam/" + std::to_string(steam_app) + query);
        if (game_id > 0)
            lookups.push_back("https://www.steamgriddb.com/api/v2/" + endpoint + "/game/" + std::to_string(game_id) + query);
    }
    int last_error = GRIDDB_NOT_FOUND;
    for (const std::string &lookup : lookups) {
        std::string response;
        const int error = get(lookup, key, response);
        if (error == GRIDDB_NO_KEY || error == GRIDDB_NO_NET)
            return error;
        if (error) {
            last_error = error;
            continue;
        }
        for (const auto &object : json_data_objects(response))
            if (json_object_string(object, "url", url) && !url.empty())
                return GRIDDB_OK;
    }
    return last_error;
}

int griddb_wide_art(const std::string &key, long steam_app, const std::string &name, int year, std::string &url) {
    return griddb_first_art(key, steam_app, name, year,
        { { "grids", "?dimensions=920x430,460x215&types=static&mimes=image/jpeg,image/png&nsfw=false&humor=false" } }, url);
}

int griddb_square_art(const std::string &key, long steam_app, const std::string &name, int year, std::string &url) {
    // Square grids (they fill an icon), then icons.
    return griddb_first_art(key, steam_app, name, year,
        { { "grids", "?dimensions=512x512,1024x1024&types=static&mimes=image/jpeg,image/png&nsfw=false&humor=false" },
            { "icons", "?types=static&mimes=image/png&nsfw=false&humor=false" } },
        url);
}

bool griddb_download(const std::string &url, const std::string &path) {
    std::vector<uint8_t> data;
    std::string error;
    if (url.empty() || !switch_download::https_get(url, data, {}, error, 12u * 1024 * 1024) || data.size() < 64)
        return false;
    const bool png = data[0] == 0x89 && data[1] == 'P' && data[2] == 'N' && data[3] == 'G';
    const bool jpg = data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF;
    if (!png && !jpg)
        return false;
    const std::string part = path + ".part";
    FILE *f = std::fopen(part.c_str(), "wb");
    bool ok = f && std::fwrite(data.data(), 1, data.size(), f) == data.size();
    if (f)
        ok = std::fclose(f) == 0 && ok;
    if (ok) {
        std::remove(path.c_str());
        ok = std::rename(part.c_str(), path.c_str()) == 0;
    }
    if (!ok)
        std::remove(part.c_str());
    return ok;
}

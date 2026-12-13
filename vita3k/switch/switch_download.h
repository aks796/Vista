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

// Downloads for the home screen: a file over HTTPS, and Sony's shader compiler
// (libshacccg.suprx) as the PIB Configuration Tool's release carries it.

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace switch_download {

// Ends every request now running (their sockets are shut) and refuses new ones until
// allow_all: for the home screen's close, which waits for its workers.
void cancel_all();
void allow_all();

// Bytes so far and the whole (0 while unknown); false stops the download.
using Progress = std::function<bool(uint64_t done, uint64_t total)>;

// GET over HTTPS (http:// too), following redirects. The server's certificate
// is not checked (there is no CA store here), so the caller trusts only what
// it can check itself: a download's pinned SHA-256.
bool https_get(const std::string &url, std::vector<uint8_t> &body, const Progress &progress, std::string &error,
    size_t max_bytes = 32u * 1024 * 1024);
// The same from a server whose certificate is checked (switch_roots.h: GitHub's): for a list
// that says itself what to download, with the checksums.
bool https_get_verified(const std::string &url, std::vector<uint8_t> &body, const Progress &progress, std::string &error,
    size_t max_bytes);
// https_get with extra request headers ("Name: value"). With `any_status`,
// every answer is returned with its status (not only 200).
bool https_request(const std::string &url, const std::vector<std::string> &headers, bool any_status, std::vector<uint8_t> &body,
    int &status, const Progress &progress, std::string &error, size_t max_bytes = 8u * 1024 * 1024);

// A big file straight to `path` on the card (through path.part), checked
// against its size and SHA-256 (either may be left out: 0 / empty).
bool https_download_file(const std::string &url, const std::string &path, uint64_t expected_size, const std::string &sha256,
    const Progress &progress, std::string &error);

// The PIB Configuration Tool 1.10 by SonicMastr: its eboot.bin holds the
// shader compiler. The release and both files are pinned by their SHA-256.
constexpr const char *SHADER_COMPILER_URL = "https://github.com/SonicMastr/PIB-Configuration-Tool/releases/download/1.10/PIBConfig.vpk";
constexpr const char *SHADER_COMPILER_SOURCE = "PIB Configuration Tool 1.10";
constexpr uint64_t SHADER_COMPILER_VPK_SIZE = 2011113;
constexpr const char *SHADER_COMPILER_VPK_SHA256 = "b280d4ccc154d024d7f4434f96cd9290d50481535c1056ff151553a0ea5d7611";
constexpr const char *SHADER_COMPILER_SHA256 = "0c58b5d3e1cc47d9837b8c59ab6f3c299bfe7adf55a83f547d553f9fbb776552";

std::string sha256_hex(const uint8_t *data, size_t size);

// The compiler out of the tool's .vpk (checked against its SHA-256 first).
bool extract_shader_compiler(const std::vector<uint8_t> &vpk, std::vector<uint8_t> &module, std::string &error);

} // namespace switch_download

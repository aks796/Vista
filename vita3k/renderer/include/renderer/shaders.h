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

#include <set>

#include <util/fs.h>
#include <util/hash.h>

#include <cstdint>
#include <string>
#include <vector>

namespace shader {
struct Hints;
}

struct SceGxmProgram;
struct FeatureState;

namespace renderer {

struct ShadersHash;
struct State;

// Shaders.
bool get_shaders_cache_hashs(State &renderer);
bool load_prepared_shaders(State &renderer, const std::string &signature);
bool load_partial_prepared_shaders(State &renderer, const std::string &signature);
void save_prepared_shaders(State &renderer, const std::string &signature);
void save_partial_prepared_shaders(State &renderer, const std::string &signature, const std::set<Sha256Hash> &shaders);
// Removes what preparation made for this game (prepared-vk.dat and the translations it
// lists), for a game whose preparation is turned off; returns the removed shaders.
std::set<Sha256Hash> drop_prepared_shaders(State &renderer);
void save_shaders_cache_hashs(State &renderer, std::vector<ShadersHash> &shaders_cache_hashs);
std::string load_glsl_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump);
std::vector<uint32_t> load_spirv_shader(const SceGxmProgram &program, const Sha256Hash &hash, const FeatureState &features, bool is_vulkan, const shader::Hints &hints, bool maskupdate, const fs::path &shader_cache_path, const fs::path &shader_log_path, const std::string &shader_version, bool shader_cache, bool shader_debug_dump, bool lookup_cache = true);
std::string pre_load_shader_glsl(const fs::path &shader_path);
std::vector<uint32_t> pre_load_shader_spirv(const fs::path &shader_path);

} // namespace renderer

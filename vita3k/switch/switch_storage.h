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

// Switch32 USB (libusbhsfs + UASP + FAT/exFAT/NTFS) and read-only SMB2/3
// (libsmb2) storage backend, plus persistent share and Library scan-folder
// configuration (sdmc:/switch/vista/storage.ini).
//
// Derived in part from NaGaa95's Vita3K-nx, Dolphin-NX, and Cemu-NX storage
// backends, built on DarkMatterCore/ITotalJustice's libusbhsfs, Tuxera's
// ntfs-3g (devkitPro Switch port), and Ronnie Sahlberg/ITotalJustice's libsmb2.

#pragma once

#include <atomic>
#include <cstdint>
#include <string>
#include <vector>

namespace switch_storage {

struct SmbShare {
    // Stable devoptab suffix: ASCII [a-zA-Z0-9_], max 16 chars -> "vsmb_<id>:/".
    std::string id;
    std::string name;
    std::string server;
    std::string share;
    std::string path;
    std::string user;
    std::string password;
    std::string password_sealed; // as read, when another console saved it and it can't be opened here
    std::string domain;
    bool auto_mount = true;
};

struct UsbVolume {
    std::string id;          // Stable volume identity across umsN: renumbering
    std::string physical_id; // Physical USB device identity
    std::string path;        // Devoptab root with trailing slash (e.g. "ums0:/")
    std::string mount_alias; // e.g. "ums0:"
    std::string label;       // Friendly device name (e.g. "SanDisk Ultra")
    std::string fs_name;     // "FAT32", "exFAT", "NTFS", etc.
    uint64_t capacity = 0;
};

enum class SmbState {
    Disconnected,
    Connecting,
    Connected,
    Failed,
};

enum class ScanSource {
    Sd,
    Usb,
    Smb,
};

struct ScanFolder {
    ScanSource source = ScanSource::Sd;
    std::string target_id; // empty for Sd; UsbVolume::id for Usb; SmbShare::id for Smb
    std::string rel_path;  // share/drive-relative path without leading or trailing slash
    std::string label;     // friendly breadcrumb cached for display when offline
};

struct Config {
    std::vector<SmbShare> smb_shares;
    std::vector<ScanFolder> scan_folders;
};

using UsbChangeCallback = void (*)(void *user_data);

// Lifecycle: init() starts USB host monitoring and loads storage.ini.
// shutdown() unmounts all SMB devoptabs and exits libusbhsfs cleanly before
// launching a game or restarting Vista.
bool init(std::string *error = nullptr);
void shutdown();

// Path helpers (safe to call even when storage is not initialized).
bool is_usb_path(const std::string &path);
bool is_smb_path(const std::string &path);
bool is_external_path(const std::string &path);
// Friendly source tag for Library subtitles (e.g. "USB · SanDisk Ultra",
// "SMB · PC · VitaGames"), or empty for SD card paths.
std::string source_badge_for_path(const std::string &path);

// USB drives (read-only mount with FAT12/16/32, exFAT, and NTFS support).
void set_usb_change_callback(UsbChangeCallback callback, void *user_data = nullptr);
uint64_t usb_generation();
std::vector<UsbVolume> list_usb_volumes();
std::string resolve_usb_path(const std::string &volume_id);
bool eject_usb(const std::string &volume_id, std::string *error = nullptr);

// SMB2/3 shares (mounted read-only as "vsmb_<id>:/" via thread-safe devoptab).
std::string make_smb_id(const std::string &hint, const std::vector<SmbShare> &existing);
std::string smb_display_name(const SmbShare &share);
std::string smb_root_path(const std::string &id);
std::string smb_browse_path(const SmbShare &share);
bool mount_smb(const SmbShare &share, std::string *error = nullptr, const std::atomic_bool *cancel = nullptr);
bool unmount_smb(const std::string &id, std::string *error = nullptr);
bool is_smb_mounted(const std::string &id);
SmbState smb_state(const std::string &id, std::string *last_error = nullptr);
// Shares whose connection has dropped (they stay listed as Failed until mounted
// again). With ping, idle ones are asked first. Also closes the connections of
// unmounted shares, which can wait on the network: not for the UI thread.
std::vector<std::string> lost_smb_shares(bool ping);

// Persistent configuration (sdmc:/switch/vista/storage.ini).
Config get_config();
bool save_config(const Config &config);

// Scan folders: resolve all currently mounted user-added folders (SD, plugged-in
// USB volumes matched by stable volume ID, connected SMB shares).
std::vector<std::string> resolved_scan_folders();
std::string resolve_scan_folder(const ScanFolder &folder);
bool make_scan_folder(const std::string &devoptab_path, ScanFolder &out);
bool is_custom_scan_folder(const std::string &devoptab_path);
bool add_scan_folder(const std::string &devoptab_path);
bool remove_scan_folder(const std::string &devoptab_path);
bool remove_scan_folder_index(size_t index);

} // namespace switch_storage

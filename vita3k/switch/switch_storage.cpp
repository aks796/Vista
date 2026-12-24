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
// (libsmb2) storage backend. Derived in part from NaGaa95's Vita3K-nx,
// Dolphin-NX, and Cemu-NX storage code.

#include "switch_storage.h"

#include <switch.h>
#include <usbhsfs.h>

// clang-format off
#include <smb2/smb2.h>
#include <smb2/libsmb2.h>
// clang-format on

#include <openssl/evp.h>
#include <openssl/sha.h>

#include <sys/iosupport.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <sys/statvfs.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <type_traits>
#include <unordered_map>
#include <utility>

#ifndef VITA3K_SWITCH_SD_DIR
#define VITA3K_SWITCH_SD_DIR "sdmc:/switch/vista/"
#endif

namespace switch_storage {
namespace {

constexpr const char *STORAGE_CONFIG_PATH = VITA3K_SWITCH_SD_DIR "storage.ini";
constexpr const char *STORAGE_CONFIG_TMP = VITA3K_SWITCH_SD_DIR "storage.ini.tmp";
constexpr const char *SMB_DEVICE_PREFIX = "vsmb_";

constexpr size_t SMB_READ_AHEAD_MIN_BYTES = 64 * 1024;
constexpr size_t SMB_READ_AHEAD_MAX_BYTES = 1024 * 1024;
constexpr size_t SMB_READ_AHEAD_BUDGET = 16 * 1024 * 1024;
constexpr auto SMB_DIR_CACHE_TTL = std::chrono::seconds(5);
constexpr size_t SMB_DIR_CACHE_LIMIT = 64;
constexpr size_t SMB_DIR_ENTRY_LIMIT = 4096;
constexpr uint64_t MAX_FILE_POSITION = static_cast<uint64_t>(std::numeric_limits<off_t>::max());

static_assert(std::numeric_limits<off_t>::is_signed && sizeof(off_t) == 8,
    "Switch32 SMB devoptab requires signed 64-bit off_t for >2 GiB packages");

struct SmbMount;
struct SmbDevice;

struct CachedEntry {
    std::string name;
    struct stat info{};
};

struct CachedDirectory {
    std::vector<CachedEntry> entries;
    std::chrono::steady_clock::time_point expires;
    bool complete = false;
};

struct SmbFile {
    std::shared_ptr<SmbMount> *lifetime = nullptr;
    SmbMount *mount = nullptr;
    smb2fh *handle = nullptr;
    uint8_t *read_ahead = nullptr;
    size_t read_ahead_capacity = 0;
    size_t read_ahead_offset = 0;
    size_t read_ahead_size = 0;
    size_t read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
    uint64_t position = 0;
    char path[PATH_MAX]{}; // on the share, to open it again
};

struct SmbDir {
    std::shared_ptr<SmbMount> *lifetime = nullptr;
    SmbMount *mount = nullptr;
    smb2dir *handle = nullptr;
    std::vector<CachedEntry> *entries = nullptr;
    size_t entry_index = 0;
    bool from_cache = false;
    bool complete = false;
    // More entries than SMB_DIR_ENTRY_LIMIT: the listing is not cached as complete
    bool truncated = false;
    char path[PATH_MAX]{};
};

// libsmb2 keeps its contexts in one unguarded list.
std::mutex s_smb_context_mutex;

struct SmbMount {
    SmbShare config;
    SmbDevice *device = nullptr;
    smb2_context *context = nullptr;
    bool connected = false;
    std::atomic_bool retired{ false };
    std::atomic_bool lost{ false }; // the connection dropped: nothing more is sent on it
    std::atomic<SmbState> state{ SmbState::Disconnected };
    std::string last_error;
    std::mutex io_mutex;
    size_t read_ahead_bytes = 0;
    std::unordered_map<std::string, CachedDirectory> dir_cache;

    ~SmbMount() {
        if (!context)
            return;
        if (connected && !lost.load(std::memory_order_acquire))
            smb2_disconnect_share(context);
        std::lock_guard lock(s_smb_context_mutex);
        smb2_destroy_context(context);
    }
};

// Newlib may dispatch a callback with deviceData before RemoveDevice completes.
// Keep SmbDevice records at stable addresses and tombstone their shared_ptr on
// unmount; each remount creates a fresh record so stale callbacks never touch
// the new connection.
struct SmbDevice {
    std::string device_name;
    std::string root_path;
    devoptab_t devoptab{};
    std::shared_ptr<SmbMount> mount;
};

struct SmbStatusRecord {
    SmbState state = SmbState::Disconnected;
    std::string error;
};

std::mutex s_mount_mutex;
std::vector<std::shared_ptr<SmbMount>> s_smb_mounts;
std::vector<std::unique_ptr<SmbDevice>> s_smb_devices;
std::vector<std::shared_ptr<SmbMount>> s_smb_closing; // unmounted, their connection still to close
std::unordered_map<std::string, SmbStatusRecord> s_smb_status;
bool s_usb_initialized = false;
bool s_shutdown_in_progress = false;

std::atomic<uint64_t> s_usb_generation{ 0 };
std::mutex s_usb_mutex;
std::vector<UsbHsFsDevice> s_usb_devices;

std::mutex s_usb_callback_mutex;
UsbChangeCallback s_usb_callback = nullptr;
void *s_usb_callback_data = nullptr;

std::mutex s_config_mutex;
Config s_config;
bool s_config_loaded = false;

void clear_error(std::string *error) {
    if (error)
        error->clear();
}

void set_errno(_reent *r, int err) {
    if (r)
        r->_errno = err;
}

int fail(_reent *r, int err) {
    set_errno(r, err > 0 ? err : EIO);
    return -1;
}

void succeed(_reent *r) {
    set_errno(r, 0);
}

// With the I/O mutex held: whether a request can be sent. Clears the last server
// status, so that smb_error() sees this request's only.
bool smb_begin(SmbMount &mount) {
    if (mount.lost.load(std::memory_order_acquire))
        return false;
    smb2_set_error(mount.context, "");
    return true;
}

void mark_smb_lost(SmbMount &mount) {
    mount.lost.store(true, std::memory_order_release);
    mount.state.store(SmbState::Failed, std::memory_order_release);
}

// With the I/O mutex held: the errno of a request that failed (res < 0, or no
// handle: res = 0), noting when it failed because the connection dropped.
int smb_error(SmbMount &mount, int res, int fallback = EIO) {
    const uint32_t nt = static_cast<uint32_t>(smb2_get_nterror(mount.context));
    int err = res < 0 ? -res : fallback;
    if (nt != 0) {
        const int mapped = nterror_to_errno(nt);
        if (mapped > 0)
            err = mapped;
    }
    bool lost = err == ETIMEDOUT || err == ENETRESET || err == EPIPE || err == ECONNRESET || err == ECONNABORTED
        || err == ENOTCONN || nt == SMB2_STATUS_USER_SESSION_DELETED;
    // No answer from the server: libsmb2 gives -1 or no handle when the socket
    // fails. An echo tells that from a problem of its own.
    if (!lost && nt == 0 && (res == -1 || res == 0))
        lost = smb2_echo(mount.context) < 0;
    if (lost) {
        mark_smb_lost(mount);
        return ENOTCONN;
    }
    return err;
}

bool ascii_iequals(const std::string &a, const std::string &b) {
    if (a.size() != b.size())
        return false;
    for (size_t i = 0; i < a.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i])))
            return false;
    }
    return true;
}

std::string clean_rel_path(std::string path) {
    std::replace(path.begin(), path.end(), '\\', '/');
    while (!path.empty() && path.front() == '/')
        path.erase(path.begin());
    while (!path.empty() && path.back() == '/')
        path.pop_back();
    std::string out;
    out.reserve(path.size());
    bool prev_slash = false;
    for (char c : path) {
        if (c == '/') {
            if (prev_slash)
                continue;
            prev_slash = true;
        } else {
            prev_slash = false;
        }
        out.push_back(c);
    }
    return out;
}

std::string sanitize_ini_value(std::string value) {
    value.erase(std::remove_if(value.begin(), value.end(), [](char c) { return c == '\r' || c == '\n'; }), value.end());
    return value;
}

std::string trim_copy(std::string s) {
    size_t start = 0;
    while (start < s.size() && std::isspace(static_cast<unsigned char>(s[start])))
        ++start;
    size_t end = s.size();
    while (end > start && std::isspace(static_cast<unsigned char>(s[end - 1])))
        --end;
    return s.substr(start, end - start);
}

bool valid_id(const std::string &id) {
    if (id.empty() || id.size() > 16)
        return false;
    return std::all_of(id.begin(), id.end(), [](unsigned char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_';
    });
}

std::string device_name_for_id(const std::string &id) {
    return valid_id(id) ? std::string(SMB_DEVICE_PREFIX) + id : std::string{};
}

void set_smb_status(const std::string &id, SmbState state, const std::string &error = {}) {
    std::lock_guard lock(s_mount_mutex);
    s_smb_status[id] = { state, error };
}

template <typename Dst, typename Src>
bool checked_assign(Dst &dst, Src src) {
    static_assert(std::is_integral_v<Dst> && std::is_integral_v<Src>);
    if constexpr (std::is_signed_v<Src>) {
        if (src < 0) {
            if constexpr (!std::is_signed_v<Dst>)
                return false;
            else if (static_cast<intmax_t>(src) < static_cast<intmax_t>(std::numeric_limits<Dst>::min()))
                return false;
        } else if (static_cast<uintmax_t>(src) > static_cast<uintmax_t>(std::numeric_limits<Dst>::max())) {
            return false;
        }
    } else if (static_cast<uintmax_t>(src) > static_cast<uintmax_t>(std::numeric_limits<Dst>::max())) {
        return false;
    }
    dst = static_cast<Dst>(src);
    return true;
}

int normalize_smb_path(const SmbMount *mount, const char *source, char *dst, size_t dst_size) {
    if (!mount || !mount->device || !source || !dst || dst_size == 0)
        return EFAULT;
    const char *colon = std::strchr(source, ':');
    if (!colon)
        return EINVAL;
    const size_t dev_len = static_cast<size_t>(colon - source);
    if (dev_len != mount->device->device_name.size()
        || std::memcmp(source, mount->device->device_name.data(), dev_len) != 0)
        return EXDEV;

    const char *in = colon + 1;
    while (*in == '/' || *in == '\\')
        ++in;

    size_t len = 0;
    bool prev_slash = false;
    for (; *in; ++in) {
        const bool slash = (*in == '/' || *in == '\\');
        if (slash && prev_slash)
            continue;
        prev_slash = slash;
        if (len + 1 >= dst_size)
            return ENAMETOOLONG;
        dst[len++] = slash ? '/' : *in;
    }
    while (len > 0 && dst[len - 1] == '/')
        --len;
    dst[len] = '\0';
    return 0;
}

int fill_stat(struct stat *out, const smb2_stat_64 &in) {
    if (!out)
        return EFAULT;
    if (in.smb2_size > MAX_FILE_POSITION)
        return EOVERFLOW;

    std::memset(out, 0, sizeof(*out));
    switch (in.smb2_type) {
    case SMB2_TYPE_FILE:
        out->st_mode = S_IFREG | 0444;
        break;
    case SMB2_TYPE_DIRECTORY:
        out->st_mode = S_IFDIR | 0555;
        break;
    case SMB2_TYPE_LINK:
        out->st_mode = S_IFLNK | 0555;
        break;
    default:
        out->st_mode = S_IFREG | 0444;
        break;
    }

    const uint64_t id = in.smb2_ino;
    out->st_ino = static_cast<ino_t>(id ^ (id >> 32));
    const uint64_t links = in.smb2_nlink ? in.smb2_nlink : 1;
    out->st_nlink = static_cast<nlink_t>(std::min<uint64_t>(links, std::numeric_limits<nlink_t>::max()));
    if (!checked_assign(out->st_size, in.smb2_size)
        || !checked_assign(out->st_atime, in.smb2_atime)
        || !checked_assign(out->st_mtime, in.smb2_mtime)
        || !checked_assign(out->st_ctime, in.smb2_ctime)
        || !checked_assign(out->st_blksize, 65536)) {
        std::memset(out, 0, sizeof(*out));
        return EOVERFLOW;
    }
    return 0;
}

std::shared_ptr<SmbMount> mount_from(_reent *r) {
    auto *dev = r ? static_cast<SmbDevice *>(r->deviceData) : nullptr;
    if (!dev)
        return {};
    std::lock_guard lock(s_mount_mutex);
    std::shared_ptr<SmbMount> m = dev->mount;
    if (!m || m->retired.load(std::memory_order_acquire))
        return {};
    return m;
}

std::shared_ptr<SmbMount> mount_from(const SmbFile *f) {
    return f && f->lifetime ? *f->lifetime : std::shared_ptr<SmbMount>{};
}

std::shared_ptr<SmbMount> mount_from(const SmbDir *d) {
    return d && d->lifetime ? *d->lifetime : std::shared_ptr<SmbMount>{};
}

bool pin_mount(SmbFile *f, std::shared_ptr<SmbMount> m) {
    f->lifetime = new (std::nothrow) std::shared_ptr<SmbMount>(std::move(m));
    if (!f->lifetime)
        return false;
    f->mount = f->lifetime->get();
    return true;
}

bool pin_mount(SmbDir *d, std::shared_ptr<SmbMount> m) {
    d->lifetime = new (std::nothrow) std::shared_ptr<SmbMount>(std::move(m));
    if (!d->lifetime)
        return false;
    d->mount = d->lifetime->get();
    return true;
}

void release_mount(SmbFile *f) {
    auto *lt = f->lifetime;
    *f = {};
    delete lt;
}

void release_mount(SmbDir *d) {
    auto *lt = d->lifetime;
    *d = {};
    delete lt;
}

bool ensure_read_ahead(SmbFile *f, size_t cap) {
    if (f->read_ahead_capacity >= cap)
        return true;
    const size_t growth = cap - f->read_ahead_capacity;
    if (f->mount->read_ahead_bytes > SMB_READ_AHEAD_BUDGET
        || growth > SMB_READ_AHEAD_BUDGET - f->mount->read_ahead_bytes)
        return false;
    void *mem = std::realloc(f->read_ahead, cap);
    if (!mem)
        return false;
    f->read_ahead = static_cast<uint8_t *>(mem);
    f->mount->read_ahead_bytes += growth;
    f->read_ahead_capacity = cap;
    return true;
}

void release_read_ahead(SmbFile *f) {
    if (!f->read_ahead)
        return;
    std::free(f->read_ahead);
    f->read_ahead = nullptr;
    if (f->mount && f->mount->read_ahead_bytes >= f->read_ahead_capacity)
        f->mount->read_ahead_bytes -= f->read_ahead_capacity;
    else if (f->mount)
        f->mount->read_ahead_bytes = 0;
    f->read_ahead_capacity = 0;
    f->read_ahead_offset = 0;
    f->read_ahead_size = 0;
}

void discard_read_ahead(SmbFile *f) {
    f->read_ahead_offset = 0;
    f->read_ahead_size = 0;
}

int add_file_offset(uint64_t base, off_t disp, uint64_t *out) {
    if (!out)
        return EFAULT;
    if (disp >= 0) {
        const uint64_t pos = static_cast<uint64_t>(disp);
        if (pos > MAX_FILE_POSITION - std::min(base, MAX_FILE_POSITION))
            return EOVERFLOW;
        *out = base + pos;
    } else {
        const uint64_t mag = static_cast<uint64_t>(-(disp + 1)) + 1;
        if (mag > base)
            return EINVAL;
        *out = base - mag;
    }
    if (*out > MAX_FILE_POSITION)
        return EOVERFLOW;
    return 0;
}

// After a dropped connection: opens the file on the share's new one, at its place. The
// worker that keeps the shares connected makes it (lost_smb_shares), mostly within seconds.
bool revive_file(SmbFile *file) {
    using clock = std::chrono::steady_clock;
    const std::shared_ptr<SmbMount> old = mount_from(file);
    const auto until = clock::now() + std::chrono::seconds(30);
    for (int gone = 0; clock::now() < until && gone < 4; svcSleepThread(250'000'000)) {
        std::shared_ptr<SmbMount> fresh;
        {
            std::lock_guard lock(s_mount_mutex);
            if (s_shutdown_in_progress)
                return false;
            const auto it = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
                [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == old->config.id; });
            if (it != s_smb_mounts.end())
                fresh = *it;
            // Disconnected by the player: it doesn't come back.
            gone = !fresh && s_smb_status[old->config.id].state == SmbState::Disconnected ? gone + 1 : 0;
        }
        if (!fresh || fresh == old || fresh->lost.load(std::memory_order_acquire))
            continue;
        {
            std::lock_guard lock(old->io_mutex);
            release_read_ahead(file);
        }
        std::lock_guard lock(fresh->io_mutex);
        if (!smb_begin(*fresh))
            continue;
        smb2fh *const handle = smb2_open(fresh->context, file->path, O_RDONLY);
        if (!handle) {
            if (smb_error(*fresh, 0, ENOENT) == ENOTCONN)
                continue;
            return false;
        }
        uint64_t position = 0;
        smb2_lseek(fresh->context, handle, static_cast<int64_t>(file->position), SEEK_SET, &position);
        file->handle = handle;
        *file->lifetime = fresh;
        file->mount = fresh.get();
        return true;
    }
    return false;
}

// A request on an open file, sent once more when its connection had dropped and is back.
template <typename Request>
auto on_open_file(_reent *r, SmbFile *file, const Request &request) {
    auto result = request();
    if (result < 0 && r && r->_errno == ENOTCONN && revive_file(file))
        result = request();
    return result;
}

// --- Read-only SMB devoptab callbacks ---

int smb_open_cb(_reent *r, void *state, const char *source, int flags, int) {
    auto *file = static_cast<SmbFile *>(state);
    if (!file)
        return fail(r, EFAULT);
    *file = {};

    // Keep SMB shares strictly read-only so Vista can never alter user data.
    if ((flags & O_ACCMODE) != O_RDONLY || (flags & (O_CREAT | O_TRUNC | O_APPEND)) != 0)
        return fail(r, EROFS);

    std::shared_ptr<SmbMount> mount = mount_from(r);
    if (!mount)
        return fail(r, ENODEV);

    const int path_err = normalize_smb_path(mount.get(), source, file->path, sizeof(file->path));
    if (path_err != 0)
        return fail(r, path_err);

    std::lock_guard lock(mount->io_mutex);
    if (!smb_begin(*mount))
        return fail(r, ENOTCONN);
    file->handle = smb2_open(mount->context, file->path, O_RDONLY);
    if (!file->handle)
        return fail(r, smb_error(*mount, 0, ENOENT));

    if (!pin_mount(file, mount)) {
        smb2_close(mount->context, file->handle);
        *file = {};
        return fail(r, ENOMEM);
    }
    succeed(r);
    return 0;
}

int smb_close_cb(_reent *r, void *state) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = mount_from(file);
    if (!file || !mount || !file->handle)
        return fail(r, EBADF);

    int res = 0;
    {
        std::lock_guard lock(mount->io_mutex);
        release_read_ahead(file);
        // On a lost connection the handle goes with the context.
        if (smb_begin(*mount)) {
            res = smb2_close(mount->context, file->handle);
            if (res == -1 && smb2_get_nterror(mount->context) == 0) {
                // The socket failed. smb2_close has freed what its queued request
                // points at, so the context isn't used again, not even for an echo.
                mark_smb_lost(*mount);
                res = -ENOTCONN;
            } else if (res < 0) {
                res = -smb_error(*mount, res);
            }
        }
        release_mount(file);
    }
    if (res < 0)
        return fail(r, -res);
    succeed(r);
    return 0;
}

ssize_t read_file(_reent *r, void *state, char *out, size_t len) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = mount_from(file);
    if (!file || !mount || !file->handle)
        return fail(r, EBADF);
    if (len > static_cast<size_t>(std::numeric_limits<ssize_t>::max()))
        return fail(r, EOVERFLOW);
    if (len != 0 && !out)
        return fail(r, EFAULT);
    if (len == 0) {
        succeed(r);
        return 0;
    }

    std::lock_guard lock(mount->io_mutex);
    const uint32_t max_read = std::max<uint32_t>(1, smb2_get_max_read_size(mount->context));
    size_t total = 0;

    if (file->read_ahead_offset < file->read_ahead_size) {
        const uint64_t avail_pos = MAX_FILE_POSITION - file->position;
        const size_t cached = std::min({ len,
            file->read_ahead_size - file->read_ahead_offset,
            static_cast<size_t>(std::min<uint64_t>(avail_pos, std::numeric_limits<size_t>::max())) });
        if (cached != 0) {
            std::memcpy(out, file->read_ahead + file->read_ahead_offset, cached);
            file->read_ahead_offset += cached;
            file->position += cached;
            total += cached;
        }
        if (file->read_ahead_offset == file->read_ahead_size) {
            discard_read_ahead(file);
            file->read_ahead_window = std::min(file->read_ahead_window * 2, SMB_READ_AHEAD_MAX_BYTES);
        }
    }

    while (total < len) {
        const uint64_t avail_pos = MAX_FILE_POSITION - file->position;
        if (avail_pos == 0) {
            if (total == 0)
                return fail(r, EOVERFLOW);
            break;
        }
        const size_t remaining = len - total;
        const size_t wanted = std::min(file->read_ahead_window, static_cast<size_t>(max_read));
        const bool use_ra = remaining < wanted && ensure_read_ahead(file, wanted);
        const size_t desired = use_ra ? wanted : remaining;
        const uint32_t amount = static_cast<uint32_t>(std::min({ desired,
            static_cast<size_t>(max_read),
            static_cast<size_t>(std::min<uint64_t>(avail_pos, std::numeric_limits<size_t>::max())) }));
        if (amount == 0) {
            if (total == 0)
                return fail(r, EOVERFLOW);
            break;
        }

        uint8_t *dst = use_ra ? file->read_ahead : reinterpret_cast<uint8_t *>(out + total);
        int res = -ENOTCONN;
        if (smb_begin(*mount)) {
            res = smb2_read(mount->context, file->handle, dst, amount);
            if (res < 0)
                res = -smb_error(*mount, res);
        }
        if (res < 0) {
            if (total == 0)
                return fail(r, -res);
            succeed(r);
            return static_cast<ssize_t>(total);
        }
        if (res == 0)
            break;
        if (res > static_cast<int>(amount)) {
            if (total == 0)
                return fail(r, EIO);
            break;
        }

        const size_t got = static_cast<size_t>(res);
        if (use_ra) {
            file->read_ahead_offset = 0;
            file->read_ahead_size = got;
            const size_t copied = std::min(remaining, got);
            std::memcpy(out + total, file->read_ahead, copied);
            file->read_ahead_offset = copied;
            file->position += copied;
            total += copied;
            if (file->read_ahead_offset == file->read_ahead_size) {
                discard_read_ahead(file);
                file->read_ahead_window = std::min(file->read_ahead_window * 2, SMB_READ_AHEAD_MAX_BYTES);
            }
            break;
        }

        file->position += got;
        total += got;
        if (got < amount)
            break;
    }

    succeed(r);
    return static_cast<ssize_t>(total);
}

ssize_t smb_write_ro(_reent *r, void *, const char *, size_t) { return fail(r, EROFS); }
int smb_unlink_ro(_reent *r, const char *) { return fail(r, EROFS); }
int smb_rename_ro(_reent *r, const char *, const char *) { return fail(r, EROFS); }
int smb_mkdir_ro(_reent *r, const char *, int) { return fail(r, EROFS); }
int smb_rmdir_ro(_reent *r, const char *) { return fail(r, EROFS); }
int smb_truncate_ro(_reent *r, void *, off_t) { return fail(r, EROFS); }
int smb_fsync_ro(_reent *r, void *) { succeed(r); return 0; }

off_t seek_file(_reent *r, void *state, off_t disp, int origin) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = mount_from(file);
    if (!file || !mount || !file->handle) {
        fail(r, EBADF);
        return static_cast<off_t>(-1);
    }
    if (origin != SEEK_SET && origin != SEEK_CUR && origin != SEEK_END) {
        fail(r, EINVAL);
        return static_cast<off_t>(-1);
    }

    std::lock_guard lock(mount->io_mutex);
    uint64_t base = 0;
    if (origin == SEEK_CUR) {
        base = file->position;
    } else if (origin == SEEK_END) {
        smb2_stat_64 info{};
        if (!smb_begin(*mount)) {
            fail(r, ENOTCONN);
            return static_cast<off_t>(-1);
        }
        const int res = smb2_fstat(mount->context, file->handle, &info);
        if (res < 0) {
            fail(r, smb_error(*mount, res));
            return static_cast<off_t>(-1);
        }
        if (info.smb2_size > MAX_FILE_POSITION) {
            fail(r, EOVERFLOW);
            return static_cast<off_t>(-1);
        }
        base = info.smb2_size;
    }

    uint64_t target = 0;
    const int off_err = add_file_offset(base, disp, &target);
    if (off_err != 0) {
        fail(r, off_err);
        return static_cast<off_t>(-1);
    }

    // Serve seeks within the active read-ahead buffer without a network round-trip.
    if (file->read_ahead_size != 0 && file->read_ahead_offset <= file->position) {
        const uint64_t cache_start = file->position - file->read_ahead_offset;
        const uint64_t cache_end = cache_start + file->read_ahead_size;
        if (cache_end >= cache_start && target >= cache_start && target <= cache_end) {
            file->read_ahead_offset = static_cast<size_t>(target - cache_start);
            file->position = target;
            if (file->read_ahead_offset == file->read_ahead_size)
                discard_read_ahead(file);
            succeed(r);
            return static_cast<off_t>(target);
        }
    }

    uint64_t result_pos = 0;
    const int64_t res = smb2_lseek(mount->context, file->handle, static_cast<int64_t>(target), SEEK_SET, &result_pos);
    if (res < 0) {
        fail(r, static_cast<int>(-res));
        return static_cast<off_t>(-1);
    }
    if (result_pos != target || result_pos > MAX_FILE_POSITION) {
        uint64_t ignored = 0;
        smb2_lseek(mount->context, file->handle, static_cast<int64_t>(file->position), SEEK_SET, &ignored);
        discard_read_ahead(file);
        file->read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
        fail(r, result_pos > MAX_FILE_POSITION ? EOVERFLOW : EIO);
        return static_cast<off_t>(-1);
    }

    discard_read_ahead(file);
    file->read_ahead_window = SMB_READ_AHEAD_MIN_BYTES;
    file->position = result_pos;
    succeed(r);
    return static_cast<off_t>(result_pos);
}

int stat_file(_reent *r, void *state, struct stat *out) {
    auto *file = static_cast<SmbFile *>(state);
    std::shared_ptr<SmbMount> mount = mount_from(file);
    if (!file || !mount || !file->handle)
        return fail(r, EBADF);
    if (!out)
        return fail(r, EFAULT);

    std::lock_guard lock(mount->io_mutex);
    smb2_stat_64 info{};
    if (!smb_begin(*mount))
        return fail(r, ENOTCONN);
    const int res = smb2_fstat(mount->context, file->handle, &info);
    if (res < 0)
        return fail(r, smb_error(*mount, res));
    const int err = fill_stat(out, info);
    if (err != 0)
        return fail(r, err);
    succeed(r);
    return 0;
}

ssize_t smb_read_cb(_reent *r, void *state, char *out, size_t len) {
    return on_open_file(r, static_cast<SmbFile *>(state), [&] { return read_file(r, state, out, len); });
}

off_t smb_seek_cb(_reent *r, void *state, off_t disp, int origin) {
    return on_open_file(r, static_cast<SmbFile *>(state), [&] { return seek_file(r, state, disp, origin); });
}

int smb_fstat_cb(_reent *r, void *state, struct stat *out) {
    return on_open_file(r, static_cast<SmbFile *>(state), [&] { return stat_file(r, state, out); });
}

int smb_stat_cb(_reent *r, const char *source, struct stat *out) {
    std::shared_ptr<SmbMount> mount = mount_from(r);
    if (!mount)
        return fail(r, ENODEV);
    if (!out)
        return fail(r, EFAULT);

    char path[PATH_MAX]{};
    const int path_err = normalize_smb_path(mount.get(), source, path, sizeof(path));
    if (path_err != 0)
        return fail(r, path_err);

    if (path[0] == '\0') {
        std::memset(out, 0, sizeof(*out));
        out->st_mode = S_IFDIR | 0555;
        out->st_nlink = 1;
        succeed(r);
        return 0;
    }

    std::lock_guard lock(mount->io_mutex);
    const std::string full(path);
    const size_t slash = full.find_last_of('/');
    const std::string parent = slash == std::string::npos ? std::string{} : full.substr(0, slash);
    const std::string name = slash == std::string::npos ? full : full.substr(slash + 1);

    const auto now = std::chrono::steady_clock::now();
    const auto it = mount->dir_cache.find(parent);
    if (it != mount->dir_cache.end() && it->second.expires > now) {
        for (const CachedEntry &e : it->second.entries) {
            if (ascii_iequals(e.name, name)) {
                *out = e.info;
                succeed(r);
                return 0;
            }
        }
        // Negative lookup hit: directory was completely enumerated recently and
        // has fewer entries than our cap, so missing entries definitely don't exist.
        if (it->second.complete && it->second.entries.size() < SMB_DIR_ENTRY_LIMIT)
            return fail(r, ENOENT);
    }

    smb2_stat_64 info{};
    if (!smb_begin(*mount))
        return fail(r, ENOTCONN);
    const int res = smb2_stat(mount->context, path, &info);
    if (res < 0)
        return fail(r, smb_error(*mount, res));
    const int err = fill_stat(out, info);
    if (err != 0)
        return fail(r, err);
    succeed(r);
    return 0;
}

DIR_ITER *smb_diropen_cb(_reent *r, DIR_ITER *state, const char *source) {
    auto *dir = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    if (!dir) {
        fail(r, EFAULT);
        return nullptr;
    }
    *dir = {};

    std::shared_ptr<SmbMount> mount = mount_from(r);
    if (!mount) {
        fail(r, ENODEV);
        return nullptr;
    }
    char path[PATH_MAX]{};
    const int path_err = normalize_smb_path(mount.get(), source, path, sizeof(path));
    if (path_err != 0) {
        fail(r, path_err);
        return nullptr;
    }

    std::lock_guard lock(mount->io_mutex);
    const auto now = std::chrono::steady_clock::now();
    const auto cached = mount->dir_cache.find(path);
    if (cached != mount->dir_cache.end() && cached->second.complete && cached->second.expires > now) {
        dir->entries = new (std::nothrow) std::vector<CachedEntry>(cached->second.entries);
        if (!dir->entries) {
            fail(r, ENOMEM);
            return nullptr;
        }
        if (!pin_mount(dir, mount)) {
            delete dir->entries;
            *dir = {};
            fail(r, ENOMEM);
            return nullptr;
        }
        dir->from_cache = true;
        dir->complete = true;
        std::snprintf(dir->path, sizeof(dir->path), "%s", path);
        succeed(r);
        return state;
    }
    if (cached != mount->dir_cache.end())
        mount->dir_cache.erase(cached);

    if (!smb_begin(*mount)) {
        fail(r, ENOTCONN);
        return nullptr;
    }
    dir->handle = smb2_opendir(mount->context, path);
    if (!dir->handle) {
        if (smb2_get_nterror(mount->context) == 0) {
            // The socket failed. smb2_opendir has freed what its queued request
            // points at, so the context isn't used again, not even for an echo.
            mark_smb_lost(*mount);
            fail(r, ENOTCONN);
        } else {
            fail(r, smb_error(*mount, 0, ENOENT));
        }
        return nullptr;
    }
    dir->entries = new (std::nothrow) std::vector<CachedEntry>();
    if (!dir->entries) {
        smb2_closedir(mount->context, dir->handle);
        *dir = {};
        fail(r, ENOMEM);
        return nullptr;
    }
    if (!pin_mount(dir, mount)) {
        smb2_closedir(mount->context, dir->handle);
        delete dir->entries;
        *dir = {};
        fail(r, ENOMEM);
        return nullptr;
    }
    std::snprintf(dir->path, sizeof(dir->path), "%s", path);
    if (mount->dir_cache.size() >= SMB_DIR_CACHE_LIMIT)
        mount->dir_cache.erase(mount->dir_cache.begin());
    mount->dir_cache[path] = { {}, now + SMB_DIR_CACHE_TTL, false };
    succeed(r);
    return state;
}

int smb_dirreset_cb(_reent *r, DIR_ITER *state) {
    auto *dir = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = mount_from(dir);
    if (!dir || !mount || (!dir->handle && !dir->from_cache))
        return fail(r, EBADF);
    std::lock_guard lock(mount->io_mutex);
    dir->entry_index = 0;
    if (dir->from_cache) {
        succeed(r);
        return 0;
    }
    smb2_rewinddir(mount->context, dir->handle);
    if (dir->entries)
        dir->entries->clear();
    dir->complete = false;
    dir->truncated = false;
    succeed(r);
    return 0;
}

int smb_dirnext_cb(_reent *r, DIR_ITER *state, char *name, struct stat *out) {
    auto *dir = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = mount_from(dir);
    if (!dir || !mount || (!dir->handle && !dir->from_cache))
        return fail(r, EBADF);
    if (!name || !out)
        return fail(r, EFAULT);

    std::lock_guard lock(mount->io_mutex);
    if (dir->from_cache) {
        if (!dir->entries || dir->entry_index >= dir->entries->size())
            return fail(r, ENOENT);
        const CachedEntry &e = (*dir->entries)[dir->entry_index++];
        if (e.name.size() > NAME_MAX)
            return fail(r, ENAMETOOLONG);
        std::memcpy(name, e.name.c_str(), e.name.size() + 1);
        *out = e.info;
        succeed(r);
        return 0;
    }

    for (;;) {
        const smb2dirent *entry = smb2_readdir(mount->context, dir->handle);
        if (!entry) {
            dir->complete = true;
            if (dir->truncated) {
                // Only the first SMB_DIR_ENTRY_LIMIT entries were kept: listed again from the server
                // next time, not from the cache as if they were all of them
                mount->dir_cache.erase(dir->path);
            } else if (dir->entries) {
                if (mount->dir_cache.size() >= SMB_DIR_CACHE_LIMIT)
                    mount->dir_cache.erase(mount->dir_cache.begin());
                mount->dir_cache[dir->path] = { *dir->entries, std::chrono::steady_clock::now() + SMB_DIR_CACHE_TTL, true };
            }
            return fail(r, ENOENT);
        }
        if (!entry->name || std::strlen(entry->name) > NAME_MAX)
            continue;
        if (fill_stat(out, entry->st) != 0)
            continue;
        std::memcpy(name, entry->name, std::strlen(entry->name) + 1);
        if (dir->entries && dir->entries->size() < SMB_DIR_ENTRY_LIMIT) {
            const CachedEntry cached_entry{ entry->name, *out };
            dir->entries->push_back(cached_entry);
            auto &inc = mount->dir_cache[dir->path];
            if (inc.entries.size() < SMB_DIR_ENTRY_LIMIT)
                inc.entries.push_back(cached_entry);
            inc.expires = std::chrono::steady_clock::now() + SMB_DIR_CACHE_TTL;
            inc.complete = false;
        } else if (dir->entries) {
            dir->truncated = true;
        }
        succeed(r);
        return 0;
    }
}

int smb_dirclose_cb(_reent *r, DIR_ITER *state) {
    auto *dir = state ? static_cast<SmbDir *>(state->dirStruct) : nullptr;
    std::shared_ptr<SmbMount> mount = mount_from(dir);
    if (!dir || !mount || (!dir->handle && !dir->from_cache))
        return fail(r, EBADF);

    {
        std::lock_guard lock(mount->io_mutex);
        if (dir->handle)
            smb2_closedir(mount->context, dir->handle);
        delete dir->entries;
        dir->entries = nullptr;
        release_mount(dir);
    }
    succeed(r);
    return 0;
}

int smb_statvfs_cb(_reent *r, const char *source, struct statvfs *out) {
    std::shared_ptr<SmbMount> mount = mount_from(r);
    if (!mount)
        return fail(r, ENODEV);
    if (!out)
        return fail(r, EFAULT);

    char path[PATH_MAX]{};
    const int path_err = normalize_smb_path(mount.get(), source, path, sizeof(path));
    if (path_err != 0)
        return fail(r, path_err);

    std::lock_guard lock(mount->io_mutex);
    struct smb2_statvfs info{};
    if (!smb_begin(*mount))
        return fail(r, ENOTCONN);
    const int res = smb2_statvfs(mount->context, path, &info);
    if (res < 0)
        return fail(r, smb_error(*mount, res));
    std::memset(out, 0, sizeof(*out));
    if (!checked_assign(out->f_bsize, info.f_bsize)
        || !checked_assign(out->f_frsize, info.f_frsize)
        || !checked_assign(out->f_blocks, info.f_blocks)
        || !checked_assign(out->f_bfree, info.f_bfree)
        || !checked_assign(out->f_bavail, info.f_bavail)
        || !checked_assign(out->f_files, info.f_files)
        || !checked_assign(out->f_ffree, info.f_ffree)
        || !checked_assign(out->f_favail, info.f_favail)
        || !checked_assign(out->f_fsid, info.f_fsid)
        || !checked_assign(out->f_flag, info.f_flag)
        || !checked_assign(out->f_namemax, info.f_namemax)) {
        std::memset(out, 0, sizeof(*out));
        return fail(r, EOVERFLOW);
    }
    succeed(r);
    return 0;
}

void populate_devoptab(SmbDevice *dev) {
    dev->devoptab.name = dev->device_name.c_str();
    dev->devoptab.structSize = sizeof(SmbFile);
    dev->devoptab.open_r = smb_open_cb;
    dev->devoptab.close_r = smb_close_cb;
    dev->devoptab.write_r = smb_write_ro;
    dev->devoptab.read_r = smb_read_cb;
    dev->devoptab.seek_r = smb_seek_cb;
    dev->devoptab.fstat_r = smb_fstat_cb;
    dev->devoptab.stat_r = smb_stat_cb;
    dev->devoptab.unlink_r = smb_unlink_ro;
    dev->devoptab.rename_r = smb_rename_ro;
    dev->devoptab.mkdir_r = smb_mkdir_ro;
    dev->devoptab.dirStateSize = sizeof(SmbDir);
    dev->devoptab.diropen_r = smb_diropen_cb;
    dev->devoptab.dirreset_r = smb_dirreset_cb;
    dev->devoptab.dirnext_r = smb_dirnext_cb;
    dev->devoptab.dirclose_r = smb_dirclose_cb;
    dev->devoptab.statvfs_r = smb_statvfs_cb;
    dev->devoptab.ftruncate_r = smb_truncate_ro;
    dev->devoptab.fsync_r = smb_fsync_ro;
    dev->devoptab.deviceData = dev;
    dev->devoptab.rmdir_r = smb_rmdir_ro;
    dev->devoptab.lstat_r = smb_stat_cb;
}

// --- USB stable ID hashing & callback ---

void hash_bytes(uint64_t *h, const void *data, size_t size) {
    const auto *b = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < size; ++i) {
        *h ^= b[i];
        *h *= 1099511628211ULL;
    }
}

template <typename T>
void hash_int(uint64_t *h, T v) {
    for (size_t i = 0; i < sizeof(T); ++i) {
        const uint8_t byte = static_cast<uint8_t>(v & 0xff);
        hash_bytes(h, &byte, 1);
        v >>= 8;
    }
}

template <size_t N>
void hash_text(uint64_t *h, const char (&text)[N]) {
    hash_bytes(h, text, strnlen(text, N));
    const uint8_t sep = 0;
    hash_bytes(h, &sep, 1);
}

std::string format_usb_id(const char *prefix, uint64_t h) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%s-%016llx", prefix, static_cast<unsigned long long>(h));
    return buf;
}

std::string usb_physical_id(const UsbHsFsDevice &dev) {
    uint64_t h = 14695981039346656037ULL;
    hash_int(&h, dev.vid);
    hash_int(&h, dev.pid);
    hash_text(&h, dev.serial_number);
    if (!dev.serial_number[0]) {
        hash_text(&h, dev.manufacturer);
        hash_text(&h, dev.product_name);
        hash_int(&h, dev.capacity);
    }
    return format_usb_id("usbdev", h);
}

std::string usb_volume_id(const UsbHsFsDevice &dev) {
    uint64_t h = 14695981039346656037ULL;
    const std::string phys = usb_physical_id(dev);
    hash_bytes(&h, phys.data(), phys.size());
    hash_int(&h, dev.lun);
    hash_int(&h, dev.fs_idx);
    hash_int(&h, dev.fs_type);
    hash_int(&h, dev.capacity);
    return format_usb_id("usbvol", h);
}

UsbVolume make_usb_volume(const UsbHsFsDevice &dev) {
    UsbVolume v;
    v.id = usb_volume_id(dev);
    v.physical_id = usb_physical_id(dev);
    v.mount_alias = dev.name;
    v.path = dev.name;
    if (!v.path.empty() && v.path.back() != '/')
        v.path += '/';
    v.fs_name = LIBUSBHSFS_FS_TYPE_STR(dev.fs_type);
    v.capacity = dev.capacity;

    std::string product = trim_copy(std::string(dev.product_name, strnlen(dev.product_name, sizeof(dev.product_name))));
    std::string mfg = trim_copy(std::string(dev.manufacturer, strnlen(dev.manufacturer, sizeof(dev.manufacturer))));
    if (!product.empty()) {
        if (!mfg.empty() && product.find(mfg) == std::string::npos && product.size() < 20)
            v.label = mfg + " " + product;
        else
            v.label = product;
    } else if (!mfg.empty()) {
        v.label = mfg;
    } else {
        v.label = "USB Drive (" + v.mount_alias + ")";
    }
    return v;
}

void usb_status_changed(const UsbHsFsDevice *devices, u32 count, void *) {
    {
        std::lock_guard lock(s_usb_mutex);
        s_usb_devices.clear();
        if (devices && count)
            s_usb_devices.assign(devices, devices + count);
        s_usb_generation.fetch_add(1, std::memory_order_release);
    }
    // Held during the call: set_usb_change_callback(nullptr) then returns only
    // once no callback is running, and its object can be destroyed.
    std::lock_guard lock(s_usb_callback_mutex);
    if (s_usb_callback)
        s_usb_callback(s_usb_callback_data);
}

struct SmbConnectResult {
    bool complete = false;
    int status = -ECONNABORTED;
};

void smb_connect_cb(smb2_context *, int status, void *, void *private_data) {
    auto *res = static_cast<SmbConnectResult *>(private_data);
    res->status = status;
    res->complete = true;
}

// --- Saved SMB passwords ---
// Sealed (AES-256-GCM) with a key made from this console's own ID, so a copy of
// storage.ini that leaves the console doesn't give the password away. Anything
// running on the console can still open it.

bool console_key(std::array<uint8_t, 32> &key) {
    static const uint64_t device_id = [] {
        u64 id = 0;
        if (R_FAILED(splInitialize()))
            return uint64_t{ 0 };
        const Result rc = splGetConfig(SplConfigItem_DeviceId, &id);
        splExit();
        return R_SUCCEEDED(rc) ? static_cast<uint64_t>(id) : uint64_t{ 0 };
    }();
    if (device_id == 0)
        return false;
    char text[64];
    const int n = std::snprintf(text, sizeof(text), "vista storage password %016llx", static_cast<unsigned long long>(device_id));
    return SHA256(reinterpret_cast<const unsigned char *>(text), static_cast<size_t>(n), key.data()) != nullptr;
}

constexpr size_t SEAL_IV = 12, SEAL_TAG = 16;

// IV, tag and text in hex, or empty when it can't be sealed.
std::string seal_password(const std::string &text) {
    std::array<uint8_t, 32> key{};
    if (text.empty() || !console_key(key))
        return {};
    std::vector<uint8_t> out(SEAL_IV + SEAL_TAG + text.size());
    randomGet(out.data(), SEAL_IV);
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int n = 0;
    const bool ok = ctx && EVP_EncryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), out.data()) == 1
        && EVP_EncryptUpdate(ctx, out.data() + SEAL_IV + SEAL_TAG, &n, reinterpret_cast<const uint8_t *>(text.data()), static_cast<int>(text.size())) == 1
        && EVP_EncryptFinal_ex(ctx, out.data() + SEAL_IV + SEAL_TAG + n, &n) == 1
        && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_GET_TAG, SEAL_TAG, out.data() + SEAL_IV) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (!ok)
        return {};
    static constexpr char digits[] = "0123456789abcdef";
    std::string hex;
    hex.reserve(out.size() * 2);
    for (const uint8_t b : out) {
        hex.push_back(digits[b >> 4]);
        hex.push_back(digits[b & 15]);
    }
    return hex;
}

bool open_password(const std::string &hex, std::string &text) {
    const auto digit = [](char c) {
        return c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
    };
    std::array<uint8_t, 32> key{};
    if (hex.size() % 2 != 0 || hex.size() <= (SEAL_IV + SEAL_TAG) * 2 || !console_key(key))
        return false;
    std::vector<uint8_t> in(hex.size() / 2);
    for (size_t i = 0; i < in.size(); ++i) {
        const int hi = digit(hex[i * 2]), lo = digit(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0)
            return false;
        in[i] = static_cast<uint8_t>(hi << 4 | lo);
    }
    const size_t size = in.size() - SEAL_IV - SEAL_TAG;
    std::vector<uint8_t> out(size);
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    int n = 0;
    const bool ok = ctx && EVP_DecryptInit_ex(ctx, EVP_aes_256_gcm(), nullptr, key.data(), in.data()) == 1
        && EVP_DecryptUpdate(ctx, out.data(), &n, in.data() + SEAL_IV + SEAL_TAG, static_cast<int>(size)) == 1
        && EVP_CIPHER_CTX_ctrl(ctx, EVP_CTRL_GCM_SET_TAG, SEAL_TAG, in.data() + SEAL_IV) == 1
        && EVP_DecryptFinal_ex(ctx, out.data() + n, &n) == 1;
    EVP_CIPHER_CTX_free(ctx);
    if (ok)
        text.assign(out.begin(), out.end());
    return ok;
}

// --- Persistent INI config (sdmc:/switch/vista/storage.ini) ---

// plain_password: one is there as text, typed in by hand or saved by an older Vista.
Config parse_config_file(bool &plain_password) {
    Config cfg;
    plain_password = false;
    FILE *f = std::fopen(STORAGE_CONFIG_PATH, "rb");
    if (!f) // written, but not renamed before the power went
        f = std::fopen(STORAGE_CONFIG_TMP, "rb");
    if (!f)
        return cfg;

    enum class Sec { None, Smb, Scan };
    Sec sec = Sec::None;
    SmbShare cur_smb;
    ScanFolder cur_scan;
    bool has_cur = false;

    const auto flush_section = [&]() {
        if (!has_cur)
            return;
        if (sec == Sec::Smb) {
            if (valid_id(cur_smb.id) && !cur_smb.server.empty() && !cur_smb.share.empty()) {
                const bool dup = std::any_of(cfg.smb_shares.begin(), cfg.smb_shares.end(),
                    [&](const SmbShare &s) { return s.id == cur_smb.id; });
                if (!dup)
                    cfg.smb_shares.push_back(cur_smb);
            }
        } else if (sec == Sec::Scan) {
            cur_scan.rel_path = clean_rel_path(cur_scan.rel_path);
            const bool valid = (cur_scan.source == ScanSource::Sd && !cur_scan.rel_path.empty())
                || (cur_scan.source != ScanSource::Sd && !cur_scan.target_id.empty());
            if (valid) {
                const bool dup = std::any_of(cfg.scan_folders.begin(), cfg.scan_folders.end(),
                    [&](const ScanFolder &sf) {
                        return sf.source == cur_scan.source && sf.target_id == cur_scan.target_id
                            && ascii_iequals(sf.rel_path, cur_scan.rel_path);
                    });
                if (!dup)
                    cfg.scan_folders.push_back(cur_scan);
            }
        }
        has_cur = false;
    };

    char line_buf[1024];
    while (std::fgets(line_buf, sizeof(line_buf), f)) {
        std::string line(line_buf);
        while (!line.empty() && (line.back() == '\n' || line.back() == '\r'))
            line.pop_back();
        const std::string trimmed = trim_copy(line);
        if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == ';')
            continue;
        if (trimmed.front() == '[' && trimmed.back() == ']') {
            flush_section();
            const std::string header = trimmed.substr(1, trimmed.size() - 2);
            if (header.rfind("smb.", 0) == 0) {
                sec = Sec::Smb;
                cur_smb = {};
                cur_smb.id = header.substr(4);
                has_cur = true;
            } else if (header.rfind("scan.", 0) == 0) {
                sec = Sec::Scan;
                cur_scan = {};
                has_cur = true;
            } else {
                sec = Sec::None;
            }
            continue;
        }
        if (!has_cur)
            continue;
        const size_t eq = line.find('=');
        if (eq == std::string::npos)
            continue;
        const std::string key = trim_copy(line.substr(0, eq));
        const std::string val = line.substr(eq + 1);
        if (sec == Sec::Smb) {
            if (key == "name")
                cur_smb.name = val;
            else if (key == "server")
                cur_smb.server = trim_copy(val);
            else if (key == "share")
                cur_smb.share = trim_copy(val);
            else if (key == "path")
                cur_smb.path = clean_rel_path(val);
            else if (key == "user")
                cur_smb.user = val;
            else if (key == "password") {
                if (!val.empty()) {
                    cur_smb.password = val;
                    plain_password = true;
                }
            } else if (key == "password_sealed") {
                const std::string sealed = trim_copy(val);
                std::string text;
                if (open_password(sealed, text)) {
                    if (cur_smb.password.empty())
                        cur_smb.password = std::move(text);
                } else {
                    cur_smb.password_sealed = sealed;
                }
            }
            else if (key == "domain")
                cur_smb.domain = trim_copy(val);
            else if (key == "auto_mount")
                cur_smb.auto_mount = (trim_copy(val) != "0" && trim_copy(val) != "false");
        } else if (sec == Sec::Scan) {
            if (key == "source") {
                const std::string s = trim_copy(val);
                if (s == "usb")
                    cur_scan.source = ScanSource::Usb;
                else if (s == "smb")
                    cur_scan.source = ScanSource::Smb;
                else
                    cur_scan.source = ScanSource::Sd;
            } else if (key == "target") {
                cur_scan.target_id = trim_copy(val);
            } else if (key == "path") {
                cur_scan.rel_path = clean_rel_path(val);
            } else if (key == "label") {
                cur_scan.label = val;
            }
        }
    }
    flush_section();
    std::fclose(f);
    return cfg;
}

bool write_config_file(const Config &cfg) {
    FILE *f = std::fopen(STORAGE_CONFIG_TMP, "wb");
    if (!f)
        return false;
    std::fprintf(f, "# Vista USB/SMB storage and Library scan folders\n");
    for (const SmbShare &s : cfg.smb_shares) {
        if (!valid_id(s.id) || s.server.empty() || s.share.empty())
            continue;
        std::fprintf(f, "\n[smb.%s]\n", s.id.c_str());
        std::fprintf(f, "name=%s\n", sanitize_ini_value(s.name).c_str());
        std::fprintf(f, "server=%s\n", sanitize_ini_value(s.server).c_str());
        std::fprintf(f, "share=%s\n", sanitize_ini_value(s.share).c_str());
        std::fprintf(f, "path=%s\n", sanitize_ini_value(clean_rel_path(s.path)).c_str());
        std::fprintf(f, "user=%s\n", sanitize_ini_value(s.user).c_str());
        const std::string password = sanitize_ini_value(s.password);
        const std::string sealed = password.empty() ? s.password_sealed : seal_password(password);
        if (sealed.empty())
            std::fprintf(f, "password=%s\n", password.c_str());
        else
            std::fprintf(f, "password_sealed=%s\n", sealed.c_str());
        std::fprintf(f, "domain=%s\n", sanitize_ini_value(s.domain).c_str());
        std::fprintf(f, "auto_mount=%d\n", s.auto_mount ? 1 : 0);
    }
    for (size_t i = 0; i < cfg.scan_folders.size(); ++i) {
        const ScanFolder &sf = cfg.scan_folders[i];
        const char *src = sf.source == ScanSource::Usb ? "usb" : sf.source == ScanSource::Smb ? "smb" : "sd";
        std::fprintf(f, "\n[scan.%zu]\n", i);
        std::fprintf(f, "source=%s\n", src);
        std::fprintf(f, "target=%s\n", sanitize_ini_value(sf.target_id).c_str());
        std::fprintf(f, "path=%s\n", sanitize_ini_value(clean_rel_path(sf.rel_path)).c_str());
        std::fprintf(f, "label=%s\n", sanitize_ini_value(sf.label).c_str());
    }
    const bool flushed = std::fflush(f) == 0 && !std::ferror(f);
    const bool ok = std::fclose(f) == 0 && flushed;
    if (!ok) {
        std::remove(STORAGE_CONFIG_TMP);
        return false;
    }
    std::remove(STORAGE_CONFIG_PATH);
    return std::rename(STORAGE_CONFIG_TMP, STORAGE_CONFIG_PATH) == 0;
}

// Says goodbye to the servers of unmounted shares and frees their connections.
void close_unmounted_smb() {
    std::vector<std::shared_ptr<SmbMount>> closing;
    {
        std::lock_guard lock(s_mount_mutex);
        closing.swap(s_smb_closing);
    }
}

void ensure_config_loaded_locked() {
    if (!s_config_loaded) {
        bool plain_password = false;
        s_config = parse_config_file(plain_password);
        s_config_loaded = true;
        std::array<uint8_t, 32> key{};
        if (plain_password && console_key(key))
            write_config_file(s_config);
    }
}

std::string make_breadcrumbs(const std::string &root_label, const std::string &rel_path) {
    if (rel_path.empty())
        return root_label;
    std::string out = root_label;
    size_t pos = 0;
    while (pos < rel_path.size()) {
        size_t slash = rel_path.find('/', pos);
        if (slash == std::string::npos)
            slash = rel_path.size();
        if (slash > pos) {
            out += " \u203A ";
            out += rel_path.substr(pos, slash - pos);
        }
        pos = slash + 1;
    }
    return out;
}

bool same_scan_folder(const ScanFolder &a, const ScanFolder &b) {
    return a.source == b.source && a.target_id == b.target_id && ascii_iequals(clean_rel_path(a.rel_path), clean_rel_path(b.rel_path));
}

} // namespace

bool init(std::string *error) {
    clear_error(error);
    {
        std::lock_guard cfg_lock(s_config_mutex);
        ensure_config_loaded_locked();
    }
    {
        std::lock_guard lock(s_mount_mutex);
        s_shutdown_in_progress = false;
        if (s_usb_initialized)
            return true;
        // Mount USB drives strictly read-only with hidden files visible and
        // case-insensitive NTFS lookups. Read-only NTFS mounts safely even if a
        // Windows drive was hibernated or unplugged without safe removal.
        usbHsFsSetFileSystemMountFlags(UsbHsFsMountFlags_ReadOnly
            | UsbHsFsMountFlags_ShowHiddenFiles
            | UsbHsFsMountFlags_IgnoreCaseSensitivity);
        // Set first: once the library runs, this can wait for a drive that is being started.
        usbHsFsSetPopulateCallback(usb_status_changed, nullptr);
        const Result rc = usbHsFsInitialize(0);
        if (R_FAILED(rc)) {
            usbHsFsSetPopulateCallback(nullptr, nullptr);
            if (error) {
                char msg[96];
                std::snprintf(msg, sizeof(msg), "USB initialization failed (0x%08x)", rc);
                *error = msg;
            }
            return false;
        }
        s_usb_initialized = true;
    }
    return true;
}

void shutdown() {
    set_usb_change_callback(nullptr);
    std::vector<std::shared_ptr<SmbMount>> removed;
    {
        std::lock_guard lock(s_mount_mutex);
        s_shutdown_in_progress = true;
        auto it = s_smb_mounts.begin();
        while (it != s_smb_mounts.end()) {
            const std::shared_ptr<SmbMount> mount = *it;
            mount->retired.store(true, std::memory_order_release);
            SmbDevice *dev = mount->device;
            if (!dev) {
                ++it;
                continue;
            }
            std::shared_ptr<SmbMount> registered = std::move(dev->mount);
            if (RemoveDevice(dev->root_path.c_str()) < 0) {
                dev->mount = std::move(registered);
                mount->retired.store(false, std::memory_order_release);
                ++it;
                continue;
            }
            mount->state.store(SmbState::Disconnected, std::memory_order_release);
            s_smb_status[mount->config.id] = { SmbState::Disconnected, {} };
            removed.push_back(mount);
            it = s_smb_mounts.erase(it);
        }
        if (s_usb_initialized) {
            usbHsFsSetPopulateCallback(nullptr, nullptr);
            usbHsFsExit();
            s_usb_initialized = false;
            {
                std::lock_guard ulock(s_usb_mutex);
                s_usb_devices.clear();
            }
            s_usb_generation.fetch_add(1, std::memory_order_release);
        }
    }
    // Wait for any in-flight devoptab callback to release its I/O mutex before
    // destroying SMB contexts, then allow a future init() if the process stays up.
    for (const std::shared_ptr<SmbMount> &mount : removed) {
        std::lock_guard io_lock(mount->io_mutex);
    }
    removed.clear();
    close_unmounted_smb();
    {
        std::lock_guard lock(s_mount_mutex);
        s_shutdown_in_progress = false;
    }
}

bool is_usb_path(const std::string &path) {
    if (path.size() < 5 || std::strncmp(path.c_str(), "ums", 3) != 0)
        return false;
    size_t i = 3;
    while (i < path.size() && std::isdigit(static_cast<unsigned char>(path[i])))
        ++i;
    return i > 3 && i < path.size() && path[i] == ':';
}

bool is_smb_path(const std::string &path) {
    const size_t plen = std::strlen(SMB_DEVICE_PREFIX);
    if (path.size() <= plen + 1 || path.compare(0, plen, SMB_DEVICE_PREFIX) != 0)
        return false;
    const size_t colon = path.find(':', plen);
    return colon != std::string::npos && colon > plen;
}

bool is_external_path(const std::string &path) {
    return is_usb_path(path) || is_smb_path(path);
}

std::string source_badge_for_path(const std::string &path) {
    if (is_usb_path(path)) {
        const size_t colon = path.find(':');
        const std::string alias = path.substr(0, colon + 1);
        for (const UsbVolume &v : list_usb_volumes()) {
            if (v.mount_alias == alias)
                return "USB \u00B7 " + v.label;
        }
        return "USB";
    }
    if (is_smb_path(path)) {
        const size_t plen = std::strlen(SMB_DEVICE_PREFIX);
        const size_t colon = path.find(':', plen);
        const std::string id = path.substr(plen, colon - plen);
        const Config cfg = get_config();
        for (const SmbShare &s : cfg.smb_shares) {
            if (s.id == id)
                return "SMB \u00B7 " + smb_display_name(s);
        }
        return "SMB";
    }
    return {};
}

void set_usb_change_callback(UsbChangeCallback callback, void *user_data) {
    std::lock_guard lock(s_usb_callback_mutex);
    s_usb_callback = callback;
    s_usb_callback_data = callback ? user_data : nullptr;
}

uint64_t usb_generation() {
    return s_usb_generation.load(std::memory_order_acquire);
}

std::vector<UsbVolume> list_usb_volumes() {
    {
        std::lock_guard lock(s_mount_mutex);
        if (!s_usb_initialized)
            return {};
    }
    std::lock_guard lock(s_usb_mutex);
    std::vector<UsbVolume> out;
    out.reserve(s_usb_devices.size());
    for (const UsbHsFsDevice &dev : s_usb_devices) {
        if (dev.name[0])
            out.push_back(make_usb_volume(dev));
    }
    return out;
}

std::string resolve_usb_path(const std::string &volume_id) {
    for (const UsbVolume &v : list_usb_volumes()) {
        if (v.id == volume_id)
            return v.path;
    }
    return {};
}

bool eject_usb(const std::string &volume_id, std::string *error) {
    clear_error(error);
    {
        std::lock_guard lock(s_mount_mutex);
        if (!s_usb_initialized) {
            if (error)
                *error = "USB storage is not active.";
            return false;
        }
    }
    UsbHsFsDevice target{};
    bool found = false;
    {
        std::lock_guard lock(s_usb_mutex);
        for (const UsbHsFsDevice &dev : s_usb_devices) {
            if (usb_volume_id(dev) == volume_id || usb_physical_id(dev) == volume_id) {
                target = dev;
                found = true;
                break;
            }
        }
    }
    if (!found) {
        if (error)
            *error = "The USB drive is no longer connected.";
        return false;
    }
    bool unmounted = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        if (usbHsFsUnmountDevice(&target, true)) {
            unmounted = true;
            break;
        }
        svcSleepThread(50'000'000LL);
    }
    if (!unmounted) {
        if (error)
            *error = "Could not safely eject the USB drive. Close any files using it and try again.";
        return false;
    }
    return true;
}

std::string make_smb_id(const std::string &hint, const std::vector<SmbShare> &existing) {
    std::string base;
    for (unsigned char c : hint) {
        if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')
            base.push_back(static_cast<char>(c));
        else if (c >= 'A' && c <= 'Z')
            base.push_back(static_cast<char>(std::tolower(c)));
        else if (base.empty() || base.back() != '_')
            base.push_back('_');
        if (base.size() >= 12)
            break;
    }
    while (!base.empty() && base.front() == '_')
        base.erase(base.begin());
    while (!base.empty() && base.back() == '_')
        base.pop_back();
    if (base.empty())
        base = "share";

    const auto used = [&](const std::string &cand) {
        return std::any_of(existing.begin(), existing.end(), [&](const SmbShare &s) { return s.id == cand; });
    };
    if (!used(base))
        return base;
    for (int n = 2; n < 1000; ++n) {
        std::string cand = base.substr(0, 12) + "_" + std::to_string(n);
        if (!used(cand))
            return cand;
    }
    return "share_" + std::to_string(existing.size() + 1);
}

std::string smb_display_name(const SmbShare &share) {
    if (!share.name.empty())
        return share.name;
    if (!share.server.empty() && !share.share.empty())
        return share.server + " / " + share.share;
    return share.id;
}

std::string smb_root_path(const std::string &id) {
    const std::string dev = device_name_for_id(id);
    return dev.empty() ? std::string{} : dev + ":/";
}

std::string smb_browse_path(const SmbShare &share) {
    std::string root = smb_root_path(share.id);
    if (root.empty())
        return {};
    const std::string rel = clean_rel_path(share.path);
    return rel.empty() ? root : root + rel;
}

bool mount_smb(const SmbShare &share, std::string *error, const std::atomic_bool *cancel) {
    clear_error(error);
    if (!valid_id(share.id) || share.server.empty() || share.share.empty()) {
        if (error)
            *error = "Server and share name are required.";
        return false;
    }

    {
        std::lock_guard lock(s_mount_mutex);
        if (s_shutdown_in_progress) {
            if (error)
                *error = "Storage is shutting down.";
            return false;
        }
        const bool already = std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == share.id && !m->lost.load(std::memory_order_acquire); });
        if (already) {
            s_smb_status[share.id] = { SmbState::Connected, {} };
            return true;
        }
        s_smb_status[share.id] = { SmbState::Connecting, {} };
    }

    // Before the mount: destroying its context ends a pending connect, which writes here.
    SmbConnectResult conn;
    auto mount = std::make_shared<SmbMount>();
    mount->config = share;
    {
        std::lock_guard lock(s_smb_context_mutex);
        mount->context = smb2_init_context();
    }
    if (!mount->context) {
        if (error)
            *error = "Could not create SMB client context.";
        set_smb_status(share.id, SmbState::Failed, "Could not create SMB client context.");
        return false;
    }

    smb2_set_security_mode(mount->context, SMB2_NEGOTIATE_SIGNING_ENABLED);
    smb2_set_timeout(mount->context, 6);
    if (!share.user.empty())
        smb2_set_user(mount->context, share.user.c_str());
    if (!share.password.empty())
        smb2_set_password(mount->context, share.password.c_str());
    if (!share.domain.empty())
        smb2_set_domain(mount->context, share.domain.c_str());
    mount->state.store(SmbState::Connecting, std::memory_order_release);

    int res = smb2_connect_share_async(mount->context, share.server.c_str(), share.share.c_str(),
        share.user.empty() ? nullptr : share.user.c_str(), smb_connect_cb, &conn);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(6);
    auto last_eyeballs = std::chrono::steady_clock::now();
    while (res >= 0 && !conn.complete) {
        if (cancel && cancel->load(std::memory_order_acquire)) {
            mount->last_error = "Connection cancelled.";
            if (error)
                *error = mount->last_error;
            set_smb_status(share.id, SmbState::Disconnected, mount->last_error);
            return false;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
            mount->last_error = "Connection timed out.";
            if (error)
                *error = mount->last_error;
            set_smb_status(share.id, SmbState::Failed, mount->last_error);
            return false;
        }
        size_t fd_count = 0;
        int smb_timeout = -1;
        const t_socket *fds = smb2_get_fds(mount->context, &fd_count, &smb_timeout);
        const short events = static_cast<short>(smb2_which_events(mount->context));
        std::array<pollfd, 8> pfds{};
        const size_t n = std::min(fd_count, pfds.size());
        for (size_t i = 0; i < n; ++i) {
            pfds[i].fd = fds[i];
            pfds[i].events = events;
        }
        const int polled = n > 0 ? ::poll(pfds.data(), static_cast<nfds_t>(n), 100) : ::poll(nullptr, 0, 50);
        if (polled < 0) {
            if (errno == EINTR)
                continue;
            res = -errno;
            break;
        }
        if (polled == 0) {
            if (smb_timeout >= 0 && (std::chrono::steady_clock::now() - last_eyeballs) >= std::chrono::milliseconds(smb_timeout)) {
                last_eyeballs = std::chrono::steady_clock::now();
                if (smb2_service_fd(mount->context, -1, 0) < 0) {
                    res = -EIO;
                    break;
                }
            }
            continue;
        }
        for (size_t i = 0; i < n && !conn.complete; ++i) {
            if (pfds[i].revents == 0)
                continue;
            if (smb2_service_fd(mount->context, pfds[i].fd, pfds[i].revents) < 0) {
                res = -EIO;
                break;
            }
        }
    }
    if (res >= 0)
        res = conn.status;
    if (res < 0) {
        const char *detail = smb2_get_error(mount->context);
        mount->last_error = (detail && *detail) ? detail : "Could not connect to SMB share.";
        if (error)
            *error = mount->last_error;
        set_smb_status(share.id, SmbState::Failed, mount->last_error);
        return false;
    }

    mount->connected = true;
    mount->last_error.clear();
    mount->state.store(SmbState::Connected, std::memory_order_release);

    std::lock_guard lock(s_mount_mutex);
    if (s_shutdown_in_progress) {
        if (error)
            *error = "Storage is shutting down.";
        s_smb_status[share.id] = { SmbState::Disconnected, {} };
        return false;
    }
    const auto old = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
        [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == share.id; });
    if (old != s_smb_mounts.end()) {
        if ((*old)->lost.load(std::memory_order_acquire)) {
            // In its place, on the same device: newlib finds open files by the device's number.
            mount->device = (*old)->device;
            (*old)->retired.store(true, std::memory_order_release);
            s_smb_closing.push_back(std::move(*old));
            mount->device->mount = mount;
            *old = std::move(mount);
        }
        s_smb_status[share.id] = { SmbState::Connected, {} };
        return true;
    }

    auto dev = std::make_unique<SmbDevice>();
    dev->device_name = device_name_for_id(share.id);
    dev->root_path = dev->device_name + ":/";
    dev->mount = mount;
    populate_devoptab(dev.get());
    mount->device = dev.get();

    if (AddDevice(&dev->devoptab) < 0) {
        mount->device = nullptr;
        if (error)
            *error = "No free filesystem slot available for SMB share.";
        s_smb_status[share.id] = { SmbState::Failed, "No free filesystem slot available." };
        return false;
    }
    s_smb_devices.push_back(std::move(dev));
    s_smb_mounts.push_back(std::move(mount));
    s_smb_status[share.id] = { SmbState::Connected, {} };
    return true;
}

bool unmount_smb(const std::string &id, std::string *error) {
    clear_error(error);
    std::shared_ptr<SmbMount> released;
    {
        std::lock_guard lock(s_mount_mutex);
        const auto it = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
            [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == id; });
        if (it == s_smb_mounts.end()) {
            s_smb_status[id] = { SmbState::Disconnected, {} };
            return true;
        }
        released = *it;
        released->retired.store(true, std::memory_order_release);
        SmbDevice *dev = released->device;
        if (!dev) {
            released->retired.store(false, std::memory_order_release);
            if (error)
                *error = "Could not unregister SMB filesystem.";
            return false;
        }
        std::shared_ptr<SmbMount> registered = std::move(dev->mount);
        if (RemoveDevice(dev->root_path.c_str()) < 0) {
            dev->mount = std::move(registered);
            released->retired.store(false, std::memory_order_release);
            if (error)
                *error = "Could not unregister SMB filesystem.";
            return false;
        }
        released->state.store(SmbState::Disconnected, std::memory_order_release);
        s_smb_status[id] = { SmbState::Disconnected, {} };
        s_smb_mounts.erase(it);
        // Closing the connection waits on the network: lost_smb_shares() does it.
        s_smb_closing.push_back(std::move(released));
    }
    return true;
}

std::vector<std::string> lost_smb_shares(bool ping) {
    close_unmounted_smb();
    std::vector<std::shared_ptr<SmbMount>> mounts;
    {
        std::lock_guard lock(s_mount_mutex);
        mounts = s_smb_mounts;
    }
    std::vector<std::string> lost;
    for (const std::shared_ptr<SmbMount> &mount : mounts) {
        if (ping && !mount->lost.load(std::memory_order_acquire)) {
            // One that is being read from finds out by itself.
            std::unique_lock io_lock(mount->io_mutex, std::try_to_lock);
            if (io_lock.owns_lock() && smb_begin(*mount) && smb2_echo(mount->context) < 0)
                mark_smb_lost(*mount);
        }
        if (mount->lost.load(std::memory_order_acquire) && !mount->retired.load(std::memory_order_acquire))
            lost.push_back(mount->config.id);
    }
    return lost;
}

bool is_smb_mounted(const std::string &id) {
    std::lock_guard lock(s_mount_mutex);
    return std::any_of(s_smb_mounts.begin(), s_smb_mounts.end(),
        [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == id && !m->lost.load(std::memory_order_acquire); });
}

SmbState smb_state(const std::string &id, std::string *last_error) {
    std::lock_guard lock(s_mount_mutex);
    const auto it = std::find_if(s_smb_mounts.begin(), s_smb_mounts.end(),
        [&](const std::shared_ptr<SmbMount> &m) { return m->config.id == id; });
    const bool lost = it != s_smb_mounts.end() && (*it)->lost.load(std::memory_order_acquire);
    if (it != s_smb_mounts.end() && !lost) {
        if (last_error)
            last_error->clear();
        return (*it)->state.load(std::memory_order_acquire);
    }
    const auto st = s_smb_status.find(id);
    if (lost && (st == s_smb_status.end() || st->second.state == SmbState::Connected)) {
        if (last_error)
            *last_error = "The connection was lost.";
        return SmbState::Failed;
    }
    if (st == s_smb_status.end()) {
        if (last_error)
            last_error->clear();
        return SmbState::Disconnected;
    }
    if (last_error)
        *last_error = st->second.error;
    return st->second.state;
}

Config get_config() {
    std::lock_guard lock(s_config_mutex);
    ensure_config_loaded_locked();
    return s_config;
}

bool save_config(const Config &config) {
    std::lock_guard lock(s_config_mutex);
    s_config = config;
    s_config_loaded = true;
    return write_config_file(s_config);
}

std::string resolve_scan_folder(const ScanFolder &folder) {
    const std::string rel = clean_rel_path(folder.rel_path);
    if (folder.source == ScanSource::Sd) {
        return rel.empty() ? std::string("sdmc:/") : "sdmc:/" + rel;
    }
    if (folder.source == ScanSource::Usb) {
        const std::string root = resolve_usb_path(folder.target_id);
        if (root.empty())
            return {};
        return rel.empty() ? root : root + rel;
    }
    if (folder.source == ScanSource::Smb) {
        if (!is_smb_mounted(folder.target_id))
            return {};
        const std::string root = smb_root_path(folder.target_id);
        if (root.empty())
            return {};
        return rel.empty() ? root : root + rel;
    }
    return {};
}

std::vector<std::string> resolved_scan_folders() {
    const Config cfg = get_config();
    std::vector<std::string> out;
    for (const ScanFolder &sf : cfg.scan_folders) {
        std::string resolved = resolve_scan_folder(sf);
        if (resolved.empty())
            continue;
        if (std::find(out.begin(), out.end(), resolved) == out.end())
            out.push_back(std::move(resolved));
    }
    return out;
}

bool make_scan_folder(const std::string &devoptab_path, ScanFolder &out) {
    out = {};
    const size_t colon = devoptab_path.find(':');
    if (colon == std::string::npos)
        return false;
    const std::string dev = devoptab_path.substr(0, colon);
    const std::string rel = clean_rel_path(devoptab_path.substr(colon + 1));

    if (dev == "sdmc") {
        if (rel.empty())
            return false; // Don't scan the entire SD root recursively
        out.source = ScanSource::Sd;
        out.rel_path = rel;
        out.label = make_breadcrumbs("SD Card", rel);
        return true;
    }
    if (is_usb_path(devoptab_path)) {
        const std::string alias = dev + ":";
        for (const UsbVolume &v : list_usb_volumes()) {
            if (v.mount_alias == alias) {
                out.source = ScanSource::Usb;
                out.target_id = v.id;
                out.rel_path = rel;
                out.label = make_breadcrumbs(v.label, rel);
                return true;
            }
        }
        return false;
    }
    if (is_smb_path(devoptab_path)) {
        const size_t plen = std::strlen(SMB_DEVICE_PREFIX);
        const std::string id = dev.substr(plen);
        const Config cfg = get_config();
        std::string name = id;
        for (const SmbShare &s : cfg.smb_shares) {
            if (s.id == id) {
                name = smb_display_name(s);
                break;
            }
        }
        out.source = ScanSource::Smb;
        out.target_id = id;
        out.rel_path = rel;
        out.label = make_breadcrumbs(name, rel);
        return true;
    }
    return false;
}

bool is_custom_scan_folder(const std::string &devoptab_path) {
    ScanFolder probe;
    if (!make_scan_folder(devoptab_path, probe))
        return false;
    const Config cfg = get_config();
    return std::any_of(cfg.scan_folders.begin(), cfg.scan_folders.end(),
        [&](const ScanFolder &sf) { return same_scan_folder(sf, probe); });
}

bool add_scan_folder(const std::string &devoptab_path) {
    ScanFolder entry;
    if (!make_scan_folder(devoptab_path, entry))
        return false;
    std::lock_guard lock(s_config_mutex);
    ensure_config_loaded_locked();
    for (const ScanFolder &sf : s_config.scan_folders) {
        if (same_scan_folder(sf, entry))
            return true;
    }
    s_config.scan_folders.push_back(std::move(entry));
    return write_config_file(s_config);
}

bool remove_scan_folder(const std::string &devoptab_path) {
    ScanFolder entry;
    if (!make_scan_folder(devoptab_path, entry))
        return false;
    std::lock_guard lock(s_config_mutex);
    ensure_config_loaded_locked();
    const auto before = s_config.scan_folders.size();
    s_config.scan_folders.erase(
        std::remove_if(s_config.scan_folders.begin(), s_config.scan_folders.end(),
            [&](const ScanFolder &sf) { return same_scan_folder(sf, entry); }),
        s_config.scan_folders.end());
    if (s_config.scan_folders.size() == before)
        return false;
    return write_config_file(s_config);
}

bool remove_scan_folder_index(size_t index) {
    std::lock_guard lock(s_config_mutex);
    ensure_config_loaded_locked();
    if (index >= s_config.scan_folders.size())
        return false;
    s_config.scan_folders.erase(s_config.scan_folders.begin() + static_cast<ptrdiff_t>(index));
    return write_config_file(s_config);
}

} // namespace switch_storage

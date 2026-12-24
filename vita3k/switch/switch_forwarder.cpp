// HOME menu shortcuts for the 32-bit build: a Vita game on the HOME menu with
// its own icon and name, starting straight into it.
//
// From NaGaa95's Vita3K-nx (switch-launcher/source/forwarder.cpp, GPL-2.0),
// which builds the shortcut on the console: a small program NCA (the hbloader
// in switch32/forwarder, embedded as forwarder_stub.h), a control NCA (name and
// icon) and their meta, installed on the SD card through ncm and ns, the NCA
// headers encrypted with the key the console's own spl derives. The program
// reads sdmc:/switch/vista/forwarders/<program id>.cfg (the NRO and its
// arguments); this file also installs the 32-bit core as the title's ExeFS
// override, so the shortcut starts the core, which reads the same file.
//
// The 64-bit launcher builds it too (VISTA_LAUNCHER), for Vista's own icon.

#include "switch_forwarder.h"
#include "switch_forwarder_structs.h"
#include "forwarder_stub.h"
#include "switch32_support.h"
#include "vista_version.h"
#ifndef VISTA_LAUNCHER
#include "frontend/fe_assets.h"
#endif

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cctype>
#include <cerrno>
#include <algorithm>
#include <iterator>
#include <limits>
#include <span>
#include <stdexcept>
#include <string>
#include <vector>
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>

#include <switch.h>
#ifndef VISTA_LAUNCHER
#include <openssl/evp.h>

#define STB_IMAGE_WRITE_STATIC
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include <stb_image_write.h>
#endif

namespace {

// Vista's own icon, among the games' title ids
constexpr const char *kVistaKey = "vista";

constexpr const char *kLauncherNro = "sdmc:/switch/vista/vista.nro";
// Where Vista's NRO was before the folder was renamed (an icon may still start it there).
constexpr const char *kOldLauncherNro = "sdmc:/switch/vita3k32/vita3k32.nro";

#define FWD_TRY(x) do { const Result _rc_ = (x); if (R_FAILED(_rc_)) return _rc_; } while (0)

constexpr u8 HEADER_KEK_SRC[0x10] = {
    0x1F, 0x12, 0x91, 0x3A, 0x4A, 0xCB, 0xF0, 0x0D, 0x4C, 0xDE, 0x3A, 0xF6, 0xD5, 0x23, 0x88, 0x2A};
constexpr u8 HEADER_KEY_SRC[0x20] = {
    0x5A, 0x3E, 0xD8, 0x4F, 0xDE, 0xC0, 0xD8, 0x26, 0x31, 0xF7, 0xE2, 0x5D, 0x19, 0x7B, 0xF5, 0xD0,
    0x1C, 0x9B, 0x7B, 0xFA, 0xF6, 0x28, 0x18, 0x3D, 0x71, 0xF6, 0x4D, 0x73, 0xF1, 0x50, 0xB9, 0xD2};

Result derive_header_key(u8 header_key[0x20])
{
    u8 header_kek[0x20];
    FWD_TRY(splCryptoGenerateAesKek(HEADER_KEK_SRC, 0, 0, header_kek));
    FWD_TRY(splCryptoGenerateAesKey(header_kek, HEADER_KEY_SRC, header_key));
    FWD_TRY(splCryptoGenerateAesKey(header_kek, HEADER_KEY_SRC + 0x10, header_key + 0x10));
    return 0;
}

Service g_nsAppSrv;
bool g_nsAppInitialized{};
bool g_nsAppServiceOwned{};

Result ns_app_init()
{
    if(g_nsAppInitialized)return 0;
    g_nsAppSrv={};g_nsAppServiceOwned=false;
    Result rc = nsInitialize();
    if (R_FAILED(rc))
        return rc;
    if (hosversionAtLeast(3, 0, 0)) {
        rc = nsGetApplicationManagerInterface(&g_nsAppSrv);
        if (R_FAILED(rc)) {
            nsExit();
            return rc;
        }
        g_nsAppServiceOwned=true;
    } else {
        g_nsAppSrv = *nsGetServiceSession_ApplicationManagerInterface();
    }
    g_nsAppInitialized = true;
    return 0;
}

void ns_app_exit()
{
    if (!g_nsAppInitialized)
        return;
    if(g_nsAppServiceOwned)serviceClose(&g_nsAppSrv);
    nsExit();
    g_nsAppSrv = {};
    g_nsAppInitialized = false;
    g_nsAppServiceOwned = false;
}

Result ns_push_application_record(u64 tid, const FwdContentStorageRecord *records, u32 count)
{
    const struct {
        u8 last_modified_event;
        u8 padding[0x7];
        u64 tid;
    } in = {0x3 /* Installed */, {0}, tid};
    return serviceDispatchIn(&g_nsAppSrv, 16, in,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{records, sizeof(*records) * count}});
}

// DeleteApplicationRecord (IApplicationManagerInterface 27): the HOME menu's record of the
// title only. DeleteApplicationEntity (4) is the system's "archive": it deletes the title's
// content too, which for a shortcut made again is the content just installed (the same
// NCAs, so the same content): the record then names nothing, a ghost with no name and
// 0 MB in Data Management and a spinning tile on the HOME menu.
Result ns_delete_application_record(u64 tid)
{
    return serviceDispatchIn(&g_nsAppSrv, 27, tid);
}

Result ns_invalidate_control_cache(u64 tid)
{
    return serviceDispatchIn(&g_nsAppSrv, 404, tid);
}

constexpr u32 IVFC_MAX_LEVEL = 6;
constexpr u32 IVFC_HASH_BLOCK_SIZE = 0x4000;
constexpr u32 PFS0_EXEFS_HASH_BLOCK_SIZE = 0x10000;
constexpr u32 PFS0_META_HASH_BLOCK_SIZE = 0x1000;
constexpr u32 PFS0_PADDING_SIZE = 0x200;
constexpr u32 ROMFS_ENTRY_EMPTY = 0xFFFFFFFF;
constexpr u32 ROMFS_FILEPARTITION_OFS = 0x200;

struct BufHelper {
    BufHelper() = default;
    void write(const void *data, u64 size)
    {
        if (size > std::numeric_limits<size_t>::max() ||
            offset > std::numeric_limits<size_t>::max() - static_cast<size_t>(size))
            throw std::length_error("forwarder buffer is too large");
        const size_t end = static_cast<size_t>(offset + size);
        if (end > buf.size())
            buf.resize(end);
        if (size)
            std::memcpy(buf.data() + static_cast<size_t>(offset), data, static_cast<size_t>(size));
        offset += size;
    }
    void seek(u64 where_to) { offset = where_to; }
    auto tell() const { return offset; }
    std::vector<u8> buf;
    u64 offset{};
};

struct NcaEntry {
    NcaEntry(const BufHelper &b, NcmContentType t) : data{b.buf}, type{(u8)t}
    {
        sha256CalculateHash(hash, data.data(), data.size());
    }
    const std::vector<u8> data;
    const u8 type;
    u8 hash[SHA256_HASH_SIZE];
};

struct FileEntry {
    std::string name;
    std::vector<u8> data;
};
using FileEntries = std::vector<FileEntry>;

void add_file_entry(FileEntries &entries, const char *name, const void *data, u64 size)
{
    if (!name || size > std::numeric_limits<size_t>::max() || (size && !data))
        throw std::invalid_argument("invalid forwarder file");
    FileEntry e;
    e.name = name;
    e.data.resize(static_cast<size_t>(size));
    if (size)
        std::memcpy(e.data.data(), data, static_cast<size_t>(size));
    entries.emplace_back(std::move(e));
}
u64 write_padding(BufHelper &buf, u64 off, u64 block)
{
    const u64 size = block - (off % block);
    if (size) {
        std::vector<u8> padding(size);
        buf.write(padding.data(), padding.size());
    }
    return size;
}

u32 align32(u32 offset, u32 alignment)
{
    const u32 mask = ~(alignment - 1);
    return (offset + (alignment - 1)) & mask;
}
u64 align64(u64 offset, u64 alignment)
{
    const u64 mask = ~(u64)(alignment - 1);
    return (offset + (alignment - 1)) & mask;
}

u32 calc_path_hash(u32 parent, const u8 *path, u32 start, u32 path_len)
{
    u32 hash = parent ^ 123456789;
    for (u32 i = 0; i < path_len; i++) {
        hash = (hash >> 5) | (hash << 27);
        hash ^= path[start + i];
    }
    return hash;
}

u32 romfs_get_hash_table_count(u32 num_entries)
{
    if (num_entries < 3)
        return 3;
    else if (num_entries < 19)
        return num_entries | 1;
    u32 count = num_entries;
    while (count % 2 == 0 || count % 3 == 0 || count % 5 == 0 || count % 7 == 0 ||
           count % 11 == 0 || count % 13 == 0 || count % 17 == 0)
        count++;
    return count;
}

void build_romfs_into_file(const FileEntries &entries, BufHelper &buf)
{
    if (entries.size() > std::numeric_limits<u32>::max())
        throw std::length_error("too many RomFS files");
    const u32 fileCount = static_cast<u32>(entries.size());
    const u32 dirHashCount = romfs_get_hash_table_count(1);
    const u32 fileHashCount = romfs_get_hash_table_count(fileCount);
    const u64 dirHashTableSize = sizeof(u32) * dirHashCount;
    const u64 fileHashTableSize = sizeof(u32) * fileHashCount;
    std::vector<u32> dir_hash_table(dirHashCount, ROMFS_ENTRY_EMPTY);
    std::vector<u32> file_hash_table(fileHashCount, ROMFS_ENTRY_EMPTY);
    std::vector<u32> fileOffsets(fileCount);
    std::vector<u64> dataOffsets(fileCount);

    u64 fileTableSize = 0;
    u64 filePartitionSize = 0;
    for (u32 i = 0; i < fileCount; i++) {
        const auto &entry = entries[i];
        if (entry.name.size() < 2 || entry.name[0] != '/' ||
            entry.name.find('/', 1) != std::string::npos ||
            entry.name.size() - 1 > std::numeric_limits<u32>::max() - 3)
            throw std::invalid_argument("invalid root RomFS path");
        const u32 nameSize = static_cast<u32>(entry.name.size() - 1);
        if (fileTableSize > std::numeric_limits<u32>::max() ||
            sizeof(romfs_file) + align32(nameSize, 4) > std::numeric_limits<u32>::max() - fileTableSize)
            throw std::length_error("RomFS file table is too large");
        fileOffsets[i] = static_cast<u32>(fileTableSize);
        fileTableSize += sizeof(romfs_file) + align32(nameSize, 4);
        filePartitionSize = align64(filePartitionSize, 0x10);
        dataOffsets[i] = filePartitionSize;
        if (entry.data.size() > std::numeric_limits<u64>::max() - filePartitionSize)
            throw std::length_error("RomFS data is too large");
        filePartitionSize += entry.data.size();
    }

    std::vector<u8> dirTable(sizeof(romfs_dir));
    std::vector<u8> fileTable(static_cast<size_t>(fileTableSize));
    romfs_dir root{};
    root.parent = 0;
    root.sibling = ROMFS_ENTRY_EMPTY;
    root.childDir = ROMFS_ENTRY_EMPTY;
    root.childFile = fileCount ? fileOffsets[0] : ROMFS_ENTRY_EMPTY;
    const u32 rootHash = calc_path_hash(0, nullptr, 0, 0);
    root.nextHash = dir_hash_table[rootHash % dirHashCount];
    root.nameLen = 0;
    dir_hash_table[rootHash % dirHashCount] = 0;
    std::memcpy(dirTable.data(), &root, sizeof(root));

    for (u32 i = 0; i < fileCount; i++) {
        const auto &source = entries[i];
        const u32 nameSize = static_cast<u32>(source.name.size() - 1);
        romfs_file entry{};
        entry.parent = 0;
        entry.sibling = i + 1 < fileCount ? fileOffsets[i + 1] : ROMFS_ENTRY_EMPTY;
        entry.dataOff = dataOffsets[i];
        entry.dataSize = source.data.size();
        const u32 hash = calc_path_hash(0, reinterpret_cast<const u8 *>(source.name.data()), 1, nameSize);
        entry.nextHash = file_hash_table[hash % fileHashCount];
        entry.nameLen = nameSize;
        file_hash_table[hash % fileHashCount] = fileOffsets[i];
        std::memcpy(fileTable.data() + fileOffsets[i], &entry, sizeof(entry));
        std::memcpy(fileTable.data() + fileOffsets[i] + sizeof(entry), source.name.data() + 1, nameSize);
    }

    romfs_header header{};
    if (filePartitionSize > std::numeric_limits<u64>::max() - ROMFS_FILEPARTITION_OFS - 3)
        throw std::length_error("RomFS offsets are too large");
    header.headerSize = sizeof(header);
    header.fileHashTableSize = fileHashTableSize;
    header.fileTableSize = fileTableSize;
    header.dirHashTableSize = dirHashTableSize;
    header.dirTableSize = dirTable.size();
    header.fileDataOff = ROMFS_FILEPARTITION_OFS;
    header.dirHashTableOff = align64(filePartitionSize + ROMFS_FILEPARTITION_OFS, 4);
    header.dirTableOff = header.dirHashTableOff + dirHashTableSize;
    header.fileHashTableOff = header.dirTableOff + dirTable.size();
    header.fileTableOff = header.fileHashTableOff + fileHashTableSize;

    buf.write(&header, sizeof(header));
    for (u32 i = 0; i < fileCount; i++) {
        buf.seek(dataOffsets[i] + ROMFS_FILEPARTITION_OFS);
        buf.write(entries[i].data.data(), entries[i].data.size());
    }
    buf.seek(header.dirHashTableOff);
    buf.write(dir_hash_table.data(), dirHashTableSize);
    buf.write(dirTable.data(), dirTable.size());
    buf.write(file_hash_table.data(), fileHashTableSize);
    buf.write(fileTable.data(), fileTable.size());
}

std::vector<u8> romfs_build(const FileEntries &entries, u64 *out_size)
{
    BufHelper buf;
    build_romfs_into_file(entries, buf);
    buf.seek(buf.buf.size());
    *out_size = buf.tell();
    write_padding(buf, buf.tell(), IVFC_HASH_BLOCK_SIZE);
    return buf.buf;
}

std::vector<u8> build_pfs0(const FileEntries &entries)
{
    BufHelper buf;
    struct Pfs0Header { u32 magic; u32 total_files; u32 string_table_size; u32 padding; } header{};
    struct Pfs0FileTable { u64 data_offset; u64 data_size; u32 name_offset; u32 padding; };
    std::vector<Pfs0FileTable> file_table(entries.size());
    std::vector<char> string_table;

    u64 string_offset{}, data_offset{};
    for (u32 i = 0; i < entries.size(); i++) {
        file_table[i].data_offset = data_offset;
        file_table[i].data_size = entries[i].data.size();
        file_table[i].name_offset = string_offset;
        file_table[i].padding = 0;
        string_table.resize(string_offset + entries[i].name.length() + 1);
        std::memcpy(string_table.data() + string_offset, entries[i].name.c_str(), entries[i].name.length() + 1);
        data_offset += entries[i].data.size();
        string_offset += entries[i].name.length() + 1;
    }
    string_table.resize((string_table.size() + 0x1F) & ~0x1F);

    header.magic = 0x30534650;
    header.total_files = entries.size();
    header.string_table_size = string_table.size();
    buf.write(&header, sizeof(header));
    buf.write(file_table.data(), sizeof(Pfs0FileTable) * file_table.size());
    buf.write(string_table.data(), string_table.size());
    for (const auto &e : entries)
        buf.write(e.data.data(), e.data.size());
    return buf.buf;
}

std::vector<u8> build_pfs0_hash_table(const std::vector<u8> &pfs0, u32 block_size)
{
    BufHelper buf;
    u8 hash[SHA256_HASH_SIZE];
    u32 read_size = block_size;
    for (u32 i = 0; i < pfs0.size(); i += read_size) {
        if (i + read_size >= pfs0.size())
            read_size = pfs0.size() - i;
        sha256CalculateHash(hash, pfs0.data() + i, read_size);
        buf.write(hash, sizeof(hash));
    }
    return buf.buf;
}

std::vector<u8> build_master_hash(const std::vector<u8> &data)
{
    std::vector<u8> hash(SHA256_HASH_SIZE);
    sha256CalculateHash(hash.data(), data.data(), data.size());
    return hash;
}

void write_nca_padding(BufHelper &buf) { write_padding(buf, buf.tell(), 0x200); }

// AES-128-XTS over the 0xC00-byte header, 0x200 bytes a sector, with
// Nintendo's tweak: the sector number big-endian in its second half (as libnx's
// aes128XtsContextResetSector(..., true)). libnx32 has no AES of its own, so
// OpenSSL does it.
void nca_encrypt_header(nca::Header *header, const u8 *key)
{
#ifdef VISTA_LAUNCHER
    Aes128XtsContext ctx{};
    aes128XtsContextCreate(&ctx, key, key + 0x10, true);
    for (u64 sector = 0; sector < 0xC00 / 0x200; sector++) {
        u8 *const bytes = reinterpret_cast<u8 *>(header) + sector * 0x200;
        aes128XtsContextResetSector(&ctx, sector, true);
        aes128XtsEncrypt(&ctx, bytes, bytes, 0x200);
    }
#else
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    if (!ctx)
        throw std::runtime_error("no cipher context");
    u8 *bytes = reinterpret_cast<u8 *>(header);
    u8 sector_out[0x200];
    for (u64 sector = 0; sector < 0xC00 / 0x200; sector++) {
        u8 tweak[16] = {};
        for (int i = 0; i < 8; i++)
            tweak[15 - i] = static_cast<u8>(sector >> (8 * i));
        int written = 0, final_written = 0;
        if (EVP_EncryptInit_ex(ctx, EVP_aes_128_xts(), nullptr, key, tweak) != 1
            || EVP_EncryptUpdate(ctx, sector_out, &written, bytes + sector * 0x200, 0x200) != 1
            || EVP_EncryptFinal_ex(ctx, sector_out + written, &final_written) != 1 || written + final_written != 0x200) {
            EVP_CIPHER_CTX_free(ctx);
            throw std::runtime_error("NCA header encryption failed");
        }
        std::memcpy(bytes + sector * 0x200, sector_out, sizeof(sector_out));
    }
    EVP_CIPHER_CTX_free(ctx);
#endif
}

void write_nca_section(nca::Header &h, u8 index, u64 start, u64 end)
{
    auto &s = h.fs_table[index];
    s.media_start_offset = start / 0x200;
    s.media_end_offset = end / 0x200;
    s._0x8[0] = 0x1;
}

void write_nca_fs_header_pfs0(nca::Header &h, u8 index, const std::vector<u8> &master_hash, u64 hash_table_size, u32 block_size)
{
    auto &fs = h.fs_header[index];
    fs.version = 0x2;
    fs.fs_type = nca::FileSystemType_PFS0;
    fs.hash_type = nca::HashType_HierarchicalSha256;
    fs.encryption_type = nca::EncryptionType_None;
    fs.hash_data.hierarchical_sha256_data.layer_count = 0x2;
    fs.hash_data.hierarchical_sha256_data.block_size = block_size;
    fs.hash_data.hierarchical_sha256_data.hash_layer.size = hash_table_size;
    std::memcpy(fs.hash_data.hierarchical_sha256_data.master_hash, master_hash.data(), master_hash.size());
    sha256CalculateHash(&h.fs_header_hash[index], &fs, sizeof(fs));
}

void write_nca_fs_header_romfs(nca::Header &h, u8 index)
{
    auto &fs = h.fs_header[index];
    fs.version = 0x2;
    fs.fs_type = nca::FileSystemType_RomFS;
    fs.hash_type = nca::HashType_HierarchicalIntegrity;
    fs.encryption_type = nca::EncryptionType_None;
    fs.hash_data.integrity_meta_info.magic = 0x43465649; // IVFC
    fs.hash_data.integrity_meta_info.version = 0x20000;
    fs.hash_data.integrity_meta_info.master_hash_size = SHA256_HASH_SIZE;
    fs.hash_data.integrity_meta_info.info_level_hash.max_layers = 0x7;
    fs.hash_data.integrity_meta_info.info_level_hash.levels[5].block_size = 0x0E; // 0x4000
    sha256CalculateHash(&h.fs_header_hash[index], &fs, sizeof(fs));
}

void write_nca_pfs0(nca::Header &h, u8 index, const FileEntries &entries, u32 block_size, BufHelper &buf)
{
    const auto pfs0 = build_pfs0(entries);
    const auto pfs0_hash_table = build_pfs0_hash_table(pfs0, block_size);
    const auto pfs0_master_hash = build_master_hash(pfs0_hash_table);

    buf.write(pfs0_hash_table.data(), pfs0_hash_table.size());
    const auto padding_size = write_padding(buf, pfs0_hash_table.size(), PFS0_PADDING_SIZE);

    h.fs_header[index].hash_data.hierarchical_sha256_data.pfs0_layer.offset = pfs0_hash_table.size() + padding_size;
    h.fs_header[index].hash_data.hierarchical_sha256_data.pfs0_layer.size = pfs0.size();

    buf.write(pfs0.data(), pfs0.size());
    write_nca_padding(buf);

    const auto section_start = index == 0 ? sizeof(h) : h.fs_table[index - 1].media_end_offset * 0x200;
    write_nca_section(h, index, section_start, buf.tell());
    write_nca_fs_header_pfs0(h, index, pfs0_master_hash, pfs0_hash_table.size(), block_size);
}

std::vector<u8> ivfc_create_level(const std::vector<u8> &src)
{
    BufHelper buf;
    u8 hash[SHA256_HASH_SIZE];
    u64 read_size = IVFC_HASH_BLOCK_SIZE;
    for (u32 i = 0; i < src.size(); i += read_size) {
        if (i + read_size >= src.size())
            read_size = src.size() - i;
        sha256CalculateHash(hash, src.data() + i, read_size);
        buf.write(hash, sizeof(hash));
    }
    write_padding(buf, buf.tell(), IVFC_HASH_BLOCK_SIZE);
    return buf.buf;
}

void write_nca_romfs(nca::Header &h, u8 index, const FileEntries &entries, BufHelper &buf)
{
    auto &fs = h.fs_header[index];
    auto &meta_info = fs.hash_data.integrity_meta_info;
    auto &info_level_hash = meta_info.info_level_hash;

    std::vector<u8> ivfc[IVFC_MAX_LEVEL];
    ivfc[5] = romfs_build(entries, &info_level_hash.levels[5].hash_data_size);
    for (int b = 4; b >= 0; b--) {
        ivfc[b] = ivfc_create_level(ivfc[b + 1]);
        info_level_hash.levels[b].hash_data_size = ivfc[b].size();
        info_level_hash.levels[b].block_size = 0x0E;
    }
    info_level_hash.levels[0].logical_offset = 0;
    for (int i = 1; i <= 5; i++)
        info_level_hash.levels[i].logical_offset = info_level_hash.levels[i - 1].logical_offset + info_level_hash.levels[i - 1].hash_data_size;

    for (const auto &iv : ivfc)
        buf.write(iv.data(), iv.size());
    write_nca_padding(buf);

    const auto ivfc_master_hash = build_master_hash(ivfc[0]);
    std::memcpy(meta_info.master_hash, ivfc_master_hash.data(), sizeof(meta_info.master_hash));

    const auto section_start = index == 0 ? sizeof(h) : h.fs_table[index - 1].media_end_offset * 0x200;
    write_nca_section(h, index, section_start, buf.tell());
    write_nca_fs_header_romfs(h, index);
}

void write_nca_header_encrypted(nca::Header &h, u64 tid, const u8 *header_key, nca::ContentType type, BufHelper &buf)
{
    h.magic = nca::HeaderMagic;
    h.distribution_type = nca::DistributionType_System;
    h.content_type = type;
    h.program_id = tid;
    h.sdk_version = 0x000C1100;
    h.size = buf.tell();
    nca_encrypt_header(&h, header_key);
    buf.seek(0);
    buf.write(&h, sizeof(h));
}

NcaEntry create_program_nca(u64 tid, const u8 *key, const FileEntries &exefs)
{
    BufHelper buf;
    nca::Header h{};
	buf.write(&h, sizeof(h));
	write_nca_pfs0(h, 0, exefs, PFS0_EXEFS_HASH_BLOCK_SIZE, buf);
	write_nca_header_encrypted(h, tid, key, nca::ContentType_Program, buf);
    return {buf, NcmContentType_Program};
}

NcaEntry create_control_nca(u64 tid, const u8 *key, const FileEntries &romfs)
{
    BufHelper buf;
    nca::Header h{};
    buf.write(&h, sizeof(h));
    write_nca_romfs(h, 0, romfs, buf);
    write_nca_header_encrypted(h, tid, key, nca::ContentType_Control, buf);
    return {buf, NcmContentType_Control};
}

struct MetaResult {
    std::vector<u8> nca;
    u8 hash[SHA256_HASH_SIZE]{};
    NcmContentMetaKey key{};
    FwdContentStorageRecord record{};
    std::vector<u8> data;
    std::vector<NcmContentId> contentIds;
};

MetaResult create_meta_nca(u64 tid, const u8 *key, NcmStorageId storage_id, const std::vector<NcaEntry> &ncas)
{
    constexpr u64 maxContentSize=(UINT64_C(1)<<40)-1;
    if (ncas.empty() || ncas.size() > static_cast<size_t>(std::numeric_limits<u16>::max())-1)
        return {};
    CnmtHeader cnmt_header{};
    NcmApplicationMetaExtendedHeader cnmt_extended{};
    std::vector<NcmPackagedContentInfo> packaged_content_info(ncas.size());
    u8 digest[0x20]{};

    cnmt_header.title_id = tid;
    cnmt_header.title_version = 0;
    cnmt_header.meta_type = NcmContentMetaType_Application;
    cnmt_header.meta_header.extended_header_size = sizeof(cnmt_extended);
    cnmt_header.meta_header.content_count = static_cast<u16>(ncas.size());
    cnmt_header.meta_header.content_meta_count = 0x1;
    cnmt_header.meta_header.attributes = 0x0;
    cnmt_header.meta_header.storage_id = storage_id;
    cnmt_extended.patch_id = cnmt_header.title_id | 0x800;

    for (size_t i = 0; i < ncas.size(); i++) {
        if(ncas[i].data.size()>maxContentSize)return {};
        std::memcpy(packaged_content_info[i].hash, ncas[i].hash, sizeof(packaged_content_info[i].hash));
        std::memcpy(&packaged_content_info[i].info.content_id, ncas[i].hash, sizeof(packaged_content_info[i].info.content_id));
        packaged_content_info[i].info.content_type = ncas[i].type;
        ncmU64ToContentInfoSize(ncas[i].data.size(), &packaged_content_info[i].info);
    }

    BufHelper cnmt_buf;
    cnmt_buf.write(&cnmt_header, sizeof(cnmt_header));
    cnmt_buf.write(&cnmt_extended, sizeof(cnmt_extended));
    cnmt_buf.write(packaged_content_info.data(), packaged_content_info.size()*sizeof(packaged_content_info[0]));
    cnmt_buf.write(digest, sizeof(digest));

    FileEntries cnmt;
    char cnmt_name[34];
    std::snprintf(cnmt_name, sizeof(cnmt_name), "Application_%016llX.cnmt", static_cast<unsigned long long>(tid));
    add_file_entry(cnmt, cnmt_name, cnmt_buf.buf.data(), cnmt_buf.buf.size());

    BufHelper buf;
    nca::Header h{};
    buf.write(&h, sizeof(h));
    write_nca_pfs0(h, 0, cnmt, PFS0_META_HASH_BLOCK_SIZE, buf);
    write_nca_header_encrypted(h, tid, key, nca::ContentType_Meta, buf);

    NcaEntry nca_entry{buf, NcmContentType_Meta};

    MetaResult r;
    r.nca = nca_entry.data;
    std::memcpy(r.hash, nca_entry.hash, sizeof(r.hash));

    NcmContentMetaHeader out_header = cnmt_header.meta_header;
    out_header.content_count++; // + meta itself
    out_header.storage_id = 0;

    r.key.id = cnmt_header.title_id;
    r.key.version = cnmt_header.title_version;
    r.key.type = cnmt_header.meta_type;
    r.key.install_type = NcmContentInstallType_Full;

    r.record.key = r.key;
    r.record.storage_id = storage_id;

    std::vector<NcmContentInfo> contentInfos(ncas.size()+1);
    std::memcpy(&contentInfos[0].content_id,nca_entry.hash,sizeof(contentInfos[0].content_id));
    contentInfos[0].content_type=nca_entry.type;contentInfos[0].attr=0;
    ncmU64ToContentInfoSize(nca_entry.data.size(),&contentInfos[0]);contentInfos[0].id_offset=0;
    for(size_t index=0;index<packaged_content_info.size();index++)contentInfos[index+1]=packaged_content_info[index].info;
    BufHelper metadata;metadata.write(&out_header,sizeof(out_header));metadata.write(&cnmt_extended,sizeof(cnmt_extended));
    metadata.write(contentInfos.data(),contentInfos.size()*sizeof(contentInfos[0]));
    r.data=std::move(metadata.buf);r.contentIds.reserve(contentInfos.size());
    for(const NcmContentInfo &info:contentInfos)r.contentIds.push_back(info.content_id);
    return r;
}

bool npdm_patch_kc(std::vector<u8> &npdm, u32 off, u32 size, u32 bitmask, u32 value)
{
    if ((size & 3) != 0 || off > npdm.size() || size > npdm.size() - off)
        return false;
    const u32 pattern = BIT(bitmask) - 1;
    const u32 mask = BIT(bitmask) | pattern;
    for (u32 i = 0; i < size; i += 4) {
        u32 cup;
        std::memcpy(&cup, npdm.data() + off + i, sizeof(cup));
        if ((cup & mask) == pattern) {
            cup = value | pattern;
            std::memcpy(npdm.data() + off + i, &cup, sizeof(cup));
            return true;
        }
    }
    return false;
}

bool patch_npdm(std::vector<u8> &npdm, u64 tid)
{
    if (npdm.size() < sizeof(npdm::Meta))
        return false;
    npdm::Meta meta{};
    npdm::Aci0 aci0{};
    npdm::Acid acid{};
    std::memcpy(&meta, npdm.data(), sizeof(meta));
    if (meta.aci0_offset > npdm.size() || sizeof(aci0) > npdm.size() - meta.aci0_offset ||
        meta.acid_offset > npdm.size() || sizeof(acid) > npdm.size() - meta.acid_offset)
        return false;
    std::memcpy(&aci0, npdm.data() + meta.aci0_offset, sizeof(aci0));
    std::memcpy(&acid, npdm.data() + meta.acid_offset, sizeof(acid));
    const u64 aciKacOffset = static_cast<u64>(meta.aci0_offset) + aci0.kac_offset;
    const u64 acidKacOffset = static_cast<u64>(meta.acid_offset) + acid.kac_offset;
    if (aciKacOffset > npdm.size() || aci0.kac_size > npdm.size() - aciKacOffset ||
        acidKacOffset > npdm.size() || acid.kac_size > npdm.size() - acidKacOffset)
        return false;

    aci0.program_id = tid;
    acid.program_id_min = tid;
    acid.program_id_max = tid;

    // Kernel flags, four-core form: cpu ids 0..3 and a thread-priority ceiling
    // of 63, which is core 3's preemption priority (cores 0..2 use 59). Both
    // halves are required - granting the core without the ceiling leaves core 3
    // unable to preempt, which is what starves system services there. Written
    // here as well as in the manifest so a shortcut is correct even if the
    // prebuilt hbl.npdm in romfs was produced from an older one. The low nibble
    // marks the capability and npdm_patch_kc restores it.
    constexpr u32 kernel_flags_four_core = ((((3u << 8) | 0u) << 6 | 28u) << 6 | 63u) << 4;
    static_assert((kernel_flags_four_core | 0x7) == 0x030073F7);
    if (!npdm_patch_kc(npdm, static_cast<u32>(aciKacOffset), aci0.kac_size, 3, kernel_flags_four_core) ||
        !npdm_patch_kc(npdm, static_cast<u32>(acidKacOffset), acid.kac_size, 3, kernel_flags_four_core))
        return false;

    // Atmosphere 1.8+ requires bit 19 in both KAC sections. If the version cannot
    // be read we must not guess: a shortcut built with the wrong capability set
    // installs cleanly and then crashes the console when it is launched, so fail
    // the install here instead.
    u64 raw_ver = 0;
    Result spl_rc = splInitialize();
    if (R_SUCCEEDED(spl_rc)) {
        spl_rc = splGetConfig((SplConfigItem)65000 /* ExosphereApiVersion */, &raw_ver);
        splExit();
    }
    if (R_FAILED(spl_rc))
        return false;
    const u32 ver = static_cast<u32>((raw_ver >> 40) & 0xFFFFFF);
    if (ver >= MAKEHOSVERSION(1, 8, 0)) {
        if (!npdm_patch_kc(npdm, static_cast<u32>(aciKacOffset), aci0.kac_size, 16, BIT(19)) ||
            !npdm_patch_kc(npdm, static_cast<u32>(acidKacOffset), acid.kac_size, 16, BIT(19)))
            return false;
    }

    std::memcpy(npdm.data(), &meta, sizeof(meta));
    std::memcpy(npdm.data() + meta.aci0_offset, &aci0, sizeof(aci0));
    std::memcpy(npdm.data() + meta.acid_offset, &acid, sizeof(acid));
    return true;
}

void copy_nacp_text(char *destination, size_t destinationSize, const std::string &source)
{
    if (!destination || destinationSize == 0)
        return;
    std::string clean;
    clean.reserve(source.size());
    for (unsigned char byte : source)
        if (byte >= 0x20 && byte != 0x7f)
            clean.push_back(static_cast<char>(byte));
    size_t length = std::min(clean.size(), destinationSize - 1);
    while (length > 0 && length < clean.size() &&
           (static_cast<unsigned char>(clean[length]) & 0xc0) == 0x80)
        --length;
    std::memset(destination, 0, destinationSize);
    if (length)
        std::memcpy(destination, clean.data(), length);
}

void patch_nacp(NacpStruct &nacp, const std::string &name, const std::string &publisher, u64 tid)
{
    // first in the struct; libnx's versions name them differently
    for (NacpLanguageEntry &lang : std::span(reinterpret_cast<NacpLanguageEntry *>(&nacp), 16)) {
        if (!name.empty())
            copy_nacp_text(lang.name, sizeof(lang.name), name);
        copy_nacp_text(lang.author, sizeof(lang.author), publisher); // the line under the name
    }
    nacp.startup_user_account = 0x00;
    nacp.user_account_switch_lock = 0x00;
    nacp.add_on_content_registration_type = 0x01;
    nacp.screenshot = 0;
    nacp.video_capture = 0x2;
    nacp.logo_type = 0x2;
    nacp.logo_handling = 0x0;
    nacp.data_loss_confirmation = 0x0;
    nacp.required_network_service_license_on_launch = 0x0;
    nacp.application_error_code_category = 0;
    nacp.presence_group_id = tid;
    nacp.save_data_owner_id = tid;
    nacp.pseudo_device_id_seed = tid;
    nacp.add_on_content_base_id = tid ^ 0x1000;
    for (auto &id : nacp.local_communication_id)
        id = tid;
    nacp.play_log_policy = 0x0;
    nacp.play_log_query_capability = 0x0;
    nacp.user_account_save_data_size = 0x0;
    nacp.user_account_save_data_journal_size = 0x0;
    nacp.device_save_data_size = 0x0;
    nacp.device_save_data_journal_size = 0x0;
    nacp.user_account_save_data_size_max = 0x0;
    nacp.user_account_save_data_journal_size_max = 0x0;
    nacp.device_save_data_size_max = 0x0;
    nacp.device_save_data_journal_size_max = 0x0;
}

#ifndef VISTA_LAUNCHER
void append_bytes(void *context, void *data, int size)
{
    auto *out = static_cast<std::vector<u8> *>(context);
    const auto *bytes = static_cast<const u8 *>(data);
    out->insert(out->end(), bytes, bytes + size);
}

// The game's icon0.png, scaled into the HOME menu's 256x256 JPEG (bilinear).
// Transparent parts go over white turning to a pale sky at the bottom, as the
// Vita shows such an icon on its bubble (over black, a bird on nothing became
// a black square).
bool makeNacpIcon(const std::string &src, std::vector<u8> &out)
{
    const vfe::Image image = vfe::load_image(src);
    if (!image)
        return false;
    constexpr int size = 256;
    std::vector<u8> rgb(size * size * 3);
    const auto at = [&](int px, int py, int c) {
        return static_cast<float>(image.rgba[(static_cast<size_t>(py) * image.width + px) * 4 + c]);
    };
    for (int y = 0; y < size; y++) {
        const float sy = std::clamp((y + 0.5f) * image.height / size - 0.5f, 0.f, image.height - 1.f);
        const int y0 = static_cast<int>(sy), y1 = std::min(y0 + 1, image.height - 1);
        const float fy = sy - y0;
        for (int x = 0; x < size; x++) {
            const float sx = std::clamp((x + 0.5f) * image.width / size - 0.5f, 0.f, image.width - 1.f);
            const int x0 = static_cast<int>(sx), x1 = std::min(x0 + 1, image.width - 1);
            const float fx = sx - x0;
            float c[4];
            for (int k = 0; k < 4; k++) {
                const float top = at(x0, y0, k) + (at(x1, y0, k) - at(x0, y0, k)) * fx;
                const float bottom = at(x0, y1, k) + (at(x1, y1, k) - at(x0, y1, k)) * fx;
                c[k] = top + (bottom - top) * fy;
            }
            const float alpha = c[3] / 255.f;
            const float t = y / static_cast<float>(size - 1);
            const float backing[3] = { 255.f - 26.f * t, 255.f - 12.f * t, 255.f - 4.f * t };
            for (int k = 0; k < 3; k++)
                rgb[(static_cast<size_t>(y) * size + x) * 3 + k]
                    = static_cast<u8>(std::clamp(c[k] * alpha + backing[k] * (1.f - alpha) + 0.5f, 0.f, 255.f));
        }
    }
    out.clear();
    const bool ok = stbi_write_jpg_to_func(append_bytes, &out, size, size, 3, rgb.data(), 90) != 0;
    return ok && !out.empty() && out.size() < 0x20000;
}
#endif

constexpr Result kForwarderIoError = MAKERESULT(299, 1);

// The screen shows one code for every file problem of a shortcut: boot.log says which.
Result io_fail(const char *what, const std::string &path = {})
{
    const int error = errno;
    switch32_boot_note("shortcut: %s %s failed (errno %d)", what, path.c_str(), error);
    return kForwarderIoError;
}

enum class ForwarderStage {
    Launcher,
    CryptoService,
    ContentService,
    ApplicationService,
    HeaderKey,
    Configuration,
    Permissions,
    Build,
    Content,
    Metadata,
    ConfigurationCommit,
    ApplicationRecord,
};

bool queryRegularFile(const std::string &path, bool &exists)
{
    struct stat st{};
    if (stat(path.c_str(), &st) == 0) {
        exists = true;
        return S_ISREG(st.st_mode);
    }
    exists = false;
    return errno == ENOENT;
}

bool validateForwarderConfig(const std::string &path)
{
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 3 || st.st_size > 2046)
        return false;
    std::vector<char> data(static_cast<size_t>(st.st_size));
    FILE *file = fopen(path.c_str(), "rb");
    if (!file)
        return false;
    bool read = fread(data.data(), 1, data.size(), file) == data.size() && !ferror(file);
    if (fclose(file) != 0)
        read = false;
    if (!read)
        return false;
    const auto first = std::find(data.begin(), data.end(), '\0');
    if (first == data.end() || first == data.begin() ||
        static_cast<size_t>(first - data.begin()) >= FS_MAX_PATH)
        return false;
    const auto second = std::find(first + 1, data.end(), '\0');
    return second != data.end() && second == data.end() - 1 && second != first + 1;
}


std::string resolveLauncherPath()
{
    std::vector<std::string> candidates;
    // The NRO this Vista was started from (it may not be in sdmc:/switch/vista), then the usual places.
    char started[FS_MAX_PATH];
    if (switch32_vista_nro(started, sizeof started) == 0)
        candidates.emplace_back(started);
    candidates.emplace_back(kLauncherNro);
    candidates.emplace_back(kOldLauncherNro);

    for (std::string path : candidates) {
        if (path.rfind("/switch/", 0) == 0)
            path.insert(0, "sdmc:");
        if (path.rfind("sdmc:/", 0) != 0 || path.size() >= FS_MAX_PATH ||
            path.find_first_of("\"\\\r\n") != std::string::npos ||
            std::any_of(path.begin(),path.end(),[](unsigned char c){return c<0x20||c==0x7f;}))
            continue;
        std::string extension = path.size() >= 4 ? path.substr(path.size() - 4) : std::string();
        std::transform(extension.begin(), extension.end(), extension.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        bool exists = false;
        if (extension == ".nro" && queryRegularFile(path, exists) && exists)
            return path;
    }
    return {};
}

struct ForwarderConfigTransaction
{
    std::string path;
    std::string temp;
    std::string backup;
    bool hadPrevious{};
    bool installed{};
    bool completed{};

    ~ForwarderConfigTransaction()
    {
        if (!completed)
            (void)rollback();
    }

    Result stage(u64 tid, const std::string &nroPath, const std::string &args)
    {
        struct stat directoryStat{};
        if (mkdir("sdmc:/switch/vista/forwarders", 0777) != 0 &&
            (errno != EEXIST || stat("sdmc:/switch/vista/forwarders", &directoryStat) != 0 ||
             !S_ISDIR(directoryStat.st_mode)))
            return io_fail("making the folder", "sdmc:/switch/vista/forwarders");

        char pathBuffer[128];
        const int length = snprintf(pathBuffer, sizeof(pathBuffer),
            "sdmc:/switch/vista/forwarders/%016llx.cfg", static_cast<unsigned long long>(tid));
        if (length < 0 || static_cast<size_t>(length) >= sizeof(pathBuffer))
            return io_fail("naming the .cfg");
        path = pathBuffer;
        temp = path + ".tmp";
        backup = path + ".old";

        bool currentExists = false, backupExists = false, tempExists = false;
        if (!queryRegularFile(path, currentExists) || !queryRegularFile(backup, backupExists) ||
            !queryRegularFile(temp, tempExists))
            return io_fail("reading", path);
        // What an earlier attempt left. A .cfg that can't be read is of no use to anything
        // (it belongs to this game's shortcut only): it goes, and the new one is written fresh.
        const bool currentValid = currentExists && validateForwarderConfig(path);
        const bool backupValid = backupExists && validateForwarderConfig(backup);
        if (currentExists && !currentValid) {
            switch32_boot_note("shortcut: replacing the unreadable %s", path.c_str());
            if (remove(path.c_str()) != 0)
                return io_fail("removing", path);
            currentExists = false;
        }
        if (backupExists && (!backupValid || currentExists)) {
            if (remove(backup.c_str()) != 0)
                return io_fail("removing", backup);
            backupExists = false;
        }
        if (!currentExists && backupExists) {
            if (rename(backup.c_str(), path.c_str()) != 0)
                return io_fail("restoring", backup);
            currentExists = true;
        }
        if (R_FAILED(fsdevCommitDevice("sdmc")))
            return io_fail("committing the SD card");
        if (tempExists && remove(temp.c_str()) != 0)
            return io_fail("removing", temp);
        hadPrevious = currentExists;

        FILE *file = fopen(temp.c_str(), "wb");
        if (!file)
            return io_fail("creating", temp);
        bool ok = fwrite(nroPath.c_str(), 1, nroPath.size() + 1, file) == nroPath.size() + 1 &&
                  fwrite(args.c_str(), 1, args.size() + 1, file) == args.size() + 1;
        if (fflush(file) != 0 || fsync(fileno(file)) != 0)
            ok = false;
        if (fclose(file) != 0)
            ok = false;
        if (!ok) {
            const Result rc = io_fail("writing", temp);
            remove(temp.c_str());
            return rc;
        }
        if (!validateForwarderConfig(temp)) {
            const Result rc = io_fail("checking", temp);
            remove(temp.c_str());
            return rc;
        }
        if (R_FAILED(fsdevCommitDevice("sdmc"))) {
            const Result rc = io_fail("committing the SD card");
            remove(temp.c_str());
            return rc;
        }
        return 0;
    }

    Result commit()
    {
        if (!validateForwarderConfig(temp))
            return io_fail("checking", temp);
        bool backupExists = false;
        if (!queryRegularFile(backup, backupExists) ||
            (backupExists && remove(backup.c_str()) != 0))
            return io_fail("removing", backup);
        if (hadPrevious && rename(path.c_str(), backup.c_str()) != 0)
            return io_fail("keeping the old", path);
        if (rename(temp.c_str(), path.c_str()) != 0) {
            const Result rc = io_fail("renaming", temp);
            if (hadPrevious)
                rename(backup.c_str(), path.c_str());
            return rc;
        }
        installed = true;
        if (R_FAILED(fsdevCommitDevice("sdmc"))) {
            rollback();
            return kForwarderIoError;
        }
        if (!validateForwarderConfig(path)) {
            rollback();
            return kForwarderIoError;
        }
        return 0;
    }

    Result rollback()
    {
        bool ok = temp.empty() || remove(temp.c_str()) == 0 || errno == ENOENT;
        if (!installed)
            return ok ? 0 : kForwarderIoError;
        if (remove(path.c_str()) != 0 && errno != ENOENT)
            ok = false;
        if (hadPrevious && rename(backup.c_str(), path.c_str()) != 0)
            ok = false;
        installed = false;
        if (R_FAILED(fsdevCommitDevice("sdmc")))
            ok = false;
        return ok ? 0 : kForwarderIoError;
    }

    Result finish()
    {
        bool ok = (temp.empty() || remove(temp.c_str()) == 0 || errno == ENOENT) &&
                  (backup.empty() || remove(backup.c_str()) == 0 || errno == ENOENT);
        completed = true;
        installed = false;
        if (R_FAILED(fsdevCommitDevice("sdmc")))
            ok = false;
        return ok ? 0 : kForwarderIoError;
    }
};

struct ForwarderWriteItem
{
    const u8 *data;
    size_t size;
    const u8 *hash;
};

void removeRegisteredContent(NcmStorageId storageId, const std::vector<NcmContentId> &contentIds)
{
    if (contentIds.empty())
        return;
    NcmContentStorage storage{};
    if (R_FAILED(ncmOpenContentStorage(&storage, storageId)))
        return;
    for (const auto &contentId : contentIds)
        ncmContentStorageDelete(&storage, &contentId);
    ncmContentStorageClose(&storage);
}

struct RegisteredContentGuard
{
    NcmStorageId storageId;
    const std::vector<NcmContentId> &contentIds;
    bool active{true};

    ~RegisteredContentGuard()
    {
        if (active)
            removeRegisteredContent(storageId, contentIds);
    }

    void release() { active = false; }
};

Result registerContent(NcmStorageId storageId, const std::vector<ForwarderWriteItem> &items,
                       std::vector<NcmContentId> &createdContent)
{
    NcmContentStorage storage{};
    Result rc = ncmOpenContentStorage(&storage, storageId);
    if (R_FAILED(rc))
        return rc;

    for (const auto &item : items) {
        if (item.size > static_cast<size_t>(std::numeric_limits<s64>::max())) {
            rc = kForwarderIoError;
            break;
        }
        NcmContentId contentId{};
        std::memcpy(&contentId, item.hash, sizeof(contentId));
        bool alreadyPresent = false;
        rc = ncmContentStorageHas(&storage, &alreadyPresent, &contentId);
        if (R_FAILED(rc))
            break;
        if (alreadyPresent)
            continue;

        NcmPlaceHolderId placeholderId{};
        bool placeholderCreated = false;
        rc = ncmContentStorageGeneratePlaceHolderId(&storage, &placeholderId);
        if (R_SUCCEEDED(rc)) {
            ncmContentStorageDeletePlaceHolder(&storage, &placeholderId);
            rc = ncmContentStorageCreatePlaceHolder(&storage, &contentId, &placeholderId,
                                                     static_cast<s64>(item.size));
            placeholderCreated = R_SUCCEEDED(rc);
        }
        if (R_SUCCEEDED(rc))
            rc = ncmContentStorageWritePlaceHolder(&storage, &placeholderId, 0, item.data, item.size);
        if (R_SUCCEEDED(rc) && hosversionAtLeast(3, 0, 0))
            rc = ncmContentStorageFlushPlaceHolder(&storage);
        if (R_SUCCEEDED(rc))
            rc = ncmContentStorageRegister(&storage, &contentId, &placeholderId);
        if (R_FAILED(rc)) {
            if (placeholderCreated)
                ncmContentStorageDeletePlaceHolder(&storage, &placeholderId);
            break;
        }
        createdContent.push_back(contentId);
    }
    ncmContentStorageClose(&storage);
    if (R_FAILED(rc))
        removeRegisteredContent(storageId, createdContent);
    return rc;
}

struct ContentMetaBackup
{
    bool existed{};
    std::vector<u8> data;
    std::vector<NcmContentId> contentIds;
};

bool contentIdsEqual(const NcmContentId &left,const NcmContentId &right){
    return std::memcmp(&left,&right,sizeof(left))==0;
}
bool containsContentId(const std::vector<NcmContentId> &ids,const NcmContentId &id){
    return std::any_of(ids.begin(),ids.end(),[&](const NcmContentId &candidate){return contentIdsEqual(candidate,id);});
}

Result snapshotContentIds(NcmContentMetaDatabase &database,const NcmContentMetaKey &key,
                          const std::vector<u8> &metadata,std::vector<NcmContentId> &ids){
    if(metadata.size()<sizeof(NcmContentMetaHeader))return kForwarderIoError;
    NcmContentMetaHeader header{};std::memcpy(&header,metadata.data(),sizeof(header));
    const size_t prefix=sizeof(header)+header.extended_header_size;
    if(prefix<sizeof(header)||header.content_count>(SIZE_MAX-prefix)/sizeof(NcmContentInfo)||
       prefix+header.content_count*sizeof(NcmContentInfo)>metadata.size())return kForwarderIoError;
    ids.clear();if(!header.content_count)return 0;
    std::vector<NcmContentInfo> infos(header.content_count);s32 written=0;
    Result result=ncmContentMetaDatabaseListContentInfo(&database,&written,infos.data(),
      static_cast<s32>(infos.size()),&key,0);
    if(R_FAILED(result))return result;
    if(written!=static_cast<s32>(infos.size()))return kForwarderIoError;
    ids.reserve(infos.size());for(const NcmContentInfo &info:infos)ids.push_back(info.content_id);
    return 0;
}

Result snapshotContentMeta(NcmContentMetaDatabase &database,const NcmContentMetaKey &key,
                           ContentMetaBackup &backup){
    backup={};Result result=ncmContentMetaDatabaseHas(&database,&backup.existed,&key);
    if(R_FAILED(result)||!backup.existed)return result;
    u64 size=0;result=ncmContentMetaDatabaseGetSize(&database,&size,&key);
    if(R_SUCCEEDED(result)&&(size==0||size>1024*1024))result=kForwarderIoError;
    if(R_FAILED(result))return result;
    backup.data.resize(static_cast<size_t>(size));u64 received=0;
    result=ncmContentMetaDatabaseGet(&database,&key,&received,backup.data.data(),backup.data.size());
    if(R_SUCCEEDED(result)&&received!=backup.data.size())result=kForwarderIoError;
    if(R_SUCCEEDED(result))result=snapshotContentIds(database,key,backup.data,backup.contentIds);
    return result;
}

Result restoreContentMeta(NcmContentMetaDatabase &database, const NcmContentMetaKey &key,
                          const ContentMetaBackup &backup)
{
    Result rc = backup.existed
        ? ncmContentMetaDatabaseSet(&database, &key, backup.data.data(), backup.data.size())
        : ncmContentMetaDatabaseRemove(&database, &key);
    if (R_SUCCEEDED(rc))
        rc = ncmContentMetaDatabaseCommit(&database);
    return rc;
}

Result installContentMeta(NcmStorageId storageId, const MetaResult &meta,
                          ContentMetaBackup &backup, bool &safeToRemoveContent)
{
    if(meta.data.empty())return kForwarderIoError;
    safeToRemoveContent = true;
    NcmContentMetaDatabase database{};
    Result rc = ncmOpenContentMetaDatabase(&database, storageId);
    if (R_FAILED(rc))
        return rc;

    bool snapshotReady = false;
    bool writeAttempted = false;
    rc = snapshotContentMeta(database,meta.key,backup);
    if (R_SUCCEEDED(rc)) {
        snapshotReady = true;
        writeAttempted = true;
        rc = ncmContentMetaDatabaseSet(&database, &meta.key, meta.data.data(), meta.data.size());
    }
    if (R_SUCCEEDED(rc))
        rc = ncmContentMetaDatabaseCommit(&database);
    if (R_FAILED(rc) && snapshotReady && writeAttempted &&
        R_FAILED(restoreContentMeta(database, meta.key, backup)))
        safeToRemoveContent = false;
    ncmContentMetaDatabaseClose(&database);
    return rc;
}

std::vector<NcmContentId> findReplacedContent(const std::vector<NcmContentId> &previous,
                                               const std::vector<NcmContentId> &current){
    std::vector<NcmContentId> replaced;for(const NcmContentId &id:previous)
      if(!containsContentId(current,id)&&!containsContentId(replaced,id))replaced.push_back(id);
    return replaced;
}

void removeOrphanedContent(NcmStorageId storageId,const std::vector<NcmContentId> &ids){
    if(ids.empty())return;
    NcmContentMetaDatabase database{};if(R_FAILED(ncmOpenContentMetaDatabase(&database,storageId)))return;
    NcmContentStorage storage{};if(R_FAILED(ncmOpenContentStorage(&storage,storageId))){ncmContentMetaDatabaseClose(&database);return;}
    for(const NcmContentId &id:ids){bool orphaned=false;
      if(R_FAILED(ncmContentMetaDatabaseLookupOrphanContent(&database,&orphaned,&id,1)))break;
      if(!orphaned)continue;
      bool present=false;
      if(R_FAILED(ncmContentStorageHas(&storage,&present,&id)))break;
      if(present&&R_FAILED(ncmContentStorageDelete(&storage,&id)))break;}
    ncmContentStorageClose(&storage);ncmContentMetaDatabaseClose(&database);
}

bool rollbackContentMeta(NcmStorageId storageId, const NcmContentMetaKey &key,
                         const ContentMetaBackup &backup)
{
    NcmContentMetaDatabase database{};
    if (R_FAILED(ncmOpenContentMetaDatabase(&database, storageId)))
        return false;
    const Result rc = restoreContentMeta(database, key, backup);
    ncmContentMetaDatabaseClose(&database);
    return R_SUCCEEDED(rc);
}

std::string old_core_path(u64 tid, const char *file)
{
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/atmosphere/contents/%016llX%s", static_cast<unsigned long long>(tid), file);
    return path;
}

// Until RC13 the core lay in the title's ExeFS override, which Atmosphere starts instead of the title's own program.
void remove_old_core(u64 tid)
{
    remove(old_core_path(tid, "/exefs.nsp").c_str());
    rmdir(old_core_path(tid, "").c_str());
}

Result install_forwarder(const std::string &gameKey, const std::string &name,
                         const std::vector<u8> &nsoData, std::vector<u8> npdmData, NacpStruct nacp,
                         const std::vector<u8> &iconJpeg, ForwarderStage &stage)
{
    constexpr NcmStorageId storageId = NcmStorageId_SdCard;
    u8 headerKey[0x20];
    stage = ForwarderStage::HeaderKey;
    FWD_TRY(derive_header_key(headerKey));

    stage = ForwarderStage::Launcher;
    const std::string nroPath = resolveLauncherPath();
    if (nroPath.empty())
        return io_fail("finding Vista's NRO", kLauncherNro);
    switch32_boot_note("shortcut: %s starts %s", gameKey.c_str(), nroPath.c_str());
    stage = ForwarderStage::Configuration;
    const bool quotePath = nroPath.find_first_of(" \t") != std::string::npos;
    const std::string args = (quotePath ? "\"" + nroPath + "\"" : nroPath) + (gameKey == kVistaKey ? "" : " -r " + gameKey);
    if (nroPath.empty() || nroPath.size() >= FS_MAX_PATH ||
        nroPath.size() + args.size() + 2 > 2046)
        return io_fail("fitting the path in the .cfg", nroPath);

    const u64 tid = switch_shortcut_tid(gameKey);

    ForwarderConfigTransaction config;
    FWD_TRY(config.stage(tid, nroPath, args));

    stage = ForwarderStage::Permissions;
    if (!patch_npdm(npdmData, tid)) {
        config.rollback();
        return kForwarderIoError;
    }
    stage = ForwarderStage::Build;
    std::vector<NcaEntry> ncaEntries;
    {
        FileEntries exefs;
        add_file_entry(exefs, "main", nsoData.data(), nsoData.size());
        add_file_entry(exefs, "main.npdm", npdmData.data(), npdmData.size());
        ncaEntries.emplace_back(create_program_nca(tid, headerKey, exefs));
    }
    {
        patch_nacp(nacp, name, gameKey == kVistaKey ? "aks796, naga" : "Vista", tid);
        if (gameKey == kVistaKey)
            copy_nacp_text(nacp.display_version, sizeof(nacp.display_version), VISTA_VERSION);
        FileEntries romfs;
        add_file_entry(romfs, "/control.nacp", &nacp, sizeof(nacp));
        add_file_entry(romfs, "/icon_AmericanEnglish.dat", iconJpeg.data(), iconJpeg.size());
        ncaEntries.emplace_back(create_control_nca(tid, headerKey, romfs));
    }
    const auto meta = create_meta_nca(tid, headerKey, storageId, ncaEntries);
    if (meta.nca.empty()) {
        config.rollback();
        return kForwarderIoError;
    }

    std::vector<ForwarderWriteItem> writeItems;
    for (const auto &entry : ncaEntries)
        writeItems.push_back({entry.data.data(), entry.data.size(), entry.hash});
    writeItems.push_back({meta.nca.data(), meta.nca.size(), meta.hash});

    std::vector<NcmContentId> createdContent;
    stage = ForwarderStage::Content;
    Result rc = registerContent(storageId, writeItems, createdContent);
    if (R_FAILED(rc)) {
        config.rollback();
        return rc;
    }
    RegisteredContentGuard contentGuard{storageId, createdContent};

    ContentMetaBackup metaBackup;
    bool safeToRemoveContent = true;
    stage = ForwarderStage::Metadata;
    rc = installContentMeta(storageId, meta, metaBackup, safeToRemoveContent);
    if (R_FAILED(rc)) {
        if (!safeToRemoveContent)
            contentGuard.release();
        config.rollback();
        return rc;
    }
    contentGuard.release();

    stage = ForwarderStage::ConfigurationCommit;
    rc = config.commit();
    if (R_FAILED(rc)) {
        const bool restored = rollbackContentMeta(storageId, meta.key, metaBackup);
        if (restored)
            removeRegisteredContent(storageId, createdContent);
        config.rollback();
        return rc;
    }

    stage = ForwarderStage::ApplicationRecord;
    ns_delete_application_record(tid); // none yet on a first make
    rc = ns_push_application_record(tid, &meta.record, 1);
    if (R_FAILED(rc)) {
        config.rollback();
        const bool restored = rollbackContentMeta(storageId, meta.key, metaBackup);
        ns_delete_application_record(tid);
        if (restored && metaBackup.existed) {
            FwdContentStorageRecord oldRecord{meta.key, static_cast<u8>(storageId), {0}};
            ns_push_application_record(tid, &oldRecord, 1);
        }
        if (restored)
            removeRegisteredContent(storageId, createdContent);
        return rc;
    }

    ns_invalidate_control_cache(tid);
    stage = ForwarderStage::ConfigurationCommit;
    rc = config.finish();
    if (R_FAILED(rc))
        return rc;
    removeOrphanedContent(storageId,findReplacedContent(metaBackup.contentIds,meta.contentIds));
    remove_old_core(tid);
    return 0;
}

const char *forwarderStageError(ForwarderStage stage)
{
    switch (stage) {
    case ForwarderStage::Launcher: return "Vista's NRO was not found (it goes in sdmc:/switch/vista/vista.nro)";
    case ForwarderStage::CryptoService: return "Could not initialize the console crypto service";
    case ForwarderStage::ContentService: return "Could not initialize SD content services";
    case ForwarderStage::ApplicationService: return "Could not initialize HOME Menu application services";
    case ForwarderStage::HeaderKey: return "Could not derive the forwarder header key";
    case ForwarderStage::Configuration: return "Could not stage the shortcut launch configuration";
    case ForwarderStage::Permissions: return "Could not read the Atmosphere version or patch the shortcut's permissions";
    case ForwarderStage::Build: return "Could not build the shortcut content";
    case ForwarderStage::Content: return "Could not write shortcut content to the SD card";
    case ForwarderStage::Metadata: return "Could not register shortcut metadata";
    case ForwarderStage::ConfigurationCommit: return "Could not commit the shortcut launch configuration";
    case ForwarderStage::ApplicationRecord: return "Could not register the shortcut with HOME Menu";
    }
    return "Shortcut installation failed";
}

} // namespace

static bool forwarder_create(const std::string &gameKey, const std::string &name,
                      const std::vector<u8> &iconJpeg, char *err, std::size_t errSize)
{
    if (err && errSize) err[0] = '\0';

    const bool validKey = !gameKey.empty() && gameKey.size() <= 255 &&
        std::all_of(gameKey.begin(), gameKey.end(), [](unsigned char c) {
            return std::isalnum(c) || c == '-' || c == '_';
        });
    if (!validKey) {
        if (err && errSize) snprintf(err, errSize, "The game key is not safe for a shortcut.");
        return false;
    }

    std::vector<u8> nso(std::begin(forwarder_stub_nso), std::end(forwarder_stub_nso));
    std::vector<u8> npdm(std::begin(forwarder_stub_npdm), std::end(forwarder_stub_npdm));
    std::vector<u8> nacpRaw(std::begin(forwarder_stub_nacp), std::end(forwarder_stub_nacp));
    if (nacpRaw.size() < sizeof(NacpStruct)) {
        if (err && errSize) snprintf(err, errSize, "The shortcut program is damaged.");
        return false;
    }
    NacpStruct nacp;
    std::memcpy(&nacp, nacpRaw.data(), sizeof(nacp));

    bool cryptoInitialized = false;
    bool ncmInitialized = false;
    ForwarderStage stage = ForwarderStage::CryptoService;
    Result rc = splCryptoInitialize();
    if (R_SUCCEEDED(rc)) {
        cryptoInitialized = true;
        stage = ForwarderStage::ContentService;
        rc = ncmInitialize();
    }
    if (R_SUCCEEDED(rc)) {
        ncmInitialized = true;
        stage = ForwarderStage::ApplicationService;
        rc = ns_app_init();
    }
    if (R_SUCCEEDED(rc)) {
        try {
            rc = install_forwarder(gameKey, name.empty() ? "Vita3K" : name,
                                   nso, npdm, nacp, iconJpeg, stage);
        } catch (...) {
            rc = kForwarderIoError;
        }
    }

    ns_app_exit();
    if (ncmInitialized)
        ncmExit();
    if (cryptoInitialized)
        splCryptoExit();

    if (R_FAILED(rc)) {
        if (err && errSize) {
            const char *hint = (stage == ForwarderStage::Content || stage == ForwarderStage::Metadata)
                ? ". Check SD space and CFW signature patches." : ".";
            snprintf(err, errSize, "%s (0x%08X)%s", forwarderStageError(stage), rc, hint);
        }
        return false;
    }
    return true;
}

uint64_t switch_shortcut_tid(const std::string &title_id)
{
    u64 hashData[SHA256_HASH_SIZE / sizeof(u64)];
    const std::string source = "vita3k32-shortcut:" + title_id;
    sha256CalculateHash(hashData, source.data(), source.size());
    return 0x0500000000000000ULL | (hashData[0] & 0x00FFFFFFFFFFF000ULL);
}

bool switch_vista_icon_create(const std::vector<uint8_t> &icon_jpeg, std::string &error)
{
    char message[256] = {};
    if (forwarder_create(kVistaKey, "Vista", icon_jpeg, message, sizeof(message)))
        return true;
    error = message;
    return false;
}

#ifndef VISTA_LAUNCHER
bool switch_shortcut_create(const std::string &title_id, const std::string &name, const std::string &icon_path,
    std::string &error)
{
    std::vector<u8> icon;
    if (!makeNacpIcon(icon_path, icon)) {
        error = "Failed to convert icon.";
        return false;
    }
    char message[256] = {};
    if (!forwarder_create(title_id, name, icon, message, sizeof(message))) {
        error = message[0] ? message : "The shortcut could not be made.";
        return false;
    }
    return true;
}
#endif

bool switch_shortcut_exists(const std::string &title_id)
{
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/switch/vista/forwarders/%016llx.cfg",
        static_cast<unsigned long long>(switch_shortcut_tid(title_id)));
    struct stat st{};
    return stat(path, &st) == 0;
}

static void remove_shortcut_files(uint64_t tid)
{
    char path[96];
    snprintf(path, sizeof(path), "sdmc:/switch/vista/forwarders/%016llx.cfg", static_cast<unsigned long long>(tid));
    remove(path);
    remove_old_core(tid);
}

// The titles on the HOME menu. False: they could not be read.
static bool list_home_menu(std::vector<uint64_t> &titles)
{
    if (R_FAILED(nsInitialize()))
        return false;
    bool read_ok = true;
    NsApplicationRecord records[64];
    for (s32 offset = 0;; ) {
        s32 count = 0;
        if (R_FAILED(nsListApplicationRecord(records, 64, offset, &count))) {
            read_ok = false;
            break;
        }
        for (s32 i = 0; i < count; i++)
            titles.push_back(records[i].application_id);
        if (count < 64)
            break;
        offset += count;
    }
    nsExit();
    return read_ok;
}

bool switch_shortcut_has_old_core(const std::string &title_id)
{
    struct stat st{};
    const std::string &key = title_id.empty() ? kVistaKey : title_id;
    return switch_shortcut_exists(key) && stat(old_core_path(switch_shortcut_tid(key), "/exefs.nsp").c_str(), &st) == 0;
}

bool switch_vista_icon_exists()
{
    std::vector<uint64_t> titles;
    return switch_shortcut_exists(kVistaKey) && list_home_menu(titles)
        && std::find(titles.begin(), titles.end(), switch_shortcut_tid(kVistaKey)) != titles.end();
}

int switch_shortcut_forget_removed()
{
    std::vector<uint64_t> files;
    if (DIR *d = opendir("sdmc:/switch/vista/forwarders")) {
        while (const dirent *e = readdir(d)) {
            char *end = nullptr;
            const unsigned long long tid = strtoull(e->d_name, &end, 16);
            if (end == e->d_name + 16 && !strcmp(end, ".cfg") && (tid >> 56) == 0x05)
                files.push_back(tid);
        }
        closedir(d);
    }
    if (files.empty())
        return 0;
    std::vector<uint64_t> on_home;
    if (!list_home_menu(on_home))
        return -1;
    int gone = 0;
    for (const uint64_t tid : files) {
        if (std::find(on_home.begin(), on_home.end(), tid) != on_home.end())
            continue;
        remove_shortcut_files(tid);
        switch32_boot_note("shortcut %016llX: deleted from the HOME menu, its files go", static_cast<unsigned long long>(tid));
        gone++;
    }
    return gone;
}

bool switch_shortcut_remove(const std::string &title_id)
{
    if (!switch_shortcut_exists(title_id))
        return true;
    const uint64_t tid = switch_shortcut_tid(title_id);
    bool ok = true;
    if (R_SUCCEEDED(nsInitialize())) {
        ok = R_SUCCEEDED(nsDeleteApplicationCompletely(tid));
        nsExit();
    } else {
        ok = false;
    }
    remove_shortcut_files(tid);
    return ok;
}

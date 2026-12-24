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

#include <util/switch_power.h>
#include <util/fs_remove.h>

#include "switch_installer.h"
#include "seven_zip.h"
#include "switch_download.h"
#include "switch_state.h"
#ifdef VITA3K_SWITCH32
#include "switch_storage.h"
#include "switch_themes.h"
#endif

#include <archive.h>            // install_archive (.vpk / .zip / .vci)
#include <config/state.h>
#include <emuenv/state.h>
#include <packages/functions.h> // install_pup
#include <packages/license.h>   // copy_license, validate_zrif
#include <packages/pkg.h>       // install_pkg, find_pkg_zrif
#include <packages/sfo.h>       // SfoAppInfo, for the post-install check
#include <util/fs.h>
#include <util/log.h>

#include <miniz.h>
#include <openssl/aes.h>
#include <openssl/evp.h>

#include <switch.h>

#include <algorithm>
#include <cstdint>
#include <ranges>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <map>
#include <stdexcept>
#include <streambuf>
#include <string>
#include <vector>

namespace {

// psvpfstools (PfsFilesystem / execute()) reports all of its progress and errors
// to std::cout, which on Switch lands on the transient libnx console and never
// reaches vista.log. This streambuf tees std::cout: every completed line is
// forwarded to the logger (so PFS mount/decrypt/keystone failures are captured)
// while still passing through to the original console for the on-screen UI.
class TeeLogBuf : public std::streambuf {
public:
    explicit TeeLogBuf(std::streambuf *chain)
        : chain_(chain) {}

protected:
    int overflow(int ch) override {
        if (ch == std::streambuf::traits_type::eof())
            return ch;
        if (chain_)
            chain_->sputc(static_cast<char>(ch));
        if (ch == '\n') {
            if (!line_.empty()) {
                LOG_INFO("[pfs] {}", line_);
                line_.clear();
            }
        } else if (ch != '\r') {
            line_.push_back(static_cast<char>(ch));
        }
        return ch;
    }

private:
    std::streambuf *chain_;
    std::string line_;
};

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(::tolower(c)); });
    return s;
}

// Verify the cross-built OpenSSL AES against the FIPS-197 AES-128-ECB test
// vector. If this fails, every SCE/PKG decryption will produce garbage.
bool aes_selftest() {
    const uint8_t key[16] = { 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07,
        0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f };
    const uint8_t pt[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
        0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
    const uint8_t expected[16] = { 0x69, 0xc4, 0xe0, 0xd8, 0x6a, 0x7b, 0x04, 0x30,
        0xd8, 0xcd, 0xb7, 0x80, 0x70, 0xb4, 0xc5, 0x5a };
    // (1) Low-level AES (aes_core.c) - bypasses the EVP/provider layer entirely.
    AES_KEY aeskey;
    uint8_t out_ll[16] = {};
    const int ks_rc = AES_set_encrypt_key(key, 128, &aeskey);
    AES_encrypt(pt, out_ll, &aeskey);
    const bool ll_ok = std::memcmp(out_ll, expected, 16) == 0;
    LOG_INFO("AES low-level: {} (ks_rc={}) out={:02x}{:02x}{:02x}{:02x} exp={:02x}{:02x}{:02x}{:02x}",
        ll_ok ? "PASS" : "FAIL", ks_rc, out_ll[0], out_ll[1], out_ll[2], out_ll[3],
        expected[0], expected[1], expected[2], expected[3]);

    // (2) EVP path (what pkg.cpp / sce_utils actually use).
    uint8_t out[32] = {};
    int len = 0, flen = 0;
    EVP_CIPHER_CTX *ctx = EVP_CIPHER_CTX_new();
    EVP_CIPHER *ecb = EVP_CIPHER_fetch(nullptr, "AES-128-ECB", nullptr);
    const bool have = ctx && ecb;
    const int i_rc = have ? EVP_EncryptInit_ex(ctx, ecb, nullptr, key, nullptr) : 0;
    if (i_rc == 1)
        EVP_CIPHER_CTX_set_padding(ctx, 0);
    const int u_rc = (i_rc == 1) ? EVP_EncryptUpdate(ctx, out, &len, pt, 16) : 0;
    const bool evp_ok = u_rc == 1 && std::memcmp(out, expected, 16) == 0;
    LOG_INFO("AES EVP: {} (fetch={} init={} upd={}) out={:02x}{:02x}{:02x}{:02x}",
        evp_ok ? "PASS" : "FAIL", ecb != nullptr, i_rc, u_rc, out[0], out[1], out[2], out[3]);
    if (ecb)
        EVP_CIPHER_free(ecb);
    if (ctx)
        EVP_CIPHER_CTX_free(ctx);

    LOG_INFO("AES-128-ECB self-test: {}", (ll_ok && evp_ok) ? "PASS" : "FAIL");
    return ll_ok && evp_ok;
}

// ---------------------------------------------------------------------------
// Graphical (framebuffer) installer UI
//
// At the --install stage the emulator has NOT created its Vulkan surface yet and
// no console has been initialised, so the default window's framebuffer is free.
// We draw a simple console-free progress screen straight into it. If the
// framebuffer cannot be created for any reason we fall back to the old libnx
// text console (ConsoleUI) so installation still works.
// ---------------------------------------------------------------------------

constexpr int kScreenW = 1280;
constexpr int kScreenH = 720;
const char *const kTitle = "Vita3K - Installer";

// Colours are 0xRRGGBBAA (matches how the framebuffer bytes are laid out for
// PIXEL_FORMAT_RGBA_8888 after framebufferMakeLinear).
constexpr uint32_t kColBg = 0x16181effu;      // dark background
constexpr uint32_t kColHeader = 0xededf2ffu;  // header text
constexpr uint32_t kColSub = 0xc9cdd6ffu;     // subtitle / step text
constexpr uint32_t kColTrack = 0x21252effu;   // progress bar track
constexpr uint32_t kColFrame = 0x3b414fffu;   // progress bar border
constexpr uint32_t kColFill = 0x3aa0ffffu;    // progress bar fill (accent)
constexpr uint32_t kColPct = 0xededf2ffu;     // "NN%" text

// Public-domain 8x8 bitmap font (the standard `font8x8_basic` table), ASCII
// 0x20-0x7E. Row-major; bit 0 (LSB) is the leftmost pixel of each 8px row.
const uint8_t kFont8x8[95][8] = {
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, // 0x20 ' '
    { 0x18, 0x3C, 0x3C, 0x18, 0x18, 0x00, 0x18, 0x00 }, // 0x21 '!'
    { 0x36, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, // 0x22 '"'
    { 0x36, 0x36, 0x7F, 0x36, 0x7F, 0x36, 0x36, 0x00 }, // 0x23 '#'
    { 0x0C, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x0C, 0x00 }, // 0x24 '$'
    { 0x00, 0x63, 0x33, 0x18, 0x0C, 0x66, 0x63, 0x00 }, // 0x25 '%'
    { 0x1C, 0x36, 0x1C, 0x6E, 0x3B, 0x33, 0x6E, 0x00 }, // 0x26 '&'
    { 0x06, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00 }, // 0x27 '''
    { 0x18, 0x0C, 0x06, 0x06, 0x06, 0x0C, 0x18, 0x00 }, // 0x28 '('
    { 0x06, 0x0C, 0x18, 0x18, 0x18, 0x0C, 0x06, 0x00 }, // 0x29 ')'
    { 0x00, 0x66, 0x3C, 0xFF, 0x3C, 0x66, 0x00, 0x00 }, // 0x2A '*'
    { 0x00, 0x0C, 0x0C, 0x3F, 0x0C, 0x0C, 0x00, 0x00 }, // 0x2B '+'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x06 }, // 0x2C ','
    { 0x00, 0x00, 0x00, 0x3F, 0x00, 0x00, 0x00, 0x00 }, // 0x2D '-'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C, 0x00 }, // 0x2E '.'
    { 0x60, 0x30, 0x18, 0x0C, 0x06, 0x03, 0x01, 0x00 }, // 0x2F '/'
    { 0x3E, 0x63, 0x73, 0x7B, 0x6F, 0x67, 0x3E, 0x00 }, // 0x30 '0'
    { 0x0C, 0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x3F, 0x00 }, // 0x31 '1'
    { 0x1E, 0x33, 0x30, 0x1C, 0x06, 0x33, 0x3F, 0x00 }, // 0x32 '2'
    { 0x1E, 0x33, 0x30, 0x1C, 0x30, 0x33, 0x1E, 0x00 }, // 0x33 '3'
    { 0x38, 0x3C, 0x36, 0x33, 0x7F, 0x30, 0x78, 0x00 }, // 0x34 '4'
    { 0x3F, 0x03, 0x1F, 0x30, 0x30, 0x33, 0x1E, 0x00 }, // 0x35 '5'
    { 0x1C, 0x06, 0x03, 0x1F, 0x33, 0x33, 0x1E, 0x00 }, // 0x36 '6'
    { 0x3F, 0x33, 0x30, 0x18, 0x0C, 0x0C, 0x0C, 0x00 }, // 0x37 '7'
    { 0x1E, 0x33, 0x33, 0x1E, 0x33, 0x33, 0x1E, 0x00 }, // 0x38 '8'
    { 0x1E, 0x33, 0x33, 0x3E, 0x30, 0x18, 0x0E, 0x00 }, // 0x39 '9'
    { 0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x00 }, // 0x3A ':'
    { 0x00, 0x0C, 0x0C, 0x00, 0x00, 0x0C, 0x0C, 0x06 }, // 0x3B ';'
    { 0x18, 0x0C, 0x06, 0x03, 0x06, 0x0C, 0x18, 0x00 }, // 0x3C '<'
    { 0x00, 0x00, 0x3F, 0x00, 0x00, 0x3F, 0x00, 0x00 }, // 0x3D '='
    { 0x06, 0x0C, 0x18, 0x30, 0x18, 0x0C, 0x06, 0x00 }, // 0x3E '>'
    { 0x1E, 0x33, 0x30, 0x18, 0x0C, 0x00, 0x0C, 0x00 }, // 0x3F '?'
    { 0x3E, 0x63, 0x7B, 0x7B, 0x7B, 0x03, 0x1E, 0x00 }, // 0x40 '@'
    { 0x0C, 0x1E, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x00 }, // 0x41 'A'
    { 0x3F, 0x66, 0x66, 0x3E, 0x66, 0x66, 0x3F, 0x00 }, // 0x42 'B'
    { 0x3C, 0x66, 0x03, 0x03, 0x03, 0x66, 0x3C, 0x00 }, // 0x43 'C'
    { 0x1F, 0x36, 0x66, 0x66, 0x66, 0x36, 0x1F, 0x00 }, // 0x44 'D'
    { 0x7F, 0x46, 0x16, 0x1E, 0x16, 0x46, 0x7F, 0x00 }, // 0x45 'E'
    { 0x7F, 0x46, 0x16, 0x1E, 0x16, 0x06, 0x0F, 0x00 }, // 0x46 'F'
    { 0x3C, 0x66, 0x03, 0x03, 0x73, 0x66, 0x7C, 0x00 }, // 0x47 'G'
    { 0x33, 0x33, 0x33, 0x3F, 0x33, 0x33, 0x33, 0x00 }, // 0x48 'H'
    { 0x1E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00 }, // 0x49 'I'
    { 0x78, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E, 0x00 }, // 0x4A 'J'
    { 0x67, 0x66, 0x36, 0x1E, 0x36, 0x66, 0x67, 0x00 }, // 0x4B 'K'
    { 0x0F, 0x06, 0x06, 0x06, 0x46, 0x66, 0x7F, 0x00 }, // 0x4C 'L'
    { 0x63, 0x77, 0x7F, 0x7F, 0x6B, 0x63, 0x63, 0x00 }, // 0x4D 'M'
    { 0x63, 0x67, 0x6F, 0x7B, 0x73, 0x63, 0x63, 0x00 }, // 0x4E 'N'
    { 0x1C, 0x36, 0x63, 0x63, 0x63, 0x36, 0x1C, 0x00 }, // 0x4F 'O'
    { 0x3F, 0x66, 0x66, 0x3E, 0x06, 0x06, 0x0F, 0x00 }, // 0x50 'P'
    { 0x1E, 0x33, 0x33, 0x33, 0x3B, 0x1E, 0x38, 0x00 }, // 0x51 'Q'
    { 0x3F, 0x66, 0x66, 0x3E, 0x36, 0x66, 0x67, 0x00 }, // 0x52 'R'
    { 0x1E, 0x33, 0x07, 0x0E, 0x38, 0x33, 0x1E, 0x00 }, // 0x53 'S'
    { 0x3F, 0x2D, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00 }, // 0x54 'T'
    { 0x33, 0x33, 0x33, 0x33, 0x33, 0x33, 0x3F, 0x00 }, // 0x55 'U'
    { 0x33, 0x33, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00 }, // 0x56 'V'
    { 0x63, 0x63, 0x63, 0x6B, 0x7F, 0x77, 0x63, 0x00 }, // 0x57 'W'
    { 0x63, 0x63, 0x36, 0x1C, 0x1C, 0x36, 0x63, 0x00 }, // 0x58 'X'
    { 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x0C, 0x1E, 0x00 }, // 0x59 'Y'
    { 0x7F, 0x63, 0x31, 0x18, 0x4C, 0x66, 0x7F, 0x00 }, // 0x5A 'Z'
    { 0x1E, 0x06, 0x06, 0x06, 0x06, 0x06, 0x1E, 0x00 }, // 0x5B '['
    { 0x03, 0x06, 0x0C, 0x18, 0x30, 0x60, 0x40, 0x00 }, // 0x5C '\'
    { 0x1E, 0x18, 0x18, 0x18, 0x18, 0x18, 0x1E, 0x00 }, // 0x5D ']'
    { 0x08, 0x1C, 0x36, 0x63, 0x00, 0x00, 0x00, 0x00 }, // 0x5E '^'
    { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xFF }, // 0x5F '_'
    { 0x0C, 0x0C, 0x18, 0x00, 0x00, 0x00, 0x00, 0x00 }, // 0x60 '`'
    { 0x00, 0x00, 0x1E, 0x30, 0x3E, 0x33, 0x6E, 0x00 }, // 0x61 'a'
    { 0x07, 0x06, 0x06, 0x3E, 0x66, 0x66, 0x3B, 0x00 }, // 0x62 'b'
    { 0x00, 0x00, 0x1E, 0x33, 0x03, 0x33, 0x1E, 0x00 }, // 0x63 'c'
    { 0x38, 0x30, 0x30, 0x3E, 0x33, 0x33, 0x6E, 0x00 }, // 0x64 'd'
    { 0x00, 0x00, 0x1E, 0x33, 0x3F, 0x03, 0x1E, 0x00 }, // 0x65 'e'
    { 0x1C, 0x36, 0x06, 0x0F, 0x06, 0x06, 0x0F, 0x00 }, // 0x66 'f'
    { 0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x1F }, // 0x67 'g'
    { 0x07, 0x06, 0x36, 0x6E, 0x66, 0x66, 0x67, 0x00 }, // 0x68 'h'
    { 0x0C, 0x00, 0x0E, 0x0C, 0x0C, 0x0C, 0x1E, 0x00 }, // 0x69 'i'
    { 0x30, 0x00, 0x30, 0x30, 0x30, 0x33, 0x33, 0x1E }, // 0x6A 'j'
    { 0x07, 0x06, 0x66, 0x36, 0x1E, 0x36, 0x67, 0x00 }, // 0x6B 'k'
    { 0x0E, 0x0C, 0x0C, 0x0C, 0x0C, 0x0C, 0x1E, 0x00 }, // 0x6C 'l'
    { 0x00, 0x00, 0x33, 0x7F, 0x7F, 0x6B, 0x63, 0x00 }, // 0x6D 'm'
    { 0x00, 0x00, 0x1F, 0x33, 0x33, 0x33, 0x33, 0x00 }, // 0x6E 'n'
    { 0x00, 0x00, 0x1E, 0x33, 0x33, 0x33, 0x1E, 0x00 }, // 0x6F 'o'
    { 0x00, 0x00, 0x3B, 0x66, 0x66, 0x3E, 0x06, 0x0F }, // 0x70 'p'
    { 0x00, 0x00, 0x6E, 0x33, 0x33, 0x3E, 0x30, 0x78 }, // 0x71 'q'
    { 0x00, 0x00, 0x3B, 0x6E, 0x66, 0x06, 0x0F, 0x00 }, // 0x72 'r'
    { 0x00, 0x00, 0x3E, 0x03, 0x1E, 0x30, 0x1F, 0x00 }, // 0x73 's'
    { 0x08, 0x0C, 0x3E, 0x0C, 0x0C, 0x2C, 0x18, 0x00 }, // 0x74 't'
    { 0x00, 0x00, 0x33, 0x33, 0x33, 0x33, 0x6E, 0x00 }, // 0x75 'u'
    { 0x00, 0x00, 0x33, 0x33, 0x33, 0x1E, 0x0C, 0x00 }, // 0x76 'v'
    { 0x00, 0x00, 0x63, 0x6B, 0x7F, 0x7F, 0x36, 0x00 }, // 0x77 'w'
    { 0x00, 0x00, 0x63, 0x36, 0x1C, 0x36, 0x63, 0x00 }, // 0x78 'x'
    { 0x00, 0x00, 0x33, 0x33, 0x33, 0x3E, 0x30, 0x1F }, // 0x79 'y'
    { 0x00, 0x00, 0x3F, 0x19, 0x0C, 0x26, 0x3F, 0x00 }, // 0x7A 'z'
    { 0x38, 0x0C, 0x0C, 0x07, 0x0C, 0x0C, 0x38, 0x00 }, // 0x7B '{'
    { 0x18, 0x18, 0x18, 0x00, 0x18, 0x18, 0x18, 0x00 }, // 0x7C '|'
    { 0x07, 0x0C, 0x0C, 0x38, 0x0C, 0x0C, 0x07, 0x00 }, // 0x7D '}'
    { 0x6E, 0x3B, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 }, // 0x7E '~'
};

int clamp_pct(int pct) {
    return pct < 0 ? 0 : (pct > 100 ? 100 : pct);
}

inline void put4(uint8_t *p, uint32_t rgba) {
    p[0] = static_cast<uint8_t>(rgba >> 24); // R
    p[1] = static_cast<uint8_t>(rgba >> 16); // G
    p[2] = static_cast<uint8_t>(rgba >> 8);  // B
    p[3] = static_cast<uint8_t>(rgba);       // A
}

inline void putpixel(uint8_t *px, uint32_t stride, int x, int y, uint32_t rgba) {
    if (static_cast<unsigned>(x) >= static_cast<unsigned>(kScreenW) || static_cast<unsigned>(y) >= static_cast<unsigned>(kScreenH))
        return;
    put4(px + static_cast<size_t>(y) * stride + static_cast<size_t>(x) * 4, rgba);
}

void fillRect(uint8_t *px, uint32_t stride, int x, int y, int w, int h, uint32_t rgba) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > kScreenW) w = kScreenW - x;
    if (y + h > kScreenH) h = kScreenH - y;
    for (int j = 0; j < h; j++) {
        uint8_t *row = px + static_cast<size_t>(y + j) * stride + static_cast<size_t>(x) * 4;
        for (int i = 0; i < w; i++)
            put4(row + static_cast<size_t>(i) * 4, rgba);
    }
}

// Filled rectangle with rounded corners of radius r (simple per-pixel corner
// mask). Used for the progress bar frame / track / fill so the UI reads as a
// modern rounded bar rather than a hard box.
void fillRoundRect(uint8_t *px, uint32_t stride, int x, int y, int w, int h, int r, uint32_t rgba) {
    if (w <= 0 || h <= 0)
        return;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    for (int j = 0; j < h; j++) {
        for (int i = 0; i < w; i++) {
            int dx = -1, dy = -1;
            if (i < r && j < r) { dx = r - 1 - i; dy = r - 1 - j; }
            else if (i >= w - r && j < r) { dx = i - (w - r); dy = r - 1 - j; }
            else if (i < r && j >= h - r) { dx = r - 1 - i; dy = j - (h - r); }
            else if (i >= w - r && j >= h - r) { dx = i - (w - r); dy = j - (h - r); }
            if (dx >= 0 && dx * dx + dy * dy > r * r)
                continue;
            putpixel(px, stride, x + i, y + j, rgba);
        }
    }
}

void clear(uint8_t *px, uint32_t stride, uint32_t rgba) {
    fillRect(px, stride, 0, 0, kScreenW, kScreenH, rgba);
}

void drawGlyph(uint8_t *px, uint32_t stride, int x, int y, char ch, uint32_t rgba, int scale) {
    unsigned uc = static_cast<unsigned char>(ch);
    if (uc < 0x20 || uc > 0x7E)
        uc = 0x20;
    const uint8_t *g = kFont8x8[uc - 0x20];
    for (int row = 0; row < 8; row++) {
        const uint8_t bits = g[row];
        for (int col = 0; col < 8; col++) {
            if (bits & (1u << col))
                fillRect(px, stride, x + col * scale, y + row * scale, scale, scale, rgba);
        }
    }
}

void drawText(uint8_t *px, uint32_t stride, int x, int y, const char *str, uint32_t rgba, int scale) {
    for (const char *s = str; *s; s++) {
        drawGlyph(px, stride, x, y, *s, rgba, scale);
        x += 8 * scale;
    }
}

void drawTextCentered(uint8_t *px, uint32_t stride, int y, const char *str, uint32_t rgba, int scale) {
    const int w = static_cast<int>(std::strlen(str)) * 8 * scale;
    int x = (kScreenW - w) / 2;
    if (x < 8)
        x = 8;
    drawText(px, stride, x, y, str, rgba, scale);
}

// The font is fixed width, so a line holds exactly (usable width)/(8*scale)
// characters. Break on spaces where possible and split anywhere otherwise: a
// package file name is routinely 64 unbroken characters, which used to run off
// both edges of the screen and get cut.
std::vector<std::string> wrapText(const std::string &text, int scale, size_t max_lines) {
    constexpr int margin = 48;
    const size_t per_line = static_cast<size_t>(std::max(8, (kScreenW - 2 * margin) / (8 * scale)));
    std::vector<std::string> lines;

    size_t pos = 0;
    while (pos < text.size() && lines.size() < max_lines) {
        size_t take = std::min(per_line, text.size() - pos);
        if (pos + take < text.size()) {
            // Prefer the last space in the window, but only if it is not so early
            // that it would leave a nearly empty line.
            const size_t space = text.rfind(' ', pos + take);
            if (space != std::string::npos && space > pos && space - pos >= per_line / 3)
                take = space - pos;
        }
        lines.push_back(text.substr(pos, take));
        pos += take;
        while (pos < text.size() && text[pos] == ' ')
            pos++;
    }

    if (pos < text.size() && !lines.empty()) {
        std::string &last = lines.back();
        if (last.size() > 3)
            last.erase(last.size() - 3);
        last += "...";
    }
    return lines;
}

// Draws a wrapped block centred vertically on `centre_y`. Returns its height.
int drawTextBlockCentered(uint8_t *px, uint32_t stride, int centre_y, const std::string &text,
    uint32_t rgba, int scale, size_t max_lines) {
    const std::vector<std::string> lines = wrapText(text, scale, max_lines);
    if (lines.empty())
        return 0;
    const int line_h = 8 * scale + 6;
    const int height = static_cast<int>(lines.size()) * line_h;
    int y = centre_y - height / 2;
    for (const std::string &line : lines) {
        drawTextCentered(px, stride, y, line.c_str(), rgba, scale);
        y += line_h;
    }
    return height;
}

// Horizon expects an application to drain its applet message queue regularly.
// The install is a long stretch of crypto and SD I/O with no event loop of its
// own, so without this the HOME button, overlays and sleep requests all go
// unanswered until it finishes, which looks like a system-wide hang.
inline void pump_applet() {
    appletMainLoop();
}

// The install flow below is written once against this interface and drives
// either the framebuffer (GfxUI), the legacy text console (ConsoleUI) or the home
// screen's install screen (main_switch.cpp).
using InstallerUI = SwitchInstallerUI;

// Console-free framebuffer UI.
class GfxUI final : public InstallerUI {
public:
    GfxUI() {
        NWindow *win = nwindowGetDefault();
        if (win && R_SUCCEEDED(framebufferCreate(&m_fb, win, kScreenW, kScreenH, PIXEL_FORMAT_RGBA_8888, 2))) {
            framebufferMakeLinear(&m_fb);
            m_ok = true;
            render(); // paint an initial frame immediately
        }
    }

    ~GfxUI() override {
        if (m_ok)
            framebufferClose(&m_fb);
    }

    bool ok() const { return m_ok; }

    void item(const std::string &kind, const std::string &title, const std::string &detail,
        const std::vector<std::string> &) override {
        pump_applet();
        LOG_WARN("[installer] == {}: {} {}", kind, title, detail);
        m_item = kind + ": " + title;
        m_sub.clear();
        m_pct = 0;
        m_last_pct = -1;
        render();
    }

    void step(const std::string &label) override {
        pump_applet();
        LOG_WARN("[installer] == {}", label);
        m_sub = label;
        m_pct = 0;
        m_last_pct = -1;
        render();
    }

    void progress(int pct) override {
        pump_applet();
        pct = clamp_pct(pct);
        if (pct == m_last_pct)
            return;
        m_last_pct = pct;
        m_pct = pct;
        render();
    }

    void note(const std::string &line) override {
        pump_applet();
        LOG_WARN("[installer] {}", line);
        // Surface the first line on screen so results ("OK", "SKIPPED", ...) are
        // visible; the full text is in the log.
        const std::string first = line.substr(0, line.find('\n'));
        if (!first.empty()) {
            m_sub = first;
            render();
        }
    }

    void done(const std::string &summary) override {
        m_sub = summary;
        m_pct = 100;
        render();

        // Keep polling the pad (as the console version did) but also auto-continue
        // after ~2 seconds so the installer returns to the launcher without
        // requiring a button press.
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        constexpr int kMaxFrames = 125; // ~2s at 16ms/frame
        for (int f = 0; f < kMaxFrames && appletMainLoop(); f++) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
                break;
            svcSleepThread(16000000ULL); // 16 ms
        }
    }

    bool confirm(const std::string &prompt, const char *yes_label, const char *no_label) override {
        render_confirm(prompt, yes_label, no_label);
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        constexpr int kMaxFrames = 60 * 62; // ~60 s, then default to "no" (keep)
        for (int f = 0; f < kMaxFrames && appletMainLoop(); f++) {
            padUpdate(&pad);
            const u64 down = padGetButtonsDown(&pad);
            if (down & HidNpadButton_A)
                return true;
            if (down & HidNpadButton_B)
                return false;
            svcSleepThread(16000000ULL);
        }
        return false;
    }

private:
    void render_confirm(const std::string &prompt, const char *yes_label, const char *no_label) {
        if (!m_ok)
            return;
        uint32_t stride = 0;
        uint8_t *px = static_cast<uint8_t *>(framebufferBegin(&m_fb, &stride));
        if (!px)
            return;
        clear(px, stride, kColBg);
        drawTextCentered(px, stride, 96, kTitle, kColHeader, 3);
        drawTextBlockCentered(px, stride, 318, prompt, kColSub, 2, 4);
        drawTextCentered(px, stride, 430, (std::string("A  =  ") + yes_label).c_str(), kColFill, 2);
        drawTextCentered(px, stride, 486, (std::string("B  =  ") + no_label).c_str(), kColSub, 2);
        framebufferEnd(&m_fb);
    }

    void render() {
        if (!m_ok)
            return;
        uint32_t stride = 0;
        uint8_t *px = static_cast<uint8_t *>(framebufferBegin(&m_fb, &stride));
        if (!px)
            return;

        clear(px, stride, kColBg);

        // Header near the top (scale 3).
        drawTextCentered(px, stride, 96, kTitle, kColHeader, 3);

        // Current step / file (scale 2), above the bar. Wrapped: step labels carry
        // the file name, which is far wider than the screen.
        if (!m_item.empty())
            drawTextBlockCentered(px, stride, 262, m_item, kColHeader, 2, 2);
        drawTextBlockCentered(px, stride, 336, m_sub, kColSub, 2, 2);

        // Centered rounded progress bar (~66% of the screen width).
        const int barW = (kScreenW * 66) / 100;
        const int barH = 46;
        const int barX = (kScreenW - barW) / 2;
        const int barY = 396;
        fillRoundRect(px, stride, barX - 3, barY - 3, barW + 6, barH + 6, 14, kColFrame); // border
        fillRoundRect(px, stride, barX, barY, barW, barH, 12, kColTrack);                 // track
        const int p = clamp_pct(m_pct);
        const int innerW = ((barW - 10) * p) / 100;
        if (innerW > 0)
            fillRoundRect(px, stride, barX + 5, barY + 5, innerW, barH - 10, 8, kColFill);

        char buf[8];
        std::snprintf(buf, sizeof(buf), "%d%%", p);
        drawTextCentered(px, stride, barY + barH + 24, buf, kColPct, 2);

        framebufferEnd(&m_fb);
    }

    Framebuffer m_fb{};
    bool m_ok = false;
    std::string m_item;
    std::string m_sub;
    int m_pct = 0;
    int m_last_pct = -1;
};

// Legacy libnx text-console UI. Only used if the framebuffer is unavailable.
class ConsoleUI final : public InstallerUI {
public:
    ConsoleUI() {
        consoleInit(nullptr);
        printf("\x1b[2J\x1b[H=== Vita3K on-device installer ===\n\n");
        consoleUpdate(nullptr);
    }

    ~ConsoleUI() override {
        consoleExit(nullptr);
    }

    void step(const std::string &label) override {
        pump_applet();
        m_last_pct = -1;
        printf("%s ...\n", label.c_str());
        consoleUpdate(nullptr);
    }

    void progress(int pct) override {
        pump_applet();
        pct = clamp_pct(pct);
        if (pct == m_last_pct)
            return;
        m_last_pct = pct;
        printf("\r  %3d%%   ", pct);
        consoleUpdate(nullptr);
    }

    void note(const std::string &line) override {
        pump_applet();
        LOG_WARN("[installer] {}", line);
        printf("%s\n", line.c_str());
        consoleUpdate(nullptr);
    }

    void done(const std::string &summary) override {
        printf("\n%s Press + to continue.\n", summary.c_str());
        consoleUpdate(nullptr);
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            if (padGetButtonsDown(&pad) & HidNpadButton_Plus)
                break;
            consoleUpdate(nullptr);
        }
    }

    bool confirm(const std::string &prompt, const char *yes_label, const char *no_label) override {
        printf("\n%s\n  A = %s   B = %s\n", prompt.c_str(), yes_label, no_label);
        consoleUpdate(nullptr);
        PadState pad;
        padConfigureInput(1, HidNpadStyleSet_NpadStandard);
        padInitializeDefault(&pad);
        while (appletMainLoop()) {
            padUpdate(&pad);
            const u64 down = padGetButtonsDown(&pad);
            if (down & HidNpadButton_A)
                return true;
            if (down & HidNpadButton_B)
                return false;
            consoleUpdate(nullptr);
        }
        return false;
    }

private:
    int m_last_pct = -1;
};

// Shared install flow. UI-agnostic: all on-screen output goes through `ui`, so
// this same logic drives the graphical or the console front-end. This keeps the
// firmware/license/package install logic (scan, categorise, mark_done, cout tee)
// in a single place.
// A "rom" .zip usually holds a .pkg and its work.bin, or a .vpk - not the app
// content itself. install_archive only understands the latter (it looks for
// sce_sys/param.sfo), so such a zip is rejected as "not readable" even though it
// is perfectly good. Unpack the installables it contains and feed them back in
// as ordinary inputs.
struct NestedScan {
    bool direct_content = false; // has sce_sys/param.sfo or theme.xml
    std::vector<std::string> installables; // member names worth extracting
    std::vector<std::string> other_extensions; // for the failure message
    bool has_package = false; // a .pkg, which cannot install without a licence
    bool has_license = false; // work.bin / .rif shipped alongside it
};

static bool is_installable_member(const std::string &name) {
    const std::string leaf = lower(fs::path(name).filename().string());
    const std::string ext = lower(fs::path(name).extension().string());
    // Deliberately not every ".bin": a game archive routinely carries unrelated
    // ones, and each would be attempted as a license and reported as a failure.
    return leaf == "work.bin" || ext == ".pkg" || ext == ".vpk" || ext == ".vci" || ext == ".rif";
}

static NestedScan scan_archive(const fs::path &archive_path) {
    NestedScan scan;
    mz_zip_archive zip{};
    std::memset(&zip, 0, sizeof(zip));

    FILE *fp = std::fopen(archive_path.string().c_str(), "rb");
    if (!fp)
        return scan;
    if (!mz_zip_reader_init_cfile(&zip, fp, 0, 0)) {
        std::fclose(fp);
        return scan;
    }

    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || mz_zip_reader_is_file_a_directory(&zip, i))
            continue;
        const std::string name = stat.m_filename;
        if (name.contains("sce_sys/param.sfo") || name.contains("theme.xml")) {
            scan.direct_content = true;
            break;
        }
        if (is_installable_member(name)) {
            const std::string leaf = lower(fs::path(name).filename().string());
            const std::string ext = lower(fs::path(name).extension().string());
            scan.has_package |= ext == ".pkg";
            scan.has_license |= leaf == "work.bin" || ext == ".rif";
            scan.installables.push_back(name);
        } else {
            const std::string ext = lower(fs::path(name).extension().string());
            if (!ext.empty() && std::ranges::find(scan.other_extensions, ext) == scan.other_extensions.end()
                && scan.other_extensions.size() < 6)
                scan.other_extensions.push_back(ext);
        }
    }

    mz_zip_reader_end(&zip);
    std::fclose(fp);
    if (scan.direct_content)
        scan.installables.clear();
    return scan;
}

static bool pkg_is_patch(const fs::path &pkg, std::string *title_id) {
    sfo::SfoAppInfo info;
    if (!peek_pkg_info(pkg, info))
        return false;
    if (title_id)
        *title_id = info.app_title_id;
    return info.app_category.contains("gp");
}

// True when every content in the archive is a patch.
static bool archive_only_patches(const fs::path &archive_path) {
    if (lower(archive_path.extension().string()) == ".vci")
        return false;
    mz_zip_archive zip{};
    std::memset(&zip, 0, sizeof(zip));
    FILE *fp = std::fopen(archive_path.string().c_str(), "rb");
    if (!fp)
        return false;
    if (!mz_zip_reader_init_cfile(&zip, fp, 0, 0)) {
        std::fclose(fp);
        return false;
    }
    int contents = 0;
    int patches = 0;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat) || mz_zip_reader_is_file_a_directory(&zip, i))
            continue;
        if (!std::string(stat.m_filename).ends_with("sce_sys/param.sfo"))
            continue;
        size_t size = 0;
        void *data = mz_zip_reader_extract_to_heap(&zip, i, &size, 0);
        if (!data)
            continue;
        const vfs::FileBuffer buffer(static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
        mz_free(data);
        sfo::SfoAppInfo info;
        contents++;
        if (sfo::get_param_info(info, buffer, 0) && info.app_category.contains("gp"))
            patches++;
    }
    mz_zip_reader_end(&zip);
    std::fclose(fp);
    return contents > 0 && contents == patches;
}

// True for a Vitamin dump: it carries Vitamin's plugin, which only works on a
// real Vita, and install_archive refuses it (get_archive_contents_path).
static bool archive_is_vitamin_dump(const fs::path &archive_path) {
    if (lower(archive_path.extension().string()) == ".vci")
        return false;
    mz_zip_archive zip{};
    std::memset(&zip, 0, sizeof(zip));
    FILE *fp = std::fopen(archive_path.string().c_str(), "rb");
    if (!fp)
        return false;
    if (!mz_zip_reader_init_cfile(&zip, fp, 0, 0)) {
        std::fclose(fp);
        return false;
    }
    bool vitamin = false;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count && !vitamin; i++) {
        mz_zip_archive_file_stat stat;
        if (mz_zip_reader_file_stat(&zip, i, &stat))
            vitamin = std::string(stat.m_filename).contains("sce_module/steroid.suprx");
    }
    mz_zip_reader_end(&zip);
    std::fclose(fp);
    return vitamin;
}

// What a content is, by its param.sfo category, for the install screen.
static std::string content_kind(const std::string &category) {
    if (category.contains("gp"))
        return "Update";
    if (category == "ac")
        return "Add-on";
    if (category.starts_with("gd") || category.starts_with("gc"))
        return "Game";
    return "App";
}

// Where an app's icon is, or will be while a package unpacks (pkg.cpp's
// transaction folder beside it).
static std::vector<std::string> app_icons(const EmuEnvState &emuenv, const std::string &title_id) {
    if (title_id.empty())
        return {};
    const fs::path app = emuenv.vita_fs_path / "ux0/app" / title_id;
    return { (app / "sce_sys/icon0.png").string(),
        (app.parent_path() / ("." + title_id + ".pkg-installing") / "sce_sys/icon0.png").string() };
}

// What an archive holds, for the install screen: its content's name and title
// ID (its shallowest sce_sys/param.sfo) and its icon, kept where the home
// screen's Library keeps it.
struct ArchiveLook {
    std::string title, title_id, icon;
    uint64_t bytes = 0; // needed on the card to install it
    bool replaces = false; // a game: the copy installed goes first
};
static ArchiveLook archive_look(const fs::path &archive_path, int sys_lang) {
    ArchiveLook look;
    const fs::path cache = fs::path(VITA3K_SWITCH_SD_DIR "cache/library");
    const fs::path out = cache / (archive_path.stem().string() + ".png");
    std::error_code error;
    mz_zip_archive zip{};
    std::memset(&zip, 0, sizeof(zip));
    FILE *fp = std::fopen(archive_path.string().c_str(), "rb");
    if (!fp)
        return look;
    if (!mz_zip_reader_init_cfile(&zip, fp, 0, 0)) {
        std::fclose(fp);
        return look;
    }
    int best = -1, sfo = -1;
    size_t best_length = 0, sfo_length = 0;
    bool encrypted = false;
    const mz_uint count = mz_zip_reader_get_num_files(&zip);
    for (mz_uint i = 0; i < count; i++) {
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, i, &stat))
            continue;
        const std::string name = stat.m_filename;
        look.bytes += stat.m_uncomp_size;
        encrypted |= name.ends_with("sce_sys/package/work.bin");
        if (name.ends_with("sce_sys/icon0.png") && (best < 0 || name.size() < best_length)) {
            best = static_cast<int>(i);
            best_length = name.size();
        }
        if (name.ends_with("sce_sys/param.sfo") && (sfo < 0 || name.size() < sfo_length)) {
            sfo = static_cast<int>(i);
            sfo_length = name.size();
        }
    }
    size_t size = 0;
    if (void *data = sfo >= 0 ? mz_zip_reader_extract_to_heap(&zip, sfo, &size, 0) : nullptr) {
        const vfs::FileBuffer buffer(static_cast<const uint8_t *>(data), static_cast<const uint8_t *>(data) + size);
        mz_free(data);
        sfo::SfoAppInfo info;
        if (sfo::get_param_info(info, buffer, sys_lang)) {
            look.title = info.app_title;
            look.title_id = info.app_title_id;
            look.replaces = !info.app_category.contains("gp") && info.app_category != "ac";
        }
    }
    if (encrypted) // decrypted into a second copy
        look.bytes *= 2;
    if (fs::is_regular_file(out, error)) {
        look.icon = out.string();
    } else if (void *data = best >= 0 ? mz_zip_reader_extract_to_heap(&zip, best, &size, 0) : nullptr) {
        fs::create_directories(cache, error);
        if (FILE *png = std::fopen(out.string().c_str(), "wb")) {
            if (std::fwrite(data, 1, size, png) == size)
                look.icon = out.string();
            std::fclose(png);
        }
        mz_free(data);
    }
    mz_zip_reader_end(&zip);
    std::fclose(fp);
    return look;
}

// A work.bin or .rif, or another .bin (ROMs and the like are too) that turns out to be one.
static bool is_license(const fs::path &file) {
    const std::string name = lower(file.filename().string());
    return name == "work.bin" || name.ends_with(".rif") || (name.ends_with(".bin") && !license_content_id(file).empty());
}

static uint64_t folder_bytes(const fs::path &folder) {
    uint64_t total = 0;
    std::error_code ec, entry_ec;
    for (fs::recursive_directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(entry_ec)) {
            const uintmax_t size = it->file_size(entry_ec);
            total += entry_ec ? 0 : size;
        }
    return total;
}

// What to say when `needed` bytes don't fit on the SD card, else empty. `replaced` goes before they are written.
static std::string space_problem(const fs::path &card, uint64_t needed, const fs::path &replaced = {}) {
    std::error_code error;
    const auto space = fs::space(card, error);
    needed += 64ull * 1024 * 1024;
    if (error) {
        LOG_WARN("Installer: could not read the free space: {}", error.message());
        return {};
    }
    if (space.available >= needed || (!replaced.empty() && space.available + folder_bytes(replaced) >= needed))
        return {};
    const auto gib = [](uint64_t bytes) { return fmt::format("{:.1f} GB", static_cast<double>(bytes) / (1024.0 * 1024 * 1024)); };
    return "SKIPPED: not enough free space. Needs " + gib(needed) + " free while installing, the SD card has " + gib(space.available) + ".";
}

static bool replace_folder(const fs::path &source, const fs::path &destination);
static bool folder_paths_overlap(const fs::path &source, const fs::path &destination);

// `problem`: why it was not started, for the player.
static bool copy_tree_with_progress(const fs::path &source, const fs::path &destination, InstallerUI &ui, std::string &problem, bool merge = false) {
    std::error_code ec;
    const fs::path staged = merge ? destination : destination.parent_path() / ("." + destination.filename().string() + ".copying");
    if (folder_paths_overlap(source, staged)) {
        LOG_ERROR("Installer: source overlaps the copy destination '{}': '{}'", staged.string(), source.string());
        return false;
    }
    const struct Leftovers { // (once it is in its place there are none)
        fs::path path;
        ~Leftovers() {
            std::error_code ignored;
            if (!path.empty())
                fs_utils::remove_path(path, ignored);
        }
    } leftovers{ merge ? fs::path() : staged };
    if (!merge) {
        fs_utils::remove_path(staged, ec);
        if (ec)
            return false;
    }
    fs::create_directories(staged, ec);
    if (ec)
        return false;

    // (An entry's kind is in its folder's listing, its size is five requests to the SD card.)
    uint64_t total = 0;
    for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        ui.progress(0);
        if (it->is_regular_file(ec)) {
            const auto size = it->file_size(ec);
            if (ec)
                break;
            total += size;
        }
    }
    if (ec) {
        LOG_ERROR("Installer: cannot read source folder: {}", ec.message());
        return false;
    }
    problem = space_problem(staged, total);
    if (!problem.empty())
        return false;

    uint64_t done = 0;
    std::vector<char> chunk(4u * 1024 * 1024);
    for (fs::recursive_directory_iterator it(source, ec), end; !ec && it != end; it.increment(ec)) {
        const fs::path relative = it->path().lexically_relative(source);
        const fs::path target = staged / relative;
        if (it->is_directory(ec)) {
            fs::create_directories(target, ec);
            if (ec)
                break;
            continue;
        }
        std::ifstream in(it->path(), std::ios::binary);
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!in || !out) {
            LOG_ERROR("Installer: cannot copy '{}'", it->path().string());
            return false;
        }
        while (in) {
            in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
            const std::streamsize got = in.gcount();
            if (got <= 0)
                break;
            out.write(chunk.data(), got);
            if (!out)
                break;
            done += static_cast<uint64_t>(got);
            ui.progress(total ? static_cast<int>(done * 100 / total) : 100);
        }
        out.close();
        if (in.bad() || !out) {
            LOG_ERROR("Installer: copy failed for '{}'", target.string());
            return false;
        }
    }
    if (ec) {
        LOG_ERROR("Installer: folder copy failed: {}", ec.message());
        return false;
    }
    if (!merge && !replace_folder(staged, destination))
        return false;
    ui.progress(100);
    fsdevCommitDevice("sdmc");
    return true;
}

static bool replace_folder(const fs::path &source, const fs::path &destination) {
    fs::create_directories(destination.parent_path());
    const fs::path backup = destination.parent_path() / fmt::format(".install-backup-{:016x}", randomGet64());
    if (fs::exists(backup))
        return false;
    const bool replacing = fs::exists(destination);
    if (replacing)
        fs::rename(destination, backup);
    std::error_code error;
    fs::rename(source, destination, error);
    if (error) {
        LOG_ERROR("Cannot install extracted folder: {}", error.message());
        if (replacing)
            fs::rename(backup, destination);
        return false;
    }
    if (replacing) {
        fs_utils::remove_path(backup, error);
        if (error)
            LOG_WARN("Could not remove installation backup '{}': {}", backup.string(), error.message());
    }
    fsdevCommitDevice("sdmc");
    return true;
}

static fs::path normalize_folder_path(const fs::path &path) {
    // Preserve Horizon device prefixes, which Boost treats as relative paths.
    auto result = fs::path(lower(path.generic_string())).lexically_normal();
    if (result.filename().empty() || result.filename() == ".")
        result = result.parent_path();
    return result;
}

// install/'s helper folders, made at the first start so it is clear where
// things go. They only sort: whatever is in one is installed as if it were in
// install/ itself, and they stay when what was in them is done.
static constexpr const char *INSTALL_HELPER_FOLDERS[] = { "Games", "Homebrew", "Themes", "System software" };

// install/ itself, or one of its helper folders (any case).
static bool is_staging_folder(const fs::path &folder) {
    const fs::path staging = normalize_folder_path(fs::path(VITA3K_SWITCH_SD_DIR "install"));
    const fs::path f = normalize_folder_path(folder);
    if (f == staging)
        return true;
    if (f.parent_path() != staging)
        return false;
    const std::string name = f.filename().string();
    for (const char *helper : INSTALL_HELPER_FOLDERS)
        if (name == lower(helper))
            return true;
    return false;
}

static bool folder_paths_overlap(const fs::path &source, const fs::path &destination) {
    const auto src = normalize_folder_path(source);
    const auto dst = normalize_folder_path(destination);
    auto s = src.begin();
    auto d = dst.begin();
    for (; s != src.end() && d != dst.end(); ++s, ++d)
        if (*s != *d)
            return false;
    return true;
}

// Renames what has been installed so that it doesn't wait any more: <name>.installed, or
// <name>.2.installed when an earlier one was kept. Where it is now.
static fs::path mark_installed(const fs::path &path) {
    std::error_code ec;
    fs::path marked = path.string() + ".installed";
    for (int i = 2; i < 100 && fs::exists(marked, ec); i++)
        marked = path.string() + "." + std::to_string(i) + ".installed";
    fs::rename(path, marked, ec);
    if (ec)
        LOG_WARN("Installer: could not mark {} installed ({})", path.string(), ec.message());
    return ec ? path : marked;
}

// Returns 1 on success, 0 when skipped, and -1 on failure.
static int install_folder(EmuEnvState &emuenv, InstallerUI &ui, const fs::path &folder, bool extracted = false) {
    ui.item("Folder", folder.filename().string(), {}, {});
    vfs::FileBuffer param;
    sfo::SfoAppInfo info;
    if (!fs_utils::read_data(folder / "sce_sys/param.sfo", param) || !sfo::get_param_info(info, param, emuenv.cfg.sys_lang)) {
        ui.note("FAILED: sce_sys/param.sfo is unreadable");
        return -1;
    }
    const auto safe_component = [](const std::string &value) {
        return !value.empty() && std::all_of(value.begin(), value.end(), [](unsigned char c) {
            return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '-';
        });
    };
    if (!safe_component(info.app_title_id) || (info.app_category == "ac"
            && (info.app_content_id.size() <= 20 || !safe_component(info.app_content_id.substr(20))))) {
        ui.note("FAILED: invalid installation path in sce_sys/param.sfo");
        return -1;
    }
    const std::string label = info.app_title.empty() ? info.app_title_id : info.app_title;
    const std::string suffix = info.app_category.empty() ? "" : " [" + info.app_category + "]";
    const bool is_app = !info.app_category.contains("gp") && info.app_category != "ac";
    {
        std::vector<std::string> icons{ (folder / "sce_sys/icon0.png").string() };
        for (const std::string &icon : app_icons(emuenv, info.app_title_id))
            icons.push_back(icon);
        ui.item(content_kind(info.app_category), label, info.app_title_id, icons);
    }
    const fs::path app_dir = emuenv.vita_fs_path / "ux0/app" / info.app_title_id;
    std::error_code ec;
    const bool app_exists = is_app && fs::exists(app_dir, ec) && !ec;
    // Horizon stat does not provide unique inode numbers for equivalent().
    const bool in_place = app_exists && normalize_folder_path(folder) == normalize_folder_path(app_dir);

    bool ok = false;
    std::string problem;
    try {
        const fs::path destination = is_app ? app_dir
            : info.app_category == "ac" ? emuenv.vita_fs_path / "ux0/addcont" / info.app_title_id / info.app_content_id.substr(20)
                                        : emuenv.vita_fs_path / "ux0/patch" / info.app_title_id;
        if (!in_place && (folder_paths_overlap(folder, destination)
                || (info.app_category.contains("gp") && folder_paths_overlap(folder, app_dir)))) {
            ui.note("FAILED: source folder overlaps the installation destination");
            return -1;
        }
        if (in_place) {
            const fs::path work_bin = folder / "sce_sys/package/work.bin";
            if (fs::is_regular_file(work_bin, ec)) {
                emuenv.app_info = info;
                ok = decrypt_install_nonpdrm(emuenv, work_bin, folder,
                    [&](float pct) { ui.progress(static_cast<int>(pct * 100.f)); });
                if (!ok)
                    ui.note("FAILED: NoNpDrm decryption failed - see the log");
            } else if (fs::exists(folder / "sce_pfs", ec)) {
                ui.note("FAILED: encrypted dump without sce_sys/package/work.bin");
            } else {
                ui.note("Nothing to do: " + label + " is already installed");
                ok = true;
            }
        } else {
            if (app_exists && !ui.confirm(label + " (" + info.app_title_id + ") is already installed.",
                    "Reinstall it", "Keep the installed copy")) {
                ui.note("SKIPPED: kept the installed copy");
                return 0;
            }
            const fs::path work_bin = folder / "sce_sys/package/work.bin";
            if (is_app && fs::is_regular_file(work_bin, ec)) {
                emuenv.app_info = info;
                ui.step("Decrypting");
                problem = space_problem(emuenv.vita_fs_path, folder_bytes(folder));
                ok = problem.empty() && decrypt_install_nonpdrm_from(emuenv, work_bin, folder, app_dir, [&](float pct) { ui.progress(static_cast<int>(pct * 100.f)); });
                if (!ok)
                    ui.note(problem.empty() ? "FAILED: NoNpDrm decryption failed - see the log" : problem);
            } else if (is_app && fs::exists(folder / "sce_pfs", ec)) {
                ui.note("FAILED: encrypted dump without sce_sys/package/work.bin");
            } else if (is_app) {
                ui.step("Installing");
                ok = extracted ? replace_folder(folder, app_dir) : copy_tree_with_progress(folder, app_dir, ui, problem);
                if (!ok)
                    ui.note(problem.empty() ? "FAILED: could not copy the folder - see the log" : problem);
            } else {
                emuenv.app_info = info;
                const bool is_patch = info.app_category.contains("gp");
                if (is_patch && !fs::is_regular_file(app_dir / "sce_sys/param.sfo")) {
                    ui.note("FAILED: install the base game before its update");
                    return -1;
                }
                const fs::path app_license = emuenv.vita_fs_path / "ux0/license" / info.app_title_id / (info.app_content_id + ".rif");
                const fs::path license = is_patch && fs::is_regular_file(app_license) ? app_license : work_bin;
                const bool encrypted = fs::exists(folder / "sce_pfs") || fs::is_regular_file(work_bin);
                if (encrypted && fs::is_regular_file(license)) {
                    ui.step("Decrypting");
                    problem = space_problem(emuenv.vita_fs_path, folder_bytes(folder));
                    ok = problem.empty() && decrypt_install_nonpdrm_from(emuenv, license, folder, destination, [&](float pct) { ui.progress(static_cast<int>(pct * 100.f)); });
                } else if (encrypted) {
                    ui.note("FAILED: no license available to decrypt this content");
                    return -1;
                } else {
                    ui.step("Copying");
                    ok = copy_tree_with_progress(folder, destination, ui, problem);
                }
                if (ok && is_patch) {
                    ui.step("Applying the update");
                    ok = fs_utils::move_directory_contents(destination, app_dir);
                    if (ok)
                        fs_utils::remove_path(destination);
                }
                if (!ok)
                    ui.note(problem.empty() ? "FAILED (see the log)" : problem);
            }
        }
    } catch (const std::exception &e) {
        LOG_ERROR("install_folder('{}') threw: {}", folder.string(), e.what());
        ui.note(std::string("ERROR: ") + e.what());
        ok = false;
    }
    if (ok && is_app && !fs::is_regular_file(app_dir / "sce_sys" / "param.sfo", ec)) {
        ui.note("FAILED: " + label + " did not land in ux0/app/" + info.app_title_id);
        ok = false;
    }
    if (ok)
        ui.note("OK: " + label + suffix);
    return ok ? 1 : -1;
}

// What installing the Vita content found in a folder came to.
struct BundleResult {
    int installed = 0, skipped = 0, failed = 0;
    std::string problem; // why nothing could start: the scan failed, or no content
    bool quit = false; // the console is closing the app
};

// Installs every Vita content found in `root` (as a Vita had it: a game's
// folder, a NoNpDrm or FAGDec dump): games first, then updates and add-ons.
static BundleResult install_dump_folders(EmuEnvState &emuenv, InstallerUI &ui, const fs::path &root) {
    BundleResult result;
    struct Content {
        fs::path path;
        std::string title_id;
        int order;
    };
    std::vector<Content> contents;
    ui.step("Scanning folders");
    try {
        const auto scan = [&](auto &&self, const fs::path &folder, unsigned depth) -> void {
            if (fs::is_symlink(folder))
                return;
            if (fs::is_regular_file(folder / "sce_sys/param.sfo")) {
                vfs::FileBuffer param;
                sfo::SfoAppInfo info;
                if (!fs_utils::read_data(folder / "sce_sys/param.sfo", param)
                    || !sfo::get_param_info(info, param, emuenv.cfg.sys_lang))
                    throw std::runtime_error("Cannot read " + (folder / "sce_sys/param.sfo").string());
                const int order = info.app_category == "ac" ? 2 : info.app_category.contains("gp") ? 1 : 0;
                contents.push_back({ folder, info.app_title_id, order });
                return;
            }
            if (depth == 3)
                return;
            for (const auto &entry : fs::directory_iterator(folder))
                if (!fs::is_symlink(entry.path()) && fs::is_directory(entry.path()))
                    self(self, entry.path(), depth + 1);
        };
        scan(scan, root, 0);
    } catch (const std::exception &e) {
        LOG_ERROR("Installer: cannot scan folder '{}': {}", root.string(), e.what());
        ui.note(e.what());
        result.problem = "Folder scan failed. Nothing was installed.";
        return result;
    }
    if (contents.empty()) {
        result.problem = "No Vita content found in the selected folder.";
        return result;
    }
    std::sort(contents.begin(), contents.end(), [](const Content &a, const Content &b) {
        return a.order != b.order ? a.order < b.order : a.path < b.path;
    });
    int installed = 0, skipped = 0, failed = 0;
    std::vector<std::string> failed_apps;
    for (const auto &content : contents) {
        if (!appletMainLoop()) {
            result.quit = true;
            return result;
        }
        if (content.order != 0 && std::ranges::find(failed_apps, content.title_id) != failed_apps.end()) {
            ui.note("SKIPPED: base game installation failed for " + content.title_id);
            ++skipped;
            continue;
        }
        const int result = install_folder(emuenv, ui, content.path);
        if (result > 0)
            ++installed;
        else if (result == 0)
            ++skipped;
        else {
            ++failed;
            if (content.order == 0)
                failed_apps.push_back(content.title_id);
        }
    }
    fsdevCommitDevice("sdmc");
    result.installed = installed;
    result.skipped = skipped;
    result.failed = failed;
    return result;
}

static void bundle_done(InstallerUI &ui, const BundleResult &result) {
    if (result.quit)
        return;
    if (!result.problem.empty())
        ui.done(result.problem);
    else
        ui.done(fmt::format("Done. {} installed, {} skipped, {} failed.", result.installed, result.skipped, result.failed));
}



// Extracts the named members into `dest`, flattened to their base names so a
// crafted archive cannot write outside it. Returns what landed on disk.
static std::vector<fs::path> extract_nested(const fs::path &archive_path, const fs::path &dest,
    const std::vector<std::string> &members, InstallerUI &ui) {
    std::vector<fs::path> written;
    mz_zip_archive zip{};
    std::memset(&zip, 0, sizeof(zip));

    FILE *fp = std::fopen(archive_path.string().c_str(), "rb");
    if (!fp)
        return written;
    if (!mz_zip_reader_init_cfile(&zip, fp, 0, 0)) {
        std::fclose(fp);
        return written;
    }

    for (const std::string &member : members) {
        const mz_uint index = static_cast<mz_uint>(mz_zip_reader_locate_file(&zip, member.c_str(), nullptr, 0));
        mz_zip_archive_file_stat stat;
        if (!mz_zip_reader_file_stat(&zip, index, &stat))
            continue;

        const std::string leaf = fs::path(member).filename().string();
        if (leaf.empty() || leaf == "." || leaf == "..")
            continue;
        // Two members with one name (a zip of several games, each with its work.bin),
        // or another file of that name waiting in install/ (the user's own work.bin):
        // each kept, under a name of its own. What an earlier try left is written over:
        // the same file, or a package cut short (the console stopped as it unpacked).
        const auto name_taken = [&](const fs::path &path) {
            if (std::find(written.begin(), written.end(), path) != written.end())
                return true;
            std::error_code ec;
            if (!fs::exists(path, ec))
                return false;
            const uintmax_t size = fs::file_size(path, ec);
            if (ec)
                return true;
            if (stat.m_uncomp_size > (1u << 20))
                return size > stat.m_uncomp_size; // a package: the same size is the same one
            if (size != stat.m_uncomp_size)
                return true;
            std::vector<char> existing(static_cast<size_t>(size));
            FILE *const f = std::fopen(path.string().c_str(), "rb");
            const bool read = f && std::fread(existing.data(), 1, existing.size(), f) == existing.size();
            if (f)
                std::fclose(f);
            size_t member_size = 0;
            void *const member_data = read ? mz_zip_reader_extract_to_heap(&zip, index, &member_size, 0) : nullptr;
            const bool same = member_data && member_size == existing.size() && std::memcmp(member_data, existing.data(), member_size) == 0;
            mz_free(member_data);
            return !same;
        };
        fs::path out = dest / leaf;
        for (int n = 2; n < 100 && name_taken(out); n++)
            out = dest / (fs::path(leaf).stem().string() + "_" + std::to_string(n) + fs::path(leaf).extension().string());
        ui.step("Unpacking " + leaf);

        struct Sink {
            FILE *fp;
            uint64_t written;
            uint64_t total;
            InstallerUI *ui;
        } sink{ std::fopen(out.string().c_str(), "wb"), 0, stat.m_uncomp_size, &ui };
        if (!sink.fp) {
            ui.note("FAILED: cannot write " + leaf);
            continue;
        }
        std::vector<char> io_buffer(4u * 1024 * 1024);
        std::setvbuf(sink.fp, io_buffer.data(), _IOFBF, io_buffer.size());

        const auto write_cb = [](void *user, mz_uint64, const void *buf, size_t n) -> size_t {
            Sink *s = static_cast<Sink *>(user);
            if (std::fwrite(buf, 1, n, s->fp) != n)
                return 0;
            s->written += n;
            if (s->total)
                s->ui->progress(static_cast<int>(s->written * 100 / s->total));
            return n;
        };
        const bool ok = mz_zip_reader_extract_to_callback(&zip, index, write_cb, &sink, 0);
        const bool flushed = std::fflush(sink.fp) == 0 && fsync(fileno(sink.fp)) == 0;
        std::fclose(sink.fp);

        if (!ok || !flushed || sink.written != stat.m_uncomp_size) {
            LOG_ERROR("Installer: failed to unpack '{}' from '{}'", member, archive_path.string());
            ui.note("FAILED: could not unpack " + leaf);
            std::error_code ec;
            fs::remove(out, ec);
            continue;
        }
        written.push_back(out);
    }

    mz_zip_reader_end(&zip);
    std::fclose(fp);
    if (!written.empty())
        fsdevCommitDevice("sdmc");
    return written;
}

static bool folder_has_ext(const fs::path &folder, const char *extension) {
    std::error_code ec;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
        if (it->is_regular_file(ec) && lower(it->path().extension().string()) == extension
            && !it->path().filename().string().starts_with("._"))
            return true;
    return false;
}

static bool folder_has_vpk(const fs::path &folder) {
    return folder_has_ext(folder, ".vpk");
}

// A game in a folder of its own: its .pkg files (the game, its update, its DLC)
// with their work.bin, so several games can wait at once, each work.bin under
// its own name.
static bool folder_has_pkg(const fs::path &folder) {
    return folder_has_ext(folder, ".pkg");
}

// A game dumped from a Vita as its folders, not zipped (NoNpDrm or FAGDec:
// ux0:app/<title ID> as it was, NoNpDrm's licence in sce_sys/package/work.bin),
// maybe with its update's and add-ons' folders: a param.sfo in the folder or
// up to three folders down.
static bool folder_has_dump(const fs::path &folder, unsigned depth = 0) {
    std::error_code ec;
    if (fs::is_symlink(folder, ec))
        return false;
    if (fs::is_regular_file(folder / "sce_sys/param.sfo", ec))
        return true;
    if (depth == 3)
        return false;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        const std::string name = it->path().filename().string();
        std::error_code inner;
        if (!name.starts_with(".") && !it->is_symlink(inner) && it->is_directory(inner) && folder_has_dump(it->path(), depth + 1))
            return true;
    }
    return false;
}

// True when `folder` is a standalone Vita dump (or a dump-only bundle such as
// app/<id> + patch/<id>) with no packages, archives, or firmware beside it.
// Mixed folders fall through to the full folder scan so every item installs.
static bool is_only_dump_folder(const fs::path &folder) {
    std::error_code ec;
    if (fs::is_regular_file(folder / "sce_sys/param.sfo", ec) && !ec)
        return true;
    if (!folder_has_dump(folder))
        return false;
    for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code entry_ec;
        const fs::path p = it->path();
        const std::string fn = lower(p.filename().string());
        if (fn.empty() || fn.starts_with(".") || fn.ends_with(".installed"))
            continue;
        if (it->is_regular_file(entry_ec) && !entry_ec) {
            const std::string ext = lower(p.extension().string());
            if (ext == ".pkg" || ext == ".vpk" || ext == ".zip" || ext == ".7z" || ext == ".vci"
                || ext == ".pup" || fn == "libshacccg.suprx")
                return false;
        } else if (it->is_directory(entry_ec) && !entry_ec) {
            if (folder_has_vpk(p) || folder_has_pkg(p))
                return false;
        }
    }
    return true;
}

// A port's data (the files of the Android game an so_loader port runs) goes to
// ux0:data next to its .vpk: in a folder of the port's own, every folder beside
// the .vpk; loose in install/, the folders whose name starts the .vpk's
// (superhexagon/ for superhexagon_vita.vpk).
static std::vector<fs::path> port_data_folders(const fs::path &vpk, const fs::path &staging_dir) {
    std::vector<fs::path> folders;
    const fs::path parent = vpk.parent_path();
    // install/ and its helper folders are not a port's own folder; only a
    // subfolder directly under staging (install/<port>/) counts as an own folder
    // so unrelated sibling folders on USB, SMB, or custom SD paths are not copied.
    (void)staging_dir;
    const bool own_folder = !is_staging_folder(parent) && is_staging_folder(parent.parent_path());
    const std::string stem = lower(vpk.stem().string());
    std::error_code ec;
    for (fs::directory_iterator it(parent, ec), end; !ec && it != end; it.increment(ec)) {
        if (!it->is_directory(ec))
            continue;
        const fs::path folder = it->path();
        const std::string name = lower(folder.filename().string());
        if (name.empty() || name.starts_with(".") || name.ends_with(".installed") || name == "sce_sys" || name == "sce_module")
            continue;
        // An install helper folder, a game's own folder, or another port's is not this one's data.
        if (is_staging_folder(folder) || fs::exists(folder / "sce_sys/param.sfo", ec) || folder_has_dump(folder)
            || folder_has_vpk(folder) || folder_has_pkg(folder))
            continue;
        if (own_folder || stem.starts_with(name))
            folders.push_back(folder);
    }
    return folders;
}

// Moves a port's data folder to ux0:data when it lives in install/ (the same
// card: instant), or copies it without modifying sources on USB, SMB, or custom
// user folders.
static bool move_port_data(EmuEnvState &emuenv, InstallerUI &ui, const fs::path &folder) {
    const fs::path destination = emuenv.vita_fs_path / "ux0/data" / folder.filename();
    const bool staged = is_staging_folder(folder.parent_path()) || is_staging_folder(folder.parent_path().parent_path());
    std::error_code ec;
    fs::create_directories(destination.parent_path(), ec);
    if (staged && !fs::exists(destination, ec)) {
        fs::rename(folder, destination, ec);
        if (!ec)
            return true;
        LOG_WARN("Installer: could not move {} ({}), copying it", folder.string(), ec.message());
    }
    ui.step("Copying its data");
    std::string problem;
    if (!copy_tree_with_progress(folder, destination, ui, problem, true)) {
        if (!problem.empty())
            LOG_ERROR("Installer: {}: {}", folder.string(), problem);
        return false;
    }
    if (staged)
        fs_utils::remove_path(folder);
    return true;
}

class ScopedCoutTee {
public:
    ScopedCoutTee()
        : old_(std::cout.rdbuf())
        , tee_(old_) {
        std::cout.rdbuf(&tee_);
    }

    ~ScopedCoutTee() {
        std::cout.rdbuf(old_);
    }

    ScopedCoutTee(const ScopedCoutTee &) = delete;
    ScopedCoutTee &operator=(const ScopedCoutTee &) = delete;

private:
    std::streambuf *old_;
    TeeLogBuf tee_;
};

static bool is_decrypted_vita_eboot(const fs::path &eboot_path) {
    FILE *fp = std::fopen(eboot_path.string().c_str(), "rb");
    if (!fp)
        return false;
    unsigned char magic[4] = {};
    const size_t n = std::fread(magic, 1, sizeof(magic), fp);
    std::fclose(fp);
    if (n != sizeof(magic))
        return false;
    return (magic[0] == 'S' && magic[1] == 'C' && magic[2] == 'E' && magic[3] == 0)
        || (magic[0] == 0x7F && magic[1] == 'E' && magic[2] == 'L' && magic[3] == 'F');
}

// Decrypts Welcome Park (NPXS10007) from the firmware's pd0 copy into ux0:app
// using the user's installed work.bin / .rif license, leaving pd0 untouched.
// Returns +1 on install, 0 if firmware is missing or already decrypted (when !force),
// or -1 on decryption failure.
static int install_welcome_park_from_firmware(EmuEnvState &emuenv, InstallerUI &ui, const fs::path &license_path, bool force) {
    constexpr const char *WELCOME_PARK_ID = "NPXS10007";
    const fs::path pd0_dir = emuenv.vita_fs_path / "pd0/app" / WELCOME_PARK_ID;
    const fs::path ux0_dir = emuenv.vita_fs_path / "ux0/app" / WELCOME_PARK_ID;
    std::error_code ec;
    if (!fs::is_regular_file(pd0_dir / "sce_sys/param.sfo", ec) || ec
        || !fs::is_regular_file(pd0_dir / "eboot.bin", ec) || ec) {
        return 0;
    }
    if (!force && fs::is_regular_file(ux0_dir / "sce_sys/param.sfo", ec) && !ec
        && is_decrypted_vita_eboot(ux0_dir / "eboot.bin")) {
        return 0;
    }

    sfo::SfoAppInfo info;
    vfs::FileBuffer param;
    if (fs_utils::read_data(pd0_dir / "sce_sys/param.sfo", param)
        && sfo::get_param_info(info, param, emuenv.cfg.sys_lang)) {
        emuenv.app_info = info;
    } else {
        emuenv.app_info = {};
        emuenv.app_info.app_title_id = WELCOME_PARK_ID;
        emuenv.app_info.app_title = "Welcome Park";
        emuenv.app_info.app_category = "gd";
    }
    const std::string title = emuenv.app_info.app_title.empty() ? std::string("Welcome Park") : emuenv.app_info.app_title;
    const std::vector<std::string> icons = {
        (ux0_dir / "sce_sys/icon0.png").string(),
        (ux0_dir.parent_path() / (std::string(".") + WELCOME_PARK_ID + ".decrypting") / "sce_sys/icon0.png").string(),
    };
    ui.item("App", title, WELCOME_PARK_ID, icons);
    ui.step("Decrypting from PS Vita firmware");

    bool ok = false;
    {
        ScopedCoutTee cout_tee;
        ok = decrypt_install_nonpdrm_from(emuenv, license_path, pd0_dir, ux0_dir,
            [&](float pct) { ui.progress(static_cast<int>(pct * 100.f)); });
    }
    if (ok && (!fs::is_regular_file(ux0_dir / "sce_sys/param.sfo", ec) || ec || !is_decrypted_vita_eboot(ux0_dir / "eboot.bin"))) {
        LOG_ERROR("Installer: Welcome Park decryption reported success but ux0/app/NPXS10007 is incomplete");
        ok = false;
    }
    if (ok) {
        ui.note("OK: " + title);
        return 1;
    }
    ui.note("FAILED: could not decrypt Welcome Park with this license");
    return -1;
}

void run_install(EmuEnvState &emuenv, InstallerUI &ui, const fs::path &target = {}) {
    // A non-empty `target` is a single file or folder picked in the Library or
    // File Explorer. Otherwise install waiting items across all scan folders.
    std::error_code single_ec;
    const bool single = !target.empty() && fs::is_regular_file(target, single_ec) && !single_ec;
    const bool single_folder = !target.empty() && fs::is_directory(target, single_ec) && !single_ec;
    const fs::path staging_dir = fs::path(VITA3K_SWITCH_SD_DIR "install");
    const fs::path install_dir = single ? target.parent_path() : (single_folder ? target : staging_dir);

    const bool aes_ok = aes_selftest();
    LOG_INFO("Installer AES self-test: {}", aes_ok ? "PASS" : "FAIL (crypto broken!)");
    if (!aes_ok) {
        ui.step("Installer unavailable");
        ui.note("AES self-test failed. Package installation was stopped to avoid writing corrupt data.");
        return;
    }
    if (single)
        LOG_WARN("Installer target: single file '{}'", target.string());
    if (single_folder && is_only_dump_folder(target)) {
        const BundleResult result = install_dump_folders(emuenv, ui, target);
        // A dump waiting in install/ (picked in the Library) is marked like the
        // files there once it is in, so it does not wait again.
        if (!result.quit && result.problem.empty() && result.failed == 0 && result.installed > 0 && is_staging_folder(target.parent_path())
            && !is_staging_folder(target))
            mark_installed(target);
        bundle_done(ui, result);
        return;
    }
    if (!target.empty() && !single && !single_folder) {
        ui.done("The selected file or folder is unavailable.");
        return;
    }

    try {
        if (!single && !single_folder && !fs::exists(staging_dir))
            fs::create_directories(staging_dir);
    } catch (const std::exception &e) {
        ui.note("Cannot access " + staging_dir.string() + ": " + e.what());
    }

    // A zRIF typed into the launcher for the staged package, used when the package
    // has no work.bin next to it. Read once and consumed, so a stale key can never
    // be applied to a later, unrelated install.
    std::string staged_zrif;
    {
        const char *const zrif_marker = VITA3K_SWITCH_SD_DIR "install_zrif.txt";
        if (FILE *zf = std::fopen(zrif_marker, "r")) {
            char buf[1024] = { 0 };
            if (std::fgets(buf, sizeof(buf), zf)) {
                std::string line(buf);
                while (!line.empty() && (line.back() == '\n' || line.back() == '\r'
                    || line.back() == ' ' || line.back() == '\t'))
                    line.pop_back();
                if (!line.empty()) {
                    if (validate_zrif(line))
                        staged_zrif = std::move(line);
                    else
                        ui.note("Ignoring the staged zRIF: it is not a valid license key.");
                }
            }
            std::fclose(zf);
            std::remove(zrif_marker);
        }
    }

    // Categorise the files to install. Order of processing matters: firmware first,
    // then licenses (so find_pkg_zrif can locate them), then packages, then
    // archives (which carry their own contents and need no license).
    std::vector<fs::path> pups, licenses, pkgs, archives, shader_compilers, compiler_tools;
    // Games waiting in folders of their own (install/<any name>/, with the .pkg
    // files and their work.bin): done with like the files of install/ itself.
    std::vector<fs::path> game_folders;
    // Games dumped as their folders (NoNpDrm, FAGDec), not zipped: install/<any name>/.
    std::vector<fs::path> dump_folders;
    std::error_code size_error;
    const auto push_unique = [](std::vector<fs::path> &list, const fs::path &p) {
        const fs::path norm = normalize_folder_path(p);
        if (std::none_of(list.begin(), list.end(), [&](const fs::path &existing) { return normalize_folder_path(existing) == norm; }))
            list.push_back(p);
    };
    const auto categorise = [&](const fs::path &p) {
        const std::string ext = lower(p.extension().string());
        const std::string fn = lower(p.filename().string());
        // macOS leaves a "._name" metadata file beside every file it copies to
        // a FAT card; it is not the file itself.
        if (fn.starts_with("._"))
            return;
        if (ext == ".pup")
            push_unique(pups, p);
        else if (fn == "libshacccg.suprx")
            push_unique(shader_compilers, p);
        else if (is_license(p))
            push_unique(licenses, p);
        else if (ext == ".pkg")
            push_unique(pkgs, p);
        else if (ext == ".vpk" && fs::file_size(p, size_error) == switch_download::SHADER_COMPILER_VPK_SIZE)
            push_unique(compiler_tools, p); // the PIB Configuration Tool, carried from a computer: its compiler is taken out
        else if (ext == ".vpk" || ext == ".zip" || ext == ".7z" || ext == ".vci")
            push_unique(archives, p);
    };
    try {
        if (single) {
            // A game's own folder (install/<game>/ or install/Games/<game>/), not install/ or a helper folder.
            if (lower(target.extension().string()) == ".pkg" && !is_staging_folder(target.parent_path())
                && is_staging_folder(target.parent_path().parent_path()))
                game_folders.push_back(target.parent_path());
            categorise(target); // the picked file itself...
            // ...plus a license sitting next to it, but only for a package. An
            // archive carries its own content, and when it is installed in place
            // this folder belongs to the user and may hold unrelated .bin files.
            if (!pkgs.empty()) {
                for (const auto &entry : fs::directory_iterator(install_dir)) {
                    if (!entry.is_regular_file())
                        continue;
                    if (is_license(entry.path()))
                        licenses.push_back(entry.path());
                }
            }
        } else {
            // Single non-dump folder (from File Explorer) or all configured scan
            // folders (staging + custom SD/USB/SMB folders).
            std::vector<fs::path> scan_dirs;
            if (single_folder) {
                scan_dirs.push_back(target);
            } else {
                for (const std::string &folder : switch_scan_folders())
                    push_unique(scan_dirs, fs::path(folder));
            }
            for (const fs::path &scan_dir : scan_dirs) {
                const bool staged_dir = is_staging_folder(scan_dir);
                if (staged_dir) {
                    std::error_code dir_ec;
                    for (fs::directory_iterator it(scan_dir, dir_ec), end; !dir_ec && it != end; it.increment(dir_ec)) {
                        std::error_code entry_ec;
                        const std::string name = lower(it->path().filename().string());
                        if (it->is_regular_file(entry_ec) && !entry_ec)
                            categorise(it->path());
                        else if (!it->is_directory(entry_ec) || entry_ec || name.starts_with(".") || name.ends_with(".installed")
                            || is_staging_folder(it->path()))
                            continue;
                        else if (folder_has_vpk(it->path())) {
                            std::error_code inner_ec;
                            for (fs::directory_iterator inner(it->path(), inner_ec), iend; !inner_ec && inner != iend; inner.increment(inner_ec))
                                if (inner->is_regular_file(entry_ec) && !entry_ec && lower(inner->path().extension().string()) == ".vpk")
                                    push_unique(archives, inner->path());
                        } else if (folder_has_pkg(it->path())) {
                            game_folders.push_back(it->path());
                            std::error_code inner_ec;
                            for (fs::directory_iterator inner(it->path(), inner_ec), iend; !inner_ec && inner != iend; inner.increment(inner_ec)) {
                                if (!inner->is_regular_file(entry_ec) || entry_ec)
                                    continue;
                                const std::string fn = lower(inner->path().filename().string());
                                const std::string ext = lower(inner->path().extension().string());
                                if (ext == ".pkg" || fn == "work.bin" || ext == ".rif" || ext == ".bin")
                                    categorise(inner->path());
                            }
                        } else if (folder_has_dump(it->path())) {
                            dump_folders.push_back(it->path());
                        }
                    }
                    continue;
                }

                // Custom scan folder or File Explorer target: bounded BFS up to
                // depth 2 (matching LibraryWorker) with a per-folder cap.
                constexpr unsigned MAX_CUSTOM_DEPTH = 2;
                constexpr size_t MAX_CUSTOM_DIRS = 256;
                std::vector<std::pair<fs::path, unsigned>> queue;
                queue.push_back({ scan_dir, 0 });
                size_t visited_dirs = 0;
                for (size_t qi = 0; qi < queue.size() && visited_dirs < MAX_CUSTOM_DIRS; ++qi) {
                    const fs::path cur = queue[qi].first;
                    const unsigned depth = queue[qi].second;
                    visited_dirs++;
                    std::error_code sfo_ec;
                    if (fs::is_regular_file(cur / "sce_sys/param.sfo", sfo_ec) && !sfo_ec) {
                        push_unique(dump_folders, cur);
                        continue;
                    }
                    std::error_code dir_ec;
                    for (fs::directory_iterator it(cur, dir_ec), end; !dir_ec && it != end; it.increment(dir_ec)) {
                        std::error_code entry_ec, link_ec;
                        const fs::path p = it->path();
                        const std::string name = lower(p.filename().string());
                        if (it->is_regular_file(entry_ec) && !entry_ec) {
                            categorise(p);
                        } else if (depth < MAX_CUSTOM_DEPTH && it->is_directory(entry_ec) && !entry_ec && !it->is_symlink(link_ec)
                            && !name.empty() && !name.starts_with(".") && !name.ends_with(".installed")
                            && name != "$recycle.bin" && name != "system volume information"
                            && name != "nintendo" && name != "atmosphere" && name != "bootloader" && name != "emummc"
                            && name != "sce_sys" && name != "sce_module" && name != "sce_pfs"
                            && name != "ux0" && name != "vita" && !is_staging_folder(p)) {
                            std::error_code sub_sfo_ec;
                            if (fs::is_regular_file(p / "sce_sys/param.sfo", sub_sfo_ec) && !sub_sfo_ec)
                                push_unique(dump_folders, p);
                            else if (queue.size() < MAX_CUSTOM_DIRS)
                                queue.push_back({ p, depth + 1 });
                        }
                    }
                }
            }
        }
    } catch (const std::exception &e) {
        ui.note(std::string("Scan failed: ") + e.what());
    }

    // A .zip holding a .pkg (+ work.bin) or a .vpk rather than the app content
    // itself: unpack those and treat them as ordinary inputs. Anything that has
    // real content is left for install_archive.
    bool pkg_failed = false; // if any package failed/was skipped, keep the work.bin(s) for a retry
    int items_ok = 0, items_failed = 0; // drives the closing summary
    int items_no_license = 0; // of those, the ones a work.bin/zRIF would fix

    std::vector<std::unique_ptr<ExtractedSevenZip>> sevenzip_extractions;
    std::vector<fs::path> sevenzip_sources, base_folders, extra_folders;
    // Zips whose packages were unpacked into install/ (extract_nested): marked done
    // like a .7z once everything installed, or they would be unpacked again next time.
    std::vector<fs::path> nested_sources;
    bool sevenzip_complete = true;
    {
        std::vector<fs::path> inputs;
        inputs.swap(archives);
        for (const auto &archive : inputs) {
            if (lower(archive.extension().string()) != ".7z") {
                archives.push_back(archive);
                continue;
            }
            ui.item("Archive", archive.stem().string(), archive.filename().string(), {});
            ui.step("Unpacking");
            try {
                std::string current_file;
                auto extracted = extract_seven_zip(archive, staging_dir,
                    [&](const std::string &name, uint64_t done, uint64_t total) {
                        if (current_file != name) {
                            current_file = name;
                            ui.step("Unpacking " + fs::path(name).filename().string());
                        }
                        ui.progress(total ? static_cast<int>(static_cast<double>(done) / total * 100) : 100);
                    });
                std::vector<fs::path> folders;
                for (const auto &file : extracted->files)
                    if (file.filename() == "param.sfo" && file.parent_path().filename() == "sce_sys")
                        folders.push_back(file.parent_path().parent_path());
                const auto inside = [](const fs::path &file, const fs::path &folder) {
                    const fs::path relative = file.lexically_relative(folder);
                    return !relative.empty() && *relative.begin() != "..";
                };
                std::sort(folders.begin(), folders.end());
                std::vector<fs::path> roots;
                for (const auto &folder : folders) {
                    if (std::any_of(roots.begin(), roots.end(), [&](const fs::path &root) { return inside(folder, root); }))
                        continue;
                    roots.push_back(folder);
                    vfs::FileBuffer param;
                    sfo::SfoAppInfo info;
                    const bool extra = fs_utils::read_data(folder / "sce_sys/param.sfo", param)
                        && sfo::get_param_info(info, param, emuenv.cfg.sys_lang)
                        && (info.app_category.contains("gp") || info.app_category == "ac");
                    (extra ? extra_folders : base_folders).push_back(folder);
                }
                size_t installables = roots.size();
                bool has_package = false;
                for (const auto &file : extracted->files) {
                    if (std::any_of(roots.begin(), roots.end(), [&](const fs::path &root) { return inside(file, root); }))
                        continue;
                    const std::string extension = lower(file.extension().string());
                    if (extension == ".7z")
                        continue;
                    if (is_installable_member(file.string()) || extension == ".zip") {
                        categorise(file);
                        has_package |= extension == ".pkg";
                        ++installables;
                    }
                }
                if (has_package) {
                    std::error_code error;
                    for (fs::directory_iterator it(archive.parent_path(), error), end; !error && it != end; it.increment(error)) {
                        const std::string name = lower(it->path().filename().string());
                        if (it->is_regular_file(error) && (name == "work.bin" || lower(it->path().extension().string()) == ".rif"))
                            push_unique(licenses, it->path());
                    }
                }
                if (!installables)
                    throw std::runtime_error("The 7z archive contains no Vita game folders, packages or licenses");
                sevenzip_sources.push_back(archive);
                sevenzip_extractions.push_back(std::move(extracted));
            } catch (const std::exception &error) {
                LOG_ERROR("7z installation '{}': {}", archive.string(), error.what());
                ui.note(std::string("FAILED: ") + error.what());
                ++items_failed;
                pkg_failed = true;
                sevenzip_complete = false;
            }
        }
    }

    std::map<std::string, std::string> archive_hint; // why an archive had nothing to install
    if (!archives.empty()) {
        std::vector<fs::path> direct, unpacked;
        for (const auto &archive : archives) {
            if (lower(archive.extension().string()) == ".vci") {
                direct.push_back(archive);
                continue;
            }
            const NestedScan scan = scan_archive(archive);
            if (scan.direct_content || scan.installables.empty()) {
                if (!scan.direct_content) {
                    std::string kinds;
                    for (const auto &ext : scan.other_extensions)
                        kinds += (kinds.empty() ? "" : " ") + ext;
                    LOG_WARN("Installer: '{}' has no Vita content; it contains: {}",
                        archive.filename().string(), kinds.empty() ? "(nothing recognisable)" : kinds);
                    archive_hint[archive.string()] = kinds.empty()
                        ? "it holds no Vita content"
                        : "it holds only " + kinds;
                }
                direct.push_back(archive);
                continue;
            }
            // Unpacking a multi-gigabyte package takes minutes, and a .pkg without
            // a licence cannot be installed at the end of it. Ask first rather than
            // spending that time and then reporting SKIPPED.
            if (scan.has_package && !scan.has_license && staged_zrif.empty()) {
                bool license_beside = false;
                std::error_code scan_ec;
                for (fs::directory_iterator it(archive.parent_path(), scan_ec), end;
                     !scan_ec && it != end; it.increment(scan_ec)) {
                    const std::string leaf = lower(it->path().filename().string());
                    const std::string ext = lower(it->path().extension().string());
                    if (leaf == "work.bin" || ext == ".rif") {
                        license_beside = true;
                        push_unique(licenses, it->path());
                    }
                }
                if (!license_beside
                    && !ui.confirm(archive.filename().string()
                            + " holds a .pkg but no licence, and none was found next to it. "
                              "Unpacking takes several minutes and will fail without one.",
                        "Unpack anyway", "Skip and enter a zRIF first")) {
                    ui.note("SKIPPED: no licence. Enter its zRIF in the launcher, or put the work.bin next to the archive.");
                    items_failed++;
                    items_no_license++;
                    pkg_failed = true;
                    continue;
                }
            }

            ui.step("Archive: " + archive.filename().string());
            const auto extracted = extract_nested(archive, staging_dir, scan.installables, ui);
            if (extracted.empty()) {
                direct.push_back(archive);
                continue;
            }
            if (extracted.size() == scan.installables.size())
                nested_sources.push_back(archive);
            unpacked.insert(unpacked.end(), extracted.begin(), extracted.end());
        }
        archives = std::move(direct);
        for (const auto &file : unpacked)
            categorise(file);
    }

    if (pups.empty() && licenses.empty() && pkgs.empty() && archives.empty() && shader_compilers.empty() && compiler_tools.empty()
        && base_folders.empty() && extra_folders.empty() && dump_folders.empty() && items_failed == 0) {
        ui.step("Nothing to install");
        ui.note("Nothing to install. Put a game's .pkg with its work.bin, its dumped folder (NoNpDrm), homebrew (.vpk, .zip, .7z) or the firmware's PSP2UPDAT.PUP in "
            + install_dir.string() + ".");
    }

    // Sources that installed successfully, offered for deletion at the end to free
    // space (firmware PUPs total ~350 MB; a game PKG can be several GB).
    std::vector<fs::path> to_delete;
    std::vector<fs::path> copied_licenses;

    // Rename a processed drop-folder file so the next scan skips it (avoids
    // re-extracting the multi-GB PKG / firmware on every run). Returns the resulting
    // path so the caller can offer it for deletion. A browser-picked single file is
    // left where the user keeps it (the delete prompt still offers to remove it).
    // A source the launcher did not stage into install/ is the user's own file,
    // sitting wherever they keep it. Installing it in place must not rename it or
    // offer to delete it.
    const auto is_staged = [&game_folders](const fs::path &p) {
        return is_staging_folder(p.parent_path())
            || std::find(game_folders.begin(), game_folders.end(), p.parent_path()) != game_folders.end();
    };
    // Only files inside Vista's staging folder (install/ or its helper/game
    // subfolders) are marked .installed or offered for deletion. Files on USB,
    // SMB, or custom user scan folders are never modified.
    const auto mark_done = [&is_staged](const fs::path &p) -> fs::path {
        return is_staged(p) ? mark_installed(p) : p;
    };
    const auto app_already_installed = [&emuenv](const std::string &title_id) {
        if (title_id.empty())
            return false;
        std::error_code ec;
        return fs::is_regular_file(emuenv.vita_fs_path / "ux0/app" / title_id / "sce_sys/param.sfo", ec) && !ec;
    };

    // Each step is wrapped so a single failure (e.g. a license that is already
    // installed) logs and continues instead of aborting with an unhandled
    // exception.
    for (const auto &pup : pups) {
        ui.item("Firmware", "PS Vita system software", pup.filename().string(), {});
        ui.step("Installing");
        try {
            const std::string ver = install_pup(emuenv.vita_fs_path, pup,
                [&](uint32_t pct) { ui.progress(static_cast<int>(pct)); });
            if (ver.empty()) {
                ui.note("FAILED");
                items_failed++;
            } else {
                ui.note("OK (" + ver + ")");
                items_ok++;
                const fs::path done = mark_done(pup);
                if (is_staged(done))
                    to_delete.push_back(done);
                if (const fs::path wp_lic = find_title_license(emuenv.vita_fs_path, "NPXS10007"); !wp_lic.empty()) {
                    const int wp = install_welcome_park_from_firmware(emuenv, ui, wp_lic, false);
                    if (wp > 0)
                        items_ok++;
                    else if (wp < 0)
                        items_failed++;
                }
            }
        } catch (const std::exception &e) {
            ui.note(std::string("ERROR: ") + e.what());
            items_failed++;
        }
    }

    // Sony's shader compiler, which vitaGL homebrew loads from ur0:data.
    for (const auto &compiler : shader_compilers) {
        ui.item("System", "Shader compiler", compiler.filename().string(), {});
        ui.step("Copying");
        std::error_code ec;
        const fs::path destination = emuenv.vita_fs_path / "ur0/data/libshacccg.suprx";
        fs::create_directories(destination.parent_path(), ec);
        if (fs_utils::copy_file(compiler, destination)) {
            ui.note("OK");
            items_ok++;
            const fs::path done = mark_done(compiler);
            if (is_staged(done))
                to_delete.push_back(done);
        } else {
            ui.note("FAILED: cannot copy it to ur0:data");
            items_failed++;
        }
    }

    // The PIB Configuration Tool's VPK (put on the card from a computer, for a
    // console with no internet): the shader compiler inside its eboot.bin,
    // checked against the release's pinned hashes as the download is.
    for (const auto &tool : compiler_tools) {
        ui.item("System", "Shader compiler", tool.filename().string(), {});
        ui.step("Taking it out of the PIB Configuration Tool");
        std::vector<uint8_t> vpk, module;
        std::string why;
        bool ok = false;
        if (FILE *f = std::fopen(tool.string().c_str(), "rb")) {
            vpk.resize(switch_download::SHADER_COMPILER_VPK_SIZE);
            ok = std::fread(vpk.data(), 1, vpk.size(), f) == vpk.size();
            std::fclose(f);
        }
        ok = ok && switch_download::extract_shader_compiler(vpk, module, why);
        const fs::path destination = emuenv.vita_fs_path / "ur0/data/libshacccg.suprx";
        std::error_code ec;
        if (ok) {
            fs::create_directories(destination.parent_path(), ec);
            FILE *out = std::fopen(destination.string().c_str(), "wb");
            ok = out && std::fwrite(module.data(), 1, module.size(), out) == module.size();
            if (out)
                ok = std::fclose(out) == 0 && ok;
            if (!ok)
                why = "it could not be written to ur0:data";
        }
        if (ok) {
            ui.note("OK");
            items_ok++;
            const fs::path done = mark_done(tool);
            if (is_staged(done))
                to_delete.push_back(done);
        } else {
            // Not the tool after all (a homebrew of the same size): it installs as one.
            LOG_INFO("Install: {} is not the PIB Configuration Tool ({}); installing it as homebrew", tool.string(), why);
            archives.push_back(tool);
            ui.note("Not the PIB Configuration Tool: installed as homebrew");
        }
    }

    for (const auto &lic : licenses) {
        ui.item("License", lic.filename().string(), {}, {});
        ui.step("Adding the license");
        try {
            const bool ok = copy_license(emuenv, lic);
            if (ok) {
                if (emuenv.license_title_id == "NPXS10007") {
                    const fs::path installed_lic = emuenv.vita_fs_path / "ux0/license/NPXS10007"
                        / fmt::format("{}.rif", emuenv.license_content_id);
                    const bool force_wp = !target.empty() || is_staged(lic);
                    const int wp = install_welcome_park_from_firmware(emuenv, ui, installed_lic, force_wp);
                    if (wp > 0) {
                        const fs::path done = mark_done(lic);
                        if (is_staged(done))
                            to_delete.push_back(done);
                        items_ok++;
                    } else if (wp < 0) {
                        if (!app_already_installed("NPXS10007")) {
                            std::error_code rm_ec;
                            fs::remove(installed_lic, rm_ec);
                        }
                        items_failed++;
                        pkg_failed = true;
                    } else if (app_already_installed("NPXS10007")) {
                        copied_licenses.push_back(lic);
                        ui.note("OK");
                        items_ok++;
                    } else {
                        copied_licenses.push_back(lic);
                        ui.note("OK (license saved; install PS Vita firmware to unlock Welcome Park)");
                        items_ok++;
                    }
                } else {
                    copied_licenses.push_back(lic);
                    ui.note("OK");
                    items_ok++;
                }
            } else {
                ui.note("FAILED (invalid license or storage error)");
                items_failed++;
            }
        } catch (const std::exception &e) {
            ui.note(std::string("ERROR: ") + e.what());
            items_failed++;
        }
    }

    // Tee std::cout -> logger for the whole PKG stage so psvpfstools' PFS
    // mount/decrypt/keystone diagnostics (and any failure) are recorded in
    // vista.log instead of vanishing onto the console.
    std::streambuf *const cout_old = std::cout.rdbuf();
    TeeLogBuf cout_tee(cout_old);
    std::cout.rdbuf(&cout_tee);
    const auto install_extracted_folders = [&](const std::vector<fs::path> &folders) {
        for (const auto &folder : folders) {
            try {
                const int installed = install_folder(emuenv, ui, folder, true);
                if (installed > 0)
                    ++items_ok;
                else {
                    sevenzip_complete = false;
                    if (installed < 0) {
                        ++items_failed;
                        pkg_failed = true;
                    }
                }
            } catch (const std::exception &error) {
                ui.note(std::string("FAILED: ") + error.what());
                ++items_failed;
                pkg_failed = true;
                sevenzip_complete = false;
            }
        }
    };
    install_extracted_folders(base_folders);
    const auto install_package = [&](const fs::path &pkg) {
        {
            // The package says what it is before it unpacks (its param.sfo is
            // outside the encrypted part).
            sfo::SfoAppInfo pkg_info;
            std::string kind = "Package", title = pkg.stem().string(), detail = pkg.filename().string();
            std::vector<std::string> icons;
            if (peek_pkg_info(pkg, pkg_info, emuenv.cfg.sys_lang)) {
                kind = content_kind(pkg_info.app_category);
                if (!pkg_info.app_title.empty())
                    title = pkg_info.app_title;
                if (!pkg_info.app_title_id.empty())
                    detail = pkg_info.app_title_id;
                icons = app_icons(emuenv, pkg_info.app_title_id);
                // During "Install all", skip base games already installed from
                // non-staging folders (USB/SMB/custom SD) since they aren't renamed.
                if (target.empty() && !is_staged(pkg) && !pkg_info.app_category.contains("gp")
                    && pkg_info.app_category != "ac" && pkg_info.app_category != "theme"
                    && app_already_installed(pkg_info.app_title_id)) {
                    LOG_INFO("Installer: skipping already-installed external package '{}' ({})", pkg.filename().string(), pkg_info.app_title_id);
                    return;
                }
            }
            ui.item(kind, title, detail, icons);
            ui.step("Unpacking");
        }
        try {
            std::string patch_title_id;
            if (pkg_is_patch(pkg, &patch_title_id)
                && !fs::is_regular_file(emuenv.vita_fs_path / "ux0/app" / patch_title_id / "sce_sys" / "param.sfo")) {
                ui.note("SKIPPED: install " + patch_title_id + " before its update.");
                items_failed++;
                pkg_failed = true;
                return;
            }
            // Extraction and decryption keep two copies of the contents on the
            // card until the end, and the decrypt step does not notice a full card.
            std::error_code size_error;
            const uintmax_t pkg_bytes = fs::file_size(pkg, size_error);
            if (const std::string problem = space_problem(emuenv.vita_fs_path, size_error ? 0 : pkg_bytes * 2); !problem.empty()) {
                ui.note(problem);
                items_failed++;
                pkg_failed = true;
                return;
            }
            std::string zrif = find_pkg_zrif(pkg, emuenv.vita_fs_path);
            if (zrif.empty())
                zrif = staged_zrif; // typed into the launcher for this package
            if (zrif.empty()) {
                LOG_ERROR("No license or zRIF for {}; skipping before extraction.", pkg.filename().string());
                ui.note("SKIPPED: no license. Put the game's work.bin next to the .pkg, or enter its zRIF in the launcher.");
                items_failed++;
                items_no_license++;
                pkg_failed = true;
                return;
            }
            // pkg.cpp unpacks up to 45% and decrypts after.
            bool decrypting = false;
            bool ok = install_pkg(pkg, emuenv, zrif,
                [&](float pct) {
                    if (!decrypting && pct >= 45.f) {
                        decrypting = true;
                        ui.step("Decrypting");
                    }
                    ui.progress(static_cast<int>(pct));
                });
            LOG_WARN("install_pkg('{}') returned {}", pkg.filename().string(), ok);

            const std::string &title_id = emuenv.app_info.app_title_id;
            const auto &category = emuenv.app_info.app_category;
            if (ok && !title_id.empty() && category != "theme") {
                const fs::path installed_root = category == "ac"
                    ? emuenv.vita_fs_path / "ux0/addcont" / title_id / emuenv.app_info.app_content_id
                    : emuenv.vita_fs_path / "ux0/app" / title_id;
                const fs::path sfo = installed_root / "sce_sys/param.sfo";
                std::error_code ec;
                if (!fs::is_regular_file(sfo, ec) || ec) {
                    LOG_ERROR("Installer: {} reported success but {} is missing", title_id, sfo.string());
                    ui.note("FAILED: installed content metadata is missing");
                    ok = false;
                }
            }

            // The license was already resolved above, so a failure here is not
            // about the license; say what it is instead of guessing.
            if (ok) {
                ui.note("OK" + (title_id.empty() ? std::string() : ": " + title_id));
                items_ok++;
                const fs::path done = mark_done(pkg);
                if (is_staged(done))
                    to_delete.push_back(done);
            } else {
                ui.note("FAILED (decryption or extraction error - see the log)");
                items_failed++;
                pkg_failed = true;
            }
        } catch (const std::exception &e) {
            LOG_ERROR("install_pkg('{}') threw: {}", pkg.filename().string(), e.what());
            ui.note(std::string("ERROR: ") + e.what());
            items_failed++;
            pkg_failed = true;
        }
    };

    // Archives (.vpk / .zip / .vci) carry their own contents and need no license.
    // One archive can hold several of them - a game plus its patch and DLC - so
    // report each installed content by name rather than as a single bar.
    const auto install_one_archive = [&](const fs::path &archive) {
        // During "Install all", skip base archives already installed from
        // read-only/custom scan folders so they are not extracted on every run.
        if (target.empty() && !is_staged(archive)) {
            const std::string ext_chk = lower(archive.extension().string());
            if (ext_chk != ".vci" && !archive_only_patches(archive)) {
                const ArchiveLook chk = archive_look(archive, emuenv.cfg.sys_lang);
                if (!chk.title_id.empty() && app_already_installed(chk.title_id)) {
                    LOG_INFO("Installer: skipping already-installed external archive '{}' ({})", archive.filename().string(), chk.title_id);
                    return;
                }
            }
        }
        {
            const std::string extension = lower(archive.extension().string());
            ArchiveLook look = extension != ".vci" ? archive_look(archive, emuenv.cfg.sys_lang) : ArchiveLook{};
            std::vector<std::string> icons;
            std::string kind = extension == ".vpk" ? "Homebrew" : "Archive", title = look.title;
#ifdef VITA3K_SWITCH32
            // A custom theme's .zip (or .vpk): a theme, with its name and its own picture.
            switch_themes::ZipTheme theme;
            const std::string theme_icon = VITA3K_SWITCH_SD_DIR "cache/library/" + archive.stem().string() + ".png";
            if ((extension == ".zip" || extension == ".vpk") && look.title_id.empty() && switch_themes::read_zip_theme(archive.string(), theme, look.icon.empty() ? theme_icon : std::string())) {
                kind = "Theme";
                title = theme.title;
                if (theme.icon)
                    look.icon = theme_icon;
            }
#endif
            if (!look.icon.empty())
                icons.push_back(look.icon);
            ui.item(kind, title.empty() ? archive.stem().string() : title,
                look.title_id.empty() ? archive.filename().string() : look.title_id, icons);
            ui.step("Installing");
            const fs::path replaced = look.replaces && !look.title_id.empty() ? emuenv.vita_fs_path / "ux0/app" / look.title_id : fs::path();
            if (const std::string problem = space_problem(emuenv.vita_fs_path, look.bytes, replaced); !problem.empty()) {
                ui.note(problem);
                items_failed++;
                pkg_failed = true;
                return;
            }
        }
        try {
            float content_total = 0.f;
            float content_done = 0.f;
            const auto on_progress = [&](ArchiveContents c) {
                if (c.count)
                    content_total = *c.count;
                if (c.current)
                    content_done = *c.current;
                // Weight the per-content percentage into the archive as a whole so the
                // bar advances across every content instead of restarting each time.
                const float within = c.progress ? *c.progress : 0.f;
                if (content_total > 0.f) {
                    const float base = (content_done > 0.f ? content_done - 1.f : 0.f) / content_total;
                    ui.progress(static_cast<int>((base + (within / 100.f) / content_total) * 100.f));
                } else {
                    ui.progress(static_cast<int>(within));
                }
            };
            // Only the archive knows what it contains, so the overwrite question can
            // only be asked here, once per already-installed content.
            const auto on_reinstall = [&](const std::string &title, const std::string &title_id) {
                return ui.confirm(title + " (" + title_id + ") is already installed.",
                    "Reinstall it", "Keep the installed copy");
            };

            const std::vector<ContentInfo> installed = install_archive(emuenv, archive, on_progress, on_reinstall);
            if (installed.empty()) {
                const auto hint = archive_hint.find(archive.string());
                if (archive_is_vitamin_dump(archive))
                    ui.note(SWITCH_INSTALL_VITAMIN_NOTE);
                else
                    ui.note(hint == archive_hint.end()
                            ? std::string("FAILED (not a readable .vpk/.zip/.vci)")
                            : "FAILED: " + hint->second + ". A game .zip must contain the app folder, a .pkg, or a .vpk.");
                items_failed++;
                pkg_failed = true;
            } else {
                std::size_t ok_count = 0;
                for (const auto &content : installed) {
                    const std::string label = content.title.empty() ? content.title_id : content.title;
                    const std::string suffix = content.category.empty() ? "" : " [" + content.category + "]";
                    bool state = content.state;
                    // The launcher lists a game by finding ux0/app/<id>/sce_sys/param.sfo.
                    // Check the same thing here so "installed" cannot mean an app that
                    // never shows up, and so the log names the path when it does not.
                    const bool is_theme = content.category == "theme";
                    const bool is_app = state && !content.title_id.empty() && !is_theme
                        && content.category != "ac" && !content.category.contains("gp");
                    if (state && is_theme) {
                        // A custom theme goes to ux0/theme/<its id>, its theme.xml at the top.
                        const fs::path xml = emuenv.vita_fs_path / "ux0/theme" / content.content_id / "theme.xml";
                        std::error_code ec;
                        if (!fs::is_regular_file(xml, ec) || ec) {
                            LOG_ERROR("Installer: the theme {} reported success but {} is missing", content.content_id, xml.string());
                            ui.note("FAILED: " + label + " did not land in ux0/theme/" + content.content_id);
                            state = false;
                        }
                    }
                    if (is_app) {
                        const fs::path sfo = emuenv.vita_fs_path / "ux0/app" / content.title_id / "sce_sys" / "param.sfo";
                        std::error_code ec;
                        if (!fs::is_regular_file(sfo, ec) || ec) {
                            LOG_ERROR("Installer: {} reported success but {} is missing",
                                content.title_id, sfo.string());
                            ui.note("FAILED: " + label + " did not land in ux0/app/" + content.title_id);
                            state = false;
                        }
                    }
                    if (state)
                        ui.note("OK: " + label + suffix);
                    else if (content.state == state) {
                        const bool patch_without_app = content.category.contains("gp")
                            && !fs::is_regular_file(emuenv.vita_fs_path / "ux0/app" / content.title_id / "sce_sys" / "param.sfo");
                        ui.note("FAILED: " + label + suffix + (patch_without_app ? " - install the game before its update" : ""));
                    }
                    ok_count += state ? 1 : 0;
                    (state ? items_ok : items_failed)++;
                }
                if (ok_count == installed.size() && lower(archive.extension().string()) == ".vpk") {
                    // An so_loader port's game data goes to ux0:data with it.
                    for (const fs::path &data : port_data_folders(archive, staging_dir)) {
                        const std::string name = data.filename().string();
                        if (move_port_data(emuenv, ui, data)) {
                            ui.note("Its data went to ux0:data/" + name + ".");
                        } else {
                            ui.note("FAILED: could not put its data in ux0:data/" + name);
                            items_failed++;
                            pkg_failed = true;
                        }
                    }
                }
                if (ok_count == installed.size()) {
                    const fs::path own_folder = archive.parent_path();
                    const fs::path done = mark_done(archive);
                    if (is_staged(done))
                        to_delete.push_back(done);
                    // A port's own folder is done with too.
                    if (!is_staging_folder(own_folder) && is_staging_folder(own_folder.parent_path()))
                        mark_installed(own_folder);
                } else {
                    pkg_failed = true;
                }
            }
        } catch (const std::exception &e) {
            LOG_ERROR("install_archive('{}') threw: {}", archive.filename().string(), e.what());
            ui.note(std::string("ERROR: ") + e.what());
            items_failed++;
            pkg_failed = true;
        }
    };

    // Every game of the batch before any update, whatever each came in: an update
    // overlays its installed game, and an update's .pkg was skipped when its game came
    // in a .zip, .vpk or .vci, or as a dumped folder, which were installed later.
    std::vector<fs::path> game_pkgs, update_pkgs, game_archives, update_archives;
    for (const auto &pkg : pkgs)
        (pkg_is_patch(pkg, nullptr) ? update_pkgs : game_pkgs).push_back(pkg);
    for (const auto &archive : archives)
        (archive_only_patches(archive) ? update_archives : game_archives).push_back(archive);
    if (!update_pkgs.empty() || !update_archives.empty())
        LOG_INFO("Installer: {} updates wait for the {} games and folders of this batch", update_pkgs.size() + update_archives.size(),
            game_pkgs.size() + game_archives.size() + base_folders.size() + dump_folders.size());
    for (const auto &pkg : game_pkgs)
        install_package(pkg);
    for (const auto &archive : game_archives)
        install_one_archive(archive);
    // Dumped games' folders (an update in one needs its game first, and a folder
    // puts its own games before its updates).
    for (const auto &folder : dump_folders) {
        if (target.empty() && !is_staging_folder(folder.parent_path())) {
            const fs::path sfo_path = folder / "sce_sys/param.sfo";
            vfs::FileBuffer param;
            sfo::SfoAppInfo info;
            if (fs_utils::read_data(sfo_path, param) && sfo::get_param_info(info, param, emuenv.cfg.sys_lang)
                && !info.app_category.contains("gp") && info.app_category != "ac"
                && app_already_installed(info.app_title_id)) {
                LOG_INFO("Installer: skipping already-installed external dump '{}' ({})", folder.string(), info.app_title_id);
                continue;
            }
        }
        const BundleResult result = install_dump_folders(emuenv, ui, folder);
        if (result.quit)
            break;
        items_ok += result.installed;
        items_failed += result.failed;
        if (!result.problem.empty()) {
            ui.note(result.problem);
            items_failed++;
        } else if (result.failed == 0 && result.installed > 0 && is_staging_folder(folder.parent_path()) && !is_staging_folder(folder)) {
            mark_installed(folder);
        }
    }
    install_extracted_folders(extra_folders);
    for (const auto &pkg : update_pkgs)
        install_package(pkg);
    for (const auto &archive : update_archives)
        install_one_archive(archive);
    std::cout.rdbuf(cout_old);
    if (sevenzip_complete && items_failed == 0) {
        for (const auto &source : sevenzip_sources) {
            const fs::path done = mark_done(source);
            if (is_staged(done))
                to_delete.push_back(done);
        }
    }
    if (items_failed == 0) {
        for (const auto &source : nested_sources) {
            const fs::path done = mark_done(source);
            if (is_staged(done))
                to_delete.push_back(done);
        }
    }
    if (!sevenzip_extractions.empty()) {
        ui.step("Cleaning up extracted files");
        sevenzip_extractions.clear();
    }

    // Once every package succeeded, the license/work.bin sources are redundant (the
    // license was copied into ux0/license). Keep them if anything failed so a retry
    // still has them. Firmware-only runs have no licenses, so this adds nothing.
    if (!pkg_failed)
        for (const auto &lic : copied_licenses)
            if (is_staged(lic))
                to_delete.push_back(lic);

    // Offer to delete the now-redundant source files to reclaim SD space.
    if (!to_delete.empty()) {
        uintmax_t total = 0;
        for (const auto &f : to_delete) {
            std::error_code ec;
            const uintmax_t s = fs::file_size(f, ec);
            if (!ec)
                total += s;
        }
        char szbuf[32];
        if (total >= (1ull << 30))
            std::snprintf(szbuf, sizeof(szbuf), "%.1f GB", static_cast<double>(total) / (1ull << 30));
        else
            std::snprintf(szbuf, sizeof(szbuf), "%.0f MB", static_cast<double>(total) / (1ull << 20));
        const std::string prompt = "Delete " + std::to_string(to_delete.size())
            + " source file(s) (" + szbuf + ") to free space?";
        if (ui.confirm(prompt, "Delete and free space", "Keep the files")) {
            int deleted = 0;
            for (const auto &f : to_delete) {
                std::error_code ec;
                if (fs::remove(f, ec))
                    deleted++;
            }
            ui.note("Deleted " + std::to_string(deleted) + " source file(s).");
        } else {
            ui.note("Kept source files.");
        }
    }

    // A game's own folder goes once nothing of it is left (macOS's "._" files
    // and .DS_Store are not the user's).
    for (const auto &folder : game_folders) {
        std::error_code ec;
        bool left = false;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec)) {
            const std::string fn = it->path().filename().string();
            if (!it->is_regular_file(ec) || !(fn.starts_with("._") || fn == ".DS_Store")) {
                left = true;
                break;
            }
        }
        if (!ec && !left) {
            fs::remove_all(folder, ec);
            LOG_INFO("Installer: removed the emptied folder {}", folder.string());
        }
    }

    // Say what actually happened. Reporting "Done." after a silent failure is how
    // an install that produced nothing still looked like it had worked.
    std::string summary;
    if (items_ok == 0 && items_failed == 0)
        summary = "Nothing to install.";
    else if (items_failed == 0)
        summary = "Done. " + std::to_string(items_ok) + (items_ok == 1 ? " item installed." : " items installed.");
    else if (items_ok == 0)
        summary = "Failed. Nothing was installed - see the log.";
    else
        summary = "Done. " + std::to_string(items_ok) + " installed, "
            + std::to_string(items_failed) + " not.";
    if (items_no_license > 0)
        summary += " " + std::to_string(items_no_license)
            + (items_no_license == 1 ? " needs its own work.bin or zRIF." : " need their own work.bin or zRIF.");
    ui.done(summary);
}

} // namespace

namespace {

// Runs `install` with the installer's surroundings: CPU boost, the application
// cores, and the file the launcher's browser picked (if any).
template <typename Install>
void with_install_setup(s32 preferred_core, Install &&install) {
    const SwitchStayAwake awake;
    // Faster install: enable CPU boost (overclock) for the whole install. FastLoad
    // also throttles the GPU, which is fine here - the install is crypto + SD-IO
    // bound and only paints a tiny progress UI.
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);

    // Keep the work on the application cores (0/1/2) and OFF core 3, which is
    // reserved for the OS on homebrew. mask 0b0111 = cores 0,1,2; a running thread
    // can only occupy one core at a time, but this lets the scheduler pick the
    // least-loaded application core instead of pinning to the system core.
    // Restore affinity before any in-process return to the launcher.
    s32 prev_preferred_core = 0;
    u64 prev_affinity_mask = 0;
    const bool have_prev_mask = R_SUCCEEDED(svcGetThreadCoreMask(&prev_preferred_core, &prev_affinity_mask, CUR_THREAD_HANDLE));
    const Result core_rc = svcSetThreadCoreMask(CUR_THREAD_HANDLE, preferred_core, 0b0111u);
    if (R_FAILED(core_rc))
        LOG_WARN("Installer: could not restrict to cores 0/1/2 (rc=0x{:X}); using default affinity.", core_rc);

    // The launcher's SD file browser writes the picked file's path here; install just
    // that file. Read+consume it (a stale marker must not hijack a later folder
    // install). Absent => install everything in sdmc:/switch/vita3k/install. Read via
    // C stdio so a path containing spaces survives intact (unlike argv parsing).
    fs::path target;
    const char *marker = VITA3K_SWITCH_SD_DIR "install_target.txt";
    if (FILE *mf = std::fopen(marker, "r")) {
        char buf[1024] = { 0 };
        if (std::fgets(buf, sizeof(buf), mf)) {
            std::string line(buf);
            while (!line.empty() && (line.back() == '\n' || line.back() == '\r' || line.back() == ' ' || line.back() == '\t'))
                line.pop_back();
            if (!line.empty())
                target = fs::path(line);
        }
        std::fclose(mf);
        std::remove(marker); // consume so it applies exactly once
        if (!target.empty())
            LOG_WARN("Installer: file browser target = '{}'", target.string());
    }

    install(target);

    // Restore the default clocks so the returning launcher / next game is not left
    // in a throttled-GPU boost state.
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    if (have_prev_mask)
        svcSetThreadCoreMask(CUR_THREAD_HANDLE, prev_preferred_core, prev_affinity_mask);
}

} // namespace

void run_switch_installer(EmuEnvState &emuenv) {
    with_install_setup(0, [&emuenv](const fs::path &target) {
        // Prefer the console-free graphical screen. The emulator has not created its
        // Vulkan surface yet at the --install stage, so the default window's
        // framebuffer is free. If it cannot be created, fall back to the old libnx
        // text console so installation still works.
        GfxUI gfx;
        if (gfx.ok()) {
            // The text console is closed while this screen is up; a .pkg's PFS
            // library prints as it decrypts (run_install logs those lines).
            const SwitchStdioDevices console_output = switch_detach_console_output();
            run_install(emuenv, gfx, target);
            switch_restore_console_output(console_output);
        } else {
            LOG_WARN("Installer: framebuffer unavailable, falling back to text console.");
            ConsoleUI console;
            run_install(emuenv, console, target);
        }
    });
}

void run_switch_installer(EmuEnvState &emuenv, SwitchInstallerUI &ui) {
    // Core 1: the screen draws on the main thread's core.
    with_install_setup(1, [&](const fs::path &target) {
        const SwitchStdioDevices console_output = switch_detach_console_output();
        run_install(emuenv, ui, target);
        switch_restore_console_output(console_output);
    });
}

bool switch_is_install_folder(const std::string &folder) {
    return is_staging_folder(fs::path(folder));
}

std::vector<std::string> switch_install_folders() {
    const fs::path staging(VITA3K_SWITCH_SD_DIR "install");
    std::vector<std::string> folders{ staging.string() };
    std::error_code ec;
    for (fs::directory_iterator it(staging, ec), end; !ec && it != end; it.increment(ec)) {
        std::error_code inner;
        if (it->is_directory(inner) && !it->is_symlink(inner) && is_staging_folder(it->path()))
            folders.push_back(it->path().string());
    }
    return folders;
}

std::vector<std::string> switch_scan_folders() {
    std::vector<std::string> folders = switch_install_folders();
#ifdef VITA3K_SWITCH32
    for (const std::string &custom : switch_storage::resolved_scan_folders()) {
        const fs::path norm = normalize_folder_path(custom);
        const bool dup = std::any_of(folders.begin(), folders.end(),
            [&](const std::string &existing) { return normalize_folder_path(existing) == norm; });
        if (!dup)
            folders.push_back(custom);
    }
#endif
    return folders;
}

void switch_clean_up_installs(const EmuEnvState &emuenv) {
    const auto entries = [](const fs::path &folder) {
        std::vector<fs::directory_entry> found;
        std::error_code ec;
        for (fs::directory_iterator it(folder, ec), end; !ec && it != end; it.increment(ec))
            found.push_back(*it);
        return found;
    };
    const auto is_one_of = [](const std::string &name, std::initializer_list<const char *> ends) {
        return name.starts_with(".") && std::any_of(ends.begin(), ends.end(), [&](const char *end) { return name.ends_with(end); });
    };
    const auto clean = [&](const fs::path &folder) {
        for (const fs::directory_entry &entry : entries(folder)) {
            const std::string name = entry.path().filename().string();
            std::error_code ec;
            std::string game; // whose copy it is, set aside while a new one took its place
            if (is_one_of(name, { ".pkg-backup", ".decrypt-backup" })) {
                game = name.substr(1, name.rfind('.') - 1);
            } else if (name.starts_with(".install-backup-")) {
                vfs::FileBuffer param;
                sfo::SfoAppInfo info;
                if (fs_utils::read_data(entry.path() / "sce_sys/param.sfo", param) && sfo::get_param_info(info, param, emuenv.cfg.sys_lang))
                    game = info.app_title_id;
            } else if (!is_one_of(name, { ".pkg-installing", ".pkg-extracting", ".decrypting", ".copying", "_dec" })) {
                continue;
            }
            if (!game.empty() && !fs::exists(folder / game, ec)) {
                LOG_WARN("Installer: {} is missing, its backup goes back", game);
                fs::rename(entry.path(), folder / game, ec);
                continue;
            }
            LOG_INFO("Installer: removing {}, left by an install that was cut off", entry.path().string());
            fs_utils::remove_path(entry.path(), ec);
        }
    };
    const fs::path ux0 = emuenv.vita_fs_path / "ux0";
    for (const char *kind : { "app", "patch", "theme" })
        clean(ux0 / kind);
    for (const fs::directory_entry &addons : entries(ux0 / "addcont"))
        clean(addons.path());
    for (const std::string &folder : switch_install_folders())
        for (const fs::directory_entry &entry : entries(folder)) {
            const std::string name = entry.path().filename().string();
            std::error_code ec;
            if (name.starts_with(".7z-") || (name.ends_with(".part") && entry.is_regular_file(ec)))
                fs_utils::remove_path(entry.path(), ec);
        }
}

void make_switch_install_folders() {
    std::error_code ec;
    const fs::path staging(VITA3K_SWITCH_SD_DIR "install");
    fs::create_directories(staging, ec);
    // A folder renamed by its case (games/) is that helper already.
    std::vector<std::string> present;
    for (fs::directory_iterator it(staging, ec), end; !ec && it != end; it.increment(ec))
        present.push_back(lower(it->path().filename().string()));
    for (const char *helper : INSTALL_HELPER_FOLDERS) {
        if (std::find(present.begin(), present.end(), lower(helper)) != present.end())
            continue;
        std::error_code made;
        fs::create_directory(staging / helper, made);
        if (made)
            LOG_WARN("Installer: could not make {} ({})", (staging / helper).string(), made.message());
    }
}

std::vector<std::string> switch_port_data_folders(const std::string &vpk_path) {
    std::vector<std::string> names;
    for (const fs::path &folder : port_data_folders(fs::path(vpk_path), fs::path(VITA3K_SWITCH_SD_DIR "install")))
        names.push_back(folder.filename().string());
    return names;
}

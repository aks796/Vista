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

#include "switch_download.h"
#include "switch_roots.h"

#include <util/switch_power.h>

#include <miniz.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/ssl.h>
#include <openssl/x509v3.h>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <thread>

namespace switch_download {

namespace {

struct Url {
    bool tls = true;
    std::string host, path;
    int port = 443;
};

bool parse_url(const std::string &url, Url &out) {
    std::string rest;
    if (url.rfind("https://", 0) == 0) {
        out.tls = true;
        out.port = 443;
        rest = url.substr(8);
    } else if (url.rfind("http://", 0) == 0) {
        out.tls = false;
        out.port = 80;
        rest = url.substr(7);
    } else {
        return false;
    }
    const size_t slash = rest.find('/');
    out.host = rest.substr(0, slash);
    out.path = slash == std::string::npos ? "/" : rest.substr(slash);
    if (const size_t colon = out.host.find(':'); colon != std::string::npos) {
        out.port = std::atoi(out.host.c_str() + colon + 1);
        out.host.resize(colon);
    }
    return !out.host.empty() && out.port > 0;
}

std::string lower(std::string text) {
    std::transform(text.begin(), text.end(), text.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
}

// The open sockets, so cancel_all can cut them: the workers' requests end at once
// when the home screen closes (it waits for them, on a black screen, before Vista
// restarts into a game or after an install).
std::atomic<bool> g_cancelled{ false };
std::mutex g_sockets_mutex;
std::vector<int> g_sockets;

void track_socket(int fd, bool open) {
    const std::lock_guard<std::mutex> lock(g_sockets_mutex);
    if (open)
        g_sockets.push_back(fd);
    else
        g_sockets.erase(std::remove(g_sockets.begin(), g_sockets.end(), fd), g_sockets.end());
}

// 90DNS answers Sony's hosts with 127.0.0.1, so Setup could not download the system
// software. For those two hosts only, a blocked answer is asked of a public resolver
// instead. From NaGaa95's Vita3K-nx (switch-launcher/source/firmware.cpp, as in his
// Dolphin and Cemu ports): one A query over UDP port 53, which the console's DNS
// setting and Atmosphère's DNS redirection do not touch. Every other host keeps the
// console's answer, blocked or not.
bool public_lookup_allowed(const std::string &host) {
    const std::string name = lower(host);
    return name == "dus01.psp2.update.playstation.net" || name == "dus01.psv.update.playstation.net";
}

// Nothing Vista fetches is Nintendo's, and nothing (a redirect included) connects to
// it: any host with a part starting "nintendo" (nintendo.net, nintendowifi.net,
// nintendoswitch.com, nintendo-europe.com...) is refused.
bool nintendo_host(const std::string &host) {
    const std::string name = lower(host);
    for (size_t start = 0; start < name.size();) {
        size_t dot = name.find('.', start);
        if (dot == std::string::npos)
            dot = name.size();
        if (name.compare(start, 8, "nintendo") == 0)
            return true;
        start = dot + 1;
    }
    return false;
}

// Skips a (possibly compressed) DNS name: the offset after it, or 0 when malformed.
size_t dns_skip_name(const uint8_t *packet, size_t size, size_t at) {
    while (at < size) {
        const uint8_t length = packet[at];
        if (length == 0)
            return at + 1;
        if ((length & 0xC0) == 0xC0)
            return at + 2 <= size ? at + 2 : 0;
        at += 1u + length;
    }
    return 0;
}

bool blocked_address(uint32_t address) {
    return address == 0 || (address >> 24) == 127 || (address >> 24) == 0;
}

// One A query to server (dotted IPv4), 3 s timeout: the first usable IPv4 answer
// (host order), or 0.
uint32_t dns_query_a(const char *server, const std::string &host) {
    uint8_t query[512];
    size_t n = 0;
    const auto id = static_cast<uint16_t>(std::chrono::steady_clock::now().time_since_epoch().count());
    const uint8_t header[12] = { static_cast<uint8_t>(id >> 8), static_cast<uint8_t>(id), 0x01, 0x00, 0, 1, 0, 0, 0, 0, 0, 0 }; // recursion desired, one question
    std::memcpy(query, header, sizeof(header));
    n = sizeof(header);
    for (size_t start = 0; start < host.size();) {
        size_t dot = host.find('.', start);
        if (dot == std::string::npos)
            dot = host.size();
        const size_t length = dot - start;
        if (!length || length > 63 || n + length + 6 > sizeof(query))
            return 0;
        query[n++] = static_cast<uint8_t>(length);
        std::memcpy(query + n, host.data() + start, length);
        n += length;
        start = dot + 1;
    }
    const uint8_t tail[5] = { 0, 0, 1, 0, 1 }; // root, type A, class IN
    std::memcpy(query + n, tail, sizeof(tail));
    n += sizeof(tail);

    const int s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s < 0)
        return 0;
    track_socket(s, true);
    timeval timeout{ 3, 0 };
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    sockaddr_in to{};
    to.sin_family = AF_INET;
    to.sin_port = htons(53);
    uint32_t found = 0;
    if (inet_pton(AF_INET, server, &to.sin_addr) == 1
        && sendto(s, query, n, 0, reinterpret_cast<sockaddr *>(&to), sizeof(to)) == static_cast<ssize_t>(n)) {
        uint8_t reply[1024];
        const ssize_t got = recv(s, reply, sizeof(reply), 0);
        if (got >= 12 && reply[0] == query[0] && reply[1] == query[1] && (reply[2] & 0x80) && (reply[3] & 0x0F) == 0) {
            const size_t size = static_cast<size_t>(got);
            const unsigned questions = (reply[4] << 8) | reply[5];
            const unsigned answers = (reply[6] << 8) | reply[7];
            size_t at = 12;
            for (unsigned i = 0; i < questions && at; i++) {
                at = dns_skip_name(reply, size, at);
                at = at && at + 4 <= size ? at + 4 : 0;
            }
            for (unsigned i = 0; i < answers && at && !found; i++) {
                at = dns_skip_name(reply, size, at);
                if (!at || at + 10 > size)
                    break;
                const unsigned type = (reply[at] << 8) | reply[at + 1];
                const unsigned klass = (reply[at + 2] << 8) | reply[at + 3];
                const unsigned length = (reply[at + 8] << 8) | reply[at + 9];
                at += 10;
                if (at + length > size)
                    break;
                if (type == 1 && klass == 1 && length == 4)
                    found = (uint32_t(reply[at]) << 24) | (uint32_t(reply[at + 1]) << 16) | (uint32_t(reply[at + 2]) << 8) | reply[at + 3];
                at += length;
            }
        }
    }
    track_socket(s, false);
    close(s);
    return found && !blocked_address(found) ? found : 0;
}

// Public answers, one query per host while Vista runs.
std::mutex g_public_dns_mutex;
std::map<std::string, uint32_t> g_public_dns;

uint32_t public_lookup(const std::string &host) {
    {
        const std::lock_guard<std::mutex> lock(g_public_dns_mutex);
        if (const auto it = g_public_dns.find(host); it != g_public_dns.end())
            return it->second;
    }
    uint32_t address = 0;
    for (const char *server : { "1.1.1.1", "8.8.8.8" }) {
        if (g_cancelled)
            break;
        address = dns_query_a(server, host);
        if (address)
            break;
    }
    if (address) {
        const std::lock_guard<std::mutex> lock(g_public_dns_mutex);
        g_public_dns[host] = address;
    }
    return address;
}

// One connection: a socket, with TLS over it when the URL asks.
bool trust_roots(SSL_CTX *ctx) {
    X509_STORE *store = SSL_CTX_get_cert_store(ctx);
    BIO *pem = BIO_new_mem_buf(TRUSTED_ROOTS, -1);
    if (!store || !pem)
        return false;
    int added = 0;
    while (X509 *root = PEM_read_bio_X509(pem, nullptr, nullptr, nullptr)) {
        added += X509_STORE_add_cert(store, root);
        X509_free(root);
    }
    BIO_free(pem);
    ERR_clear_error(); // the end of the list reads as an error
    X509_VERIFY_PARAM_set_flags(SSL_CTX_get0_param(ctx), X509_V_FLAG_NO_CHECK_TIME);
    return added > 0;
}

class Connection {
public:
    ~Connection() {
        if (m_ssl) {
            SSL_shutdown(m_ssl);
            SSL_free(m_ssl);
        }
        if (m_ctx)
            SSL_CTX_free(m_ctx);
        if (m_fd >= 0) {
            track_socket(m_fd, false);
            close(m_fd);
        }
    }

    bool open(const Url &url, bool verified, std::string &error) {
        if (g_cancelled) {
            error = "Vista is closing.";
            return false;
        }
        if (nintendo_host(url.host)) {
            error = "Vista does not connect to " + url.host + ".";
            return false;
        }
        addrinfo hints{};
        hints.ai_family = AF_INET;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *found = nullptr;
        const std::string port = std::to_string(url.port);
        std::vector<sockaddr_in> addresses;
        if (getaddrinfo(url.host.c_str(), port.c_str(), &hints, &found) == 0) {
            for (addrinfo *a = found; a; a = a->ai_next) {
                if (a->ai_family != AF_INET || !a->ai_addr)
                    continue;
                const auto &address = *reinterpret_cast<const sockaddr_in *>(a->ai_addr);
                if (!blocked_address(ntohl(address.sin_addr.s_addr)))
                    addresses.push_back(address);
            }
        }
        if (found)
            freeaddrinfo(found);
        if (addresses.empty() && public_lookup_allowed(url.host)) {
            // Not found, or blocked (only loopback or null answers): ask a public resolver.
            if (const uint32_t address = public_lookup(url.host)) {
                sockaddr_in public_address{};
                public_address.sin_family = AF_INET;
                public_address.sin_port = htons(static_cast<uint16_t>(url.port));
                public_address.sin_addr.s_addr = htonl(address);
                addresses.push_back(public_address);
            }
        }
        if (addresses.empty()) {
            error = "Could not find " + url.host + ". Is the console online?";
            return false;
        }
        for (const sockaddr_in &address : addresses) {
            if (m_fd >= 0)
                break;
            const int fd = socket(AF_INET, SOCK_STREAM, 0);
            if (fd < 0)
                continue;
            timeval timeout{ 20, 0 };
            setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
            setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
            track_socket(fd, true);
            if (!g_cancelled && connect(fd, reinterpret_cast<const sockaddr *>(&address), sizeof(address)) == 0) {
                m_fd = fd;
            } else {
                track_socket(fd, false);
                close(fd);
            }
        }
        if (m_fd < 0) {
            error = "Could not connect to " + url.host + ".";
            return false;
        }
        if (!url.tls)
            return true;
        m_ctx = SSL_CTX_new(TLS_client_method());
        if (!m_ctx) {
            error = "TLS is not available.";
            return false;
        }
        SSL_CTX_set_min_proto_version(m_ctx, TLS1_2_VERSION);
        // No CA store on the console: what arrives is checked by its hash, or (verified) the server
        // is, against the few authorities in switch_roots.h. Dates are not: a console's clock may be off.
        if (verified && !trust_roots(m_ctx)) {
            error = "TLS is not available.";
            return false;
        }
        SSL_CTX_set_verify(m_ctx, verified ? SSL_VERIFY_PEER : SSL_VERIFY_NONE, nullptr);
        m_ssl = SSL_new(m_ctx);
        if (!m_ssl) {
            error = "TLS is not available.";
            return false;
        }
        SSL_set_tlsext_host_name(m_ssl, url.host.c_str());
        if (verified && SSL_set1_host(m_ssl, url.host.c_str()) != 1) {
            error = "TLS is not available.";
            return false;
        }
        SSL_set_fd(m_ssl, m_fd);
        if (SSL_connect(m_ssl) != 1) {
            char reason[160] = {};
            ERR_error_string_n(ERR_get_error(), reason, sizeof(reason));
            error = "A secure connection to " + url.host + " failed (" + reason + ").";
            return false;
        }
        return true;
    }

    bool write_all(const std::string &data) {
        size_t sent = 0;
        while (sent < data.size()) {
            const int n = m_ssl ? SSL_write(m_ssl, data.data() + sent, static_cast<int>(data.size() - sent))
                                : static_cast<int>(send(m_fd, data.data() + sent, data.size() - sent, 0));
            if (n <= 0)
                return false;
            sent += static_cast<size_t>(n);
        }
        return true;
    }

    // Some bytes (0 at the end, below 0 on an error).
    int read_some(uint8_t *buffer, size_t size) {
        if (m_ssl) {
            const int n = SSL_read(m_ssl, buffer, static_cast<int>(size));
            if (n > 0)
                return n;
            const int reason = SSL_get_error(m_ssl, n);
            return reason == SSL_ERROR_ZERO_RETURN || reason == SSL_ERROR_SYSCALL ? 0 : -1;
        }
        return static_cast<int>(recv(m_fd, buffer, size, 0));
    }

private:
    int m_fd = -1;
    SSL_CTX *m_ctx = nullptr;
    SSL *m_ssl = nullptr;
};

// Reads the response: its status, headers (lowercase names) and body.
struct Response {
    int status = 0;
    std::vector<std::pair<std::string, std::string>> headers;
    std::string header(const std::string &name) const {
        for (const auto &[key, value] : headers)
            if (key == name)
                return value;
        return {};
    }
};

// Where a streamed body goes as it arrives (false stops the download).
using Sink = std::function<bool(const uint8_t *data, size_t size)>;

// For a file whose connection broke: what is there already, and whether it broke again.
struct Resume {
    uint64_t from = 0;
    bool broke = false;
};

bool get_once(const Url &url, bool verified, const std::vector<std::string> &headers, bool any_status, Response &response,
    std::vector<uint8_t> &body, const Progress &progress, std::string &error, size_t max_bytes, const Sink &sink, Resume &resume) {
    Connection connection;
    resume.broke = true; // (until the server has answered, and when it stops in the middle)
    if (!connection.open(url, verified, error))
        return false;
    std::string request = "GET " + url.path + " HTTP/1.1\r\nHost: " + url.host
        + "\r\nUser-Agent: Vita3K-Switch\r\nAccept: */*\r\nAccept-Encoding: identity\r\nConnection: close\r\n";
    for (const std::string &header : headers)
        request += header + "\r\n";
    if (resume.from)
        request += "Range: bytes=" + std::to_string(resume.from) + "-\r\n";
    request += "\r\n";
    if (!connection.write_all(request)) {
        error = "Could not send the request to " + url.host + ".";
        return false;
    }

    // The head, up to the blank line.
    std::vector<uint8_t> data;
    uint8_t buffer[16384];
    size_t head_end = std::string::npos;
    while (head_end == std::string::npos) {
        const int n = connection.read_some(buffer, sizeof(buffer));
        if (n <= 0) {
            error = "The server closed the connection.";
            return false;
        }
        data.insert(data.end(), buffer, buffer + n);
        const std::string_view seen(reinterpret_cast<const char *>(data.data()), data.size());
        head_end = seen.find("\r\n\r\n");
        if (head_end == std::string::npos && data.size() > 65536) {
            error = "The server's answer was not understood.";
            return false;
        }
    }
    const std::string head(reinterpret_cast<const char *>(data.data()), head_end);
    size_t line_end = head.find("\r\n");
    const std::string status_line = head.substr(0, line_end);
    if (status_line.rfind("HTTP/", 0) != 0 || status_line.size() < 12) {
        error = "The server's answer was not understood.";
        return false;
    }
    response.status = std::atoi(status_line.c_str() + status_line.find(' ') + 1);
    while (line_end != std::string::npos && line_end < head.size()) {
        const size_t start = line_end + 2;
        line_end = head.find("\r\n", start);
        const std::string line = head.substr(start, line_end == std::string::npos ? std::string::npos : line_end - start);
        const size_t colon = line.find(':');
        if (colon == std::string::npos)
            continue;
        std::string value = line.substr(colon + 1);
        value.erase(0, value.find_first_not_of(" \t"));
        response.headers.emplace_back(lower(line.substr(0, colon)), value);
    }
    resume.broke = false;
    if (response.status / 100 == 3)
        return true; // the caller follows Location

    const bool rest = resume.from && response.status == 206
        && response.header("content-range").starts_with("bytes " + std::to_string(resume.from) + "-");
    uint64_t skip = rest ? 0 : resume.from; // a server without ranges sends all of it again
    if (response.status != 200 && !rest && !any_status) {
        error = "The server answered " + std::to_string(response.status) + ".";
        return false;
    }

    // The body: Content-Length, chunks, or to the end.
    std::vector<uint8_t> raw(data.begin() + static_cast<std::ptrdiff_t>(head_end + 4), data.end());
    const bool chunked = lower(response.header("transfer-encoding")).find("chunked") != std::string::npos;
    const std::string length_text = response.header("content-length");
    const uint64_t length = length_text.empty() ? 0 : std::strtoull(length_text.c_str(), nullptr, 10);
    if (length > max_bytes && !sink) {
        error = "The file is bigger than expected.";
        return false;
    }
    // Streamed (a big file): the bytes go to the sink, not into memory.
    const bool streaming = static_cast<bool>(sink);
    if (streaming && (chunked || !length)) {
        error = "The server did not say how big the file is.";
        return false;
    }
    uint64_t received = raw.size();
    const auto keep = [&](const uint8_t *bytes, uint64_t size) {
        const uint64_t known = std::min(skip, size);
        skip -= known;
        if (size == known || sink(bytes + known, static_cast<size_t>(size - known)))
            return true;
        error = "It could not be written to the SD card.";
        return false;
    };
    if (streaming) {
        if (!raw.empty() && !keep(raw.data(), std::min<uint64_t>(raw.size(), length)))
            return false;
        raw.clear();
    } else if (!chunked && length) {
        raw.reserve(length);
    }
    const uint64_t before = rest ? resume.from : 0;
    for (;;) {
        if (progress && !progress(before + received, chunked ? 0 : before + length)) {
            error = "Stopped.";
            return false;
        }
        if (!chunked && length && received >= length)
            break;
        const int n = connection.read_some(buffer, sizeof(buffer));
        if (n < 0) {
            resume.broke = true;
            error = "The download broke off.";
            return false;
        }
        if (n == 0)
            break;
        if (streaming) {
            if (!keep(buffer, std::min<uint64_t>(n, length - received)))
                return false;
        } else {
            raw.insert(raw.end(), buffer, buffer + n);
        }
        received += static_cast<uint64_t>(n);
        if (!streaming && raw.size() > max_bytes + 65536) {
            error = "The file is bigger than expected.";
            return false;
        }
    }
    if (!chunked) {
        if (length && received < length) {
            resume.broke = true;
            error = "The download broke off.";
            return false;
        }
        if (!streaming) {
            if (length)
                raw.resize(length);
            body = std::move(raw);
        }
        return true;
    }
    // Chunks: a hex size line, the data, CRLF; a zero size ends them.
    body.clear();
    size_t at = 0;
    for (;;) {
        const auto *begin = raw.data() + at;
        const auto *end = raw.data() + raw.size();
        static const char line_end[] = "\r\n";
        const auto *crlf = std::search(begin, end, line_end, line_end + 2);
        if (crlf == end) {
            error = "The download broke off.";
            return false;
        }
        // (64-bit and compared by what is left: a huge size from a broken server
        // must not wrap the 32-bit offsets.)
        const uint64_t size = std::strtoull(std::string(begin, crlf).c_str(), nullptr, 16);
        at = static_cast<size_t>(crlf - raw.data()) + 2;
        if (size == 0)
            return true;
        if (size > raw.size() - at || body.size() + size > max_bytes) {
            error = "The download broke off.";
            return false;
        }
        body.insert(body.end(), raw.begin() + static_cast<std::ptrdiff_t>(at), raw.begin() + static_cast<std::ptrdiff_t>(at + size));
        at += static_cast<size_t>(size);
        if (raw.size() - at < 2) {
            error = "The download broke off.";
            return false;
        }
        at += 2;
    }
}

uint32_t u32_at(const uint8_t *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24); }
uint64_t u64_at(const uint8_t *p) { return u32_at(p) | (static_cast<uint64_t>(u32_at(p + 4)) << 32); }

// A SELF's header: its size, where its ELF header and segment table are.
struct SelfHeader {
    uint64_t self_size = 0, elf_off = 0, secinfo_off = 0;
};

bool read_self_header(const uint8_t *data, size_t size, SelfHeader &out) {
    // magic, version, sdk/type, meta_off, then 64-bit fields from 0x10.
    if (size < 0x80 || std::memcmp(data, "SCE\0", 4) != 0)
        return false;
    out.self_size = u64_at(data + 0x10 + 8 * 2); // header_len, elf_size, self_size
    out.elf_off = u64_at(data + 0x10 + 8 * 6);
    out.secinfo_off = u64_at(data + 0x10 + 8 * 9);
    return out.elf_off + 0x34 <= size;
}

} // namespace

bool https_get(const std::string &url, std::vector<uint8_t> &body, const Progress &progress, std::string &error, size_t max_bytes) {
    int status = 0;
    return https_request(url, {}, false, body, status, progress, error, max_bytes);
}

namespace {
bool request(const std::string &url, bool verified, const std::vector<std::string> &headers, bool any_status, std::vector<uint8_t> &body,
    int &status, const Progress &progress, std::string &error, size_t max_bytes, const Sink &sink, Resume &resume);

bool request(const std::string &url, bool verified, const std::vector<std::string> &headers, bool any_status, std::vector<uint8_t> &body,
    int &status, const Progress &progress, std::string &error, size_t max_bytes) {
    Resume resume;
    return request(url, verified, headers, any_status, body, status, progress, error, max_bytes, {}, resume);
}
} // namespace

void cancel_all() {
    g_cancelled = true;
    const std::lock_guard<std::mutex> lock(g_sockets_mutex);
    for (const int fd : g_sockets)
        shutdown(fd, SHUT_RDWR);
}

void allow_all() {
    g_cancelled = false;
}

bool https_request(const std::string &url, const std::vector<std::string> &headers, bool any_status, std::vector<uint8_t> &body,
    int &status, const Progress &progress, std::string &error, size_t max_bytes) {
    return request(url, false, headers, any_status, body, status, progress, error, max_bytes);
}

bool https_get_verified(const std::string &url, std::vector<uint8_t> &body, const Progress &progress, std::string &error, size_t max_bytes) {
    int status = 0;
    return request(url, true, {}, false, body, status, progress, error, max_bytes);
}

bool https_download_file(const std::string &url, const std::string &path, uint64_t expected_size, const std::string &sha256,
    const Progress &progress, std::string &error) {
    const SwitchStayAwake awake;
    const std::string part = path + ".part";
    FILE *file = std::fopen(part.c_str(), "wb");
    if (!file) {
        error = "It could not be written to the SD card.";
        return false;
    }
    std::setvbuf(file, nullptr, _IOFBF, 1024 * 1024); // a write for each TLS record is slow on the SD card
    EVP_MD_CTX *hash = EVP_MD_CTX_new();
    EVP_DigestInit_ex(hash, EVP_sha256(), nullptr);
    uint64_t written = 0, whole = 0;
    const Progress seen = [&](uint64_t done, uint64_t total) {
        whole = total;
        return !progress || progress(done, total);
    };
    const Sink write = [&](const uint8_t *data, size_t size) {
        EVP_DigestUpdate(hash, data, size);
        written += size;
        return std::fwrite(data, 1, size, file) == size;
    };
    bool ok = false;
    for (int tries = 0;;) {
        Resume resume{ written };
        std::vector<uint8_t> unused;
        int status = 0;
        ok = request(url, false, {}, false, unused, status, seen, error, 0, write, resume);
        if (ok || !written || !resume.broke)
            break;
        // The connection broke (Wi-Fi was away for a moment): on from there, with six tries in a row at most.
        tries = written > resume.from ? 1 : tries + 1;
        bool wanted = tries <= 6;
        for (int wait = 0; wanted && wait < tries * 20; wait++) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            wanted = !g_cancelled && seen(written, whole);
        }
        if (!wanted)
            break;
    }
    ok = std::fclose(file) == 0 && ok;
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    EVP_DigestFinal_ex(hash, digest, &digest_size);
    EVP_MD_CTX_free(hash);
    std::string hex;
    char part_hex[3];
    for (unsigned int i = 0; i < digest_size; i++) {
        std::snprintf(part_hex, sizeof(part_hex), "%02x", digest[i]);
        hex += part_hex;
    }
    if (ok && expected_size && written != expected_size) {
        error = "The download is not the expected size.";
        ok = false;
    }
    if (ok && !sha256.empty() && hex != sha256) {
        error = "The download is not the expected file (its checksum differs).";
        ok = false;
    }
    if (ok) {
        std::remove(path.c_str());
        ok = std::rename(part.c_str(), path.c_str()) == 0;
        if (!ok)
            error = "It could not be written to the SD card.";
    }
    if (ok)
        error.clear(); // (of a connection that broke on the way)
    else
        std::remove(part.c_str());
    return ok;
}

namespace {
bool request(const std::string &url, bool verified, const std::vector<std::string> &headers, bool any_status, std::vector<uint8_t> &body,
    int &status, const Progress &progress, std::string &error, size_t max_bytes, const Sink &sink, Resume &resume) {
    std::string current = url;
    for (int hop = 0; hop < 6; hop++) {
        Url parsed;
        if (!parse_url(current, parsed)) {
            error = "Not a web address: " + current;
            return false;
        }
        if (verified && !parsed.tls) {
            error = "The server moved the file to an address that cannot be checked.";
            return false;
        }
        Response response;
        if (!get_once(parsed, verified, headers, any_status, response, body, progress, error, max_bytes, sink, resume))
            return false;
        status = response.status;
        if (response.status / 100 != 3)
            return true;
        std::string next = response.header("location");
        if (next.empty()) {
            error = "The server moved the file without saying where.";
            return false;
        }
        if (next[0] == '/')
            next = std::string(parsed.tls ? "https://" : "http://") + parsed.host + next;
        current = next;
    }
    error = "Too many redirects.";
    return false;
}
} // namespace

std::string sha256_hex(const uint8_t *data, size_t size) {
    unsigned char digest[EVP_MAX_MD_SIZE];
    unsigned int digest_size = 0;
    if (!EVP_Digest(data, size, digest, &digest_size, EVP_sha256(), nullptr))
        return {};
    std::string hex;
    char part[3];
    for (unsigned int i = 0; i < digest_size; i++) {
        std::snprintf(part, sizeof(part), "%02x", digest[i]);
        hex += part;
    }
    return hex;
}

bool extract_shader_compiler(const std::vector<uint8_t> &vpk, std::vector<uint8_t> &module, std::string &error) {
    if (sha256_hex(vpk.data(), vpk.size()) != SHADER_COMPILER_VPK_SHA256) {
        error = "The download is not the expected file (its checksum differs).";
        return false;
    }
    // The tool's eboot.bin, out of the .vpk (a zip).
    mz_zip_archive zip{};
    if (!mz_zip_reader_init_mem(&zip, vpk.data(), vpk.size(), 0)) {
        error = "The download could not be opened.";
        return false;
    }
    size_t eboot_size = 0;
    void *eboot_data = mz_zip_reader_extract_file_to_heap(&zip, "eboot.bin", &eboot_size, 0);
    mz_zip_reader_end(&zip);
    if (!eboot_data) {
        error = "The download has no eboot.bin.";
        return false;
    }
    const std::unique_ptr<void, decltype(&mz_free)> eboot_owner(eboot_data, &mz_free);
    const auto *eboot = static_cast<const uint8_t *>(eboot_data);

    // Its segments, unpacked; the compiler is a whole SELF inside one of them.
    SelfHeader self;
    if (!read_self_header(eboot, eboot_size, self)) {
        error = "The tool's eboot.bin is not a SELF.";
        return false;
    }
    const unsigned phnum = eboot[self.elf_off + 0x2C] | (eboot[self.elf_off + 0x2D] << 8);
    for (unsigned i = 0; i < phnum && i < 16; i++) {
        const uint64_t entry = self.secinfo_off + i * 32ull;
        if (entry + 32 > eboot_size)
            break;
        const uint64_t offset = u64_at(eboot + entry), length = u64_at(eboot + entry + 8);
        const uint64_t compression = u64_at(eboot + entry + 16);
        if (offset + length > eboot_size || length == 0)
            continue;
        std::vector<uint8_t> segment;
        if (compression == 2) {
            size_t out_size = 0;
            void *out = tinfl_decompress_mem_to_heap(eboot + offset, length, &out_size, TINFL_FLAG_PARSE_ZLIB_HEADER);
            if (!out)
                continue;
            segment.assign(static_cast<uint8_t *>(out), static_cast<uint8_t *>(out) + out_size);
            mz_free(out);
        } else {
            segment.assign(eboot + offset, eboot + offset + length);
        }
        for (size_t at = 0; at + 4 <= segment.size(); at++) {
            if (std::memcmp(segment.data() + at, "SCE\0", 4) != 0)
                continue;
            SelfHeader inner;
            if (!read_self_header(segment.data() + at, segment.size() - at, inner) || inner.self_size == 0
                || inner.self_size > segment.size() - at)
                continue;
            if (sha256_hex(segment.data() + at, inner.self_size) == SHADER_COMPILER_SHA256) {
                module.assign(segment.begin() + static_cast<std::ptrdiff_t>(at),
                    segment.begin() + static_cast<std::ptrdiff_t>(at + inner.self_size));
                return true;
            }
        }
    }
    error = "The shader compiler was not found in the download.";
    return false;
}

} // namespace switch_download

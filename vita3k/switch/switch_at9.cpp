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

#include "switch_at9.h"

extern "C" {
#include <libatrac9.h>
}

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#ifdef AT9_STANDALONE_TEST
#define AT9_WARN(...) (std::fprintf(stderr, __VA_ARGS__), std::fputc('\n', stderr))
#else
#include <util/log.h>
#define AT9_WARN(fmt, ...) LOG_WARN("Home music: " fmt, __VA_ARGS__)
#endif

namespace {

uint32_t le32(const uint8_t *p) {
    return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
}

uint16_t le16(const uint8_t *p) {
    return static_cast<uint16_t>(p[0] | (p[1] << 8));
}

class At9Song final : public vfe::MusicSource {
public:
    ~At9Song() override {
        if (m_handle)
            Atrac9ReleaseHandle(m_handle);
    }

    // The file's chunks: fmt (with ATRAC9's settings), fact (its length and the
    // encoder's delay), smpl (its loop) and data.
    bool open(const std::string &path) {
        std::vector<uint8_t> file;
        if (FILE *f = std::fopen(path.c_str(), "rb")) {
            uint8_t buffer[64 * 1024];
            size_t got;
            while ((got = std::fread(buffer, 1, sizeof(buffer), f)) > 0)
                file.insert(file.end(), buffer, buffer + got);
            std::fclose(f);
        } else {
            AT9_WARN("cannot open %s", path.c_str());
            return false;
        }
        if (file.size() < 12 || std::memcmp(file.data(), "RIFF", 4) != 0 || std::memcmp(file.data() + 8, "WAVE", 4) != 0) {
            AT9_WARN("%s is not a RIFF WAVE file", path.c_str());
            return false;
        }
        const uint8_t *config = nullptr;
        bool have_fact = false;
        size_t at = 12;
        while (at + 8 <= file.size()) {
            const uint8_t *chunk = file.data() + at;
            const uint32_t size = le32(chunk + 4);
            const uint8_t *body = chunk + 8;
            if (at + 8 + size > file.size())
                break;
            if (std::memcmp(chunk, "fmt ", 4) == 0 && size >= 48) {
                if (le16(body) != 0xFFFE) {
                    AT9_WARN("%s is not ATRAC9 (format %u)", path.c_str(), le16(body));
                    return false;
                }
                config = body + 44; // after WAVEFORMATEXTENSIBLE: version (4), then the 4 config bytes
            } else if (std::memcmp(chunk, "fact", 4) == 0 && size >= 4) {
                m_total = le32(body);
                m_delay = size >= 12 ? le32(body + 8) : size >= 8 ? le32(body + 4) : 0;
                have_fact = true;
            } else if (std::memcmp(chunk, "smpl", 4) == 0 && size >= 36 + 24 && le32(body + 28) > 0) {
                m_loop_start = le32(body + 36 + 8);
                m_loop_end = static_cast<uint64_t>(le32(body + 36 + 12)) + 1; // the WAV end is inclusive
                m_loop = m_loop_end > m_loop_start;
            } else if (std::memcmp(chunk, "data", 4) == 0) {
                m_data.assign(body, body + size);
            }
            at += 8 + size + (size & 1);
        }
        if (!config || m_data.empty()) {
            AT9_WARN("%s has no ATRAC9 format or no data", path.c_str());
            return false;
        }
        std::memcpy(m_config, config, sizeof(m_config));
        if (!reset_decoder() || Atrac9GetCodecInfo(m_handle, &m_info) != 0 || m_info.channels < 1 || m_info.frameSamples <= 0
            || m_info.framesInSuperframe <= 0 || m_info.superframeSize <= 0 || m_info.samplingRate <= 0) {
            AT9_WARN("%s: LibAtrac9 does not accept its settings", path.c_str());
            return false;
        }
        m_superframe_samples = static_cast<uint64_t>(m_info.frameSamples) * m_info.framesInSuperframe;
        const uint64_t in_file = m_data.size() / m_info.superframeSize * m_superframe_samples;
        if (!have_fact || m_total == 0 || m_total + m_delay > in_file)
            m_total = in_file > m_delay ? in_file - m_delay : 0;
        if (m_loop) {
            m_loop_end = std::min(m_loop_end, m_total);
            m_loop = m_loop_end > m_loop_start;
        }
        m_step = m_info.samplingRate / 48000.0;
        seek(0);
        return m_total > 0;
    }

    int read(float *out, int frames) override {
        if (m_ended)
            return 0;
        if (m_info.samplingRate == 48000) {
            for (int i = 0; i < frames; i++) {
                if (!next_frame(out + i * 2)) {
                    m_ended = true;
                    return i;
                }
            }
            return frames;
        }
        // Other rates, to 48 kHz: straight lines between the song's own samples.
        if (!m_primed) {
            if (!next_frame(m_a) || !next_frame(m_b)) {
                m_ended = true;
                return 0;
            }
            m_primed = true;
        }
        for (int i = 0; i < frames; i++) {
            const float t = static_cast<float>(m_phase);
            out[i * 2] = m_a[0] + (m_b[0] - m_a[0]) * t;
            out[i * 2 + 1] = m_a[1] + (m_b[1] - m_a[1]) * t;
            m_phase += m_step;
            while (m_phase >= 1.0) {
                m_phase -= 1.0;
                m_a[0] = m_b[0];
                m_a[1] = m_b[1];
                if (!next_frame(m_b)) {
                    m_ended = true;
                    return i + 1;
                }
            }
        }
        return frames;
    }

private:
    bool reset_decoder() {
        if (m_handle)
            Atrac9ReleaseHandle(m_handle);
        m_handle = Atrac9GetHandle();
        return m_handle && Atrac9InitDecoder(m_handle, m_config) == 0;
    }

    // To a playable sample (after the encoder's delay). The superframe before
    // it is decoded too and thrown away, so the decoder's overlap is right.
    void seek(uint64_t sample) {
        const uint64_t at = sample + m_delay;
        uint64_t superframe = at / m_superframe_samples;
        if (superframe > 0)
            superframe--;
        reset_decoder();
        m_next_superframe = superframe;
        m_discard = at - superframe * m_superframe_samples;
        m_pcm_pos = m_pcm_frames = 0;
        m_position = sample;
    }

    bool decode_superframe() {
        const size_t size = static_cast<size_t>(m_info.superframeSize);
        const size_t offset = m_next_superframe * size;
        if (offset + size > m_data.size())
            return false;
        const size_t channels = static_cast<size_t>(m_info.channels);
        m_pcm.resize(m_superframe_samples * channels);
        const uint8_t *in = m_data.data() + offset;
        int left = static_cast<int>(size);
        for (int frame = 0; frame < m_info.framesInSuperframe; frame++) {
            int used = 0;
            if (Atrac9Decode(m_handle, in, left, m_pcm.data() + static_cast<size_t>(frame) * m_info.frameSamples * channels, &used) != 0
                || used <= 0 || used > left)
                return false;
            in += used;
            left -= used;
        }
        m_next_superframe++;
        m_pcm_pos = 0;
        m_pcm_frames = m_superframe_samples;
        return true;
    }

    // The song's next sample as stereo, looping where the file says.
    bool next_frame(float *lr) {
        if (m_loop && m_position >= m_loop_end)
            seek(m_loop_start);
        if (m_position >= m_total)
            return false;
        while (m_pcm_pos >= m_pcm_frames || m_discard > 0) {
            if (m_pcm_pos >= m_pcm_frames) {
                if (!decode_superframe())
                    return false;
            } else {
                const uint64_t skip = std::min<uint64_t>(m_discard, m_pcm_frames - m_pcm_pos);
                m_pcm_pos += skip;
                m_discard -= skip;
            }
        }
        const int16_t *s = m_pcm.data() + m_pcm_pos * static_cast<size_t>(m_info.channels);
        lr[0] = s[0] / 32768.f;
        lr[1] = (m_info.channels > 1 ? s[1] : s[0]) / 32768.f;
        m_pcm_pos++;
        m_position++;
        return true;
    }

    std::vector<uint8_t> m_data;
    uint8_t m_config[4]{};
    void *m_handle = nullptr;
    Atrac9CodecInfo m_info{};
    uint64_t m_superframe_samples = 0;
    uint64_t m_total = 0, m_delay = 0; // playable samples, and the encoder's delay before them
    bool m_loop = false;
    uint64_t m_loop_start = 0, m_loop_end = 0; // playable samples, the end exclusive
    size_t m_next_superframe = 0;
    std::vector<int16_t> m_pcm; // the decoded superframe, interleaved
    uint64_t m_pcm_pos = 0, m_pcm_frames = 0;
    uint64_t m_position = 0, m_discard = 0;
    double m_step = 1.0, m_phase = 0.0;
    float m_a[2]{}, m_b[2]{};
    bool m_primed = false, m_ended = false;
};

} // namespace

std::unique_ptr<vfe::MusicSource> switch_open_at9(const std::string &path) {
    auto song = std::make_unique<At9Song>();
    if (!song->open(path))
        return nullptr;
    return song;
}

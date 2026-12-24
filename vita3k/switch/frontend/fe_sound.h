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

// The home screen's sounds: soft water drops and glass chimes to go with the
// bubbles, made here (and kept in sounds.bin, as that takes seconds on the console).

#include "fe_music.h"
#include "fe_stream.h"

#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

namespace vfe {

enum class Sound {
    move, // the focus moves to the next bubble, row, setting or choice
    page, // the bubbles turn to another page
    edge, // there is nothing further that way
    open, // a LiveArea, a settings page or a list of choices opens
    back, // and closes again
    select, // a choice is made
    launch, // a game starts
    notice, // a message comes up
    intro, // the setup's first card: the sun sets, "vita2hos" folds into "vista"
    count
};

class Mixer {
public:
    static constexpr int RATE = 48000;

    // Reads the sounds, or makes them: the first render does it, on the audio
    // thread, so the screen comes up without waiting for them.
    void prepare();
    // Where the made sounds are kept, so the next start reads them instead
    // of making them again (seconds on the console). Before prepare().
    void set_cache_file(const std::string &path) { m_cache_file = path; }
    // The copy made with the app (its assets), read when there is no kept one.
    void set_bundle_file(const std::string &path) { m_bundle_file = path; }
    // Writes the made sounds as a kept copy (the app's own, when it is built).
    bool write_cache(const std::string &path) const { return save_cache(path); }
    // Where the sounds came from and how long that took (once ready).
    const char *source() const { return m_source; }
    float prepare_seconds() const { return m_prepare_seconds; }
    // Sounds play again after fade_out (the in-game menu opens more than once).
    void resume();

    void play(Sound sound, float gain = 1.f);
    // Mixes the playing sounds into `frames` stereo frames (interleaved
    // 16-bit). Called from the audio thread.
    void render(int16_t *out, int frames);
    // The sound fades out over a few milliseconds from the next render on.
    void fade_out();
    // The home screen's music (fe_music.h): fades in, or out, from the next render.
    void set_music(bool on) { m_music_on = on; }
    // The Store's own music in place of the home screen's, crossfading.
    void set_store(bool on) { m_store_on = on; }
    // The player's own songs for the home screen (0) or the Store (1), in place
    // of the music made for it.
    void set_playlist(int place, std::unique_ptr<Playlist> playlist);
    // The sounds are made (play() before then plays nothing).
    bool ready() const { return m_ready; }

    // The sound's samples (stereo, interleaved), to write it out as a file
    // (after prepare).
    const std::vector<float> &samples(Sound sound) const { return m_sounds[static_cast<int>(sound)]; }
    static const char *name(Sound sound);

private:
    struct Voice {
        int sound = 0;
        size_t frame = 0;
        float gain = 1.f;
    };
    std::vector<float> m_sounds[static_cast<int>(Sound::count)];
    std::vector<Voice> m_voices;
    AmbientMusic m_music{ RATE };
    StoreMusic m_store_music{ RATE };
    std::atomic<bool> m_music_on{ false }, m_store_on{ false };
    float m_music_gain = 0.f;
    float m_store_mix = 0.f; // 0 the home screen's, 1 the Store's
    std::unique_ptr<Playlist> m_playlists[2];
    std::mutex m_mutex;
    float m_master = 1.f;
    bool m_fading = false;
    std::atomic<bool> m_ready{ false };
    std::once_flag m_prepared;
    std::string m_cache_file, m_bundle_file;
    const char *m_source = "";
    float m_prepare_seconds = 0.f;
    bool load_cache(const std::string &path);
    bool save_cache(const std::string &path) const;
};

// A 16-bit stereo WAV file of a sound, for listening to it on a computer.
bool write_wav(const std::string &path, const std::vector<float> &stereo, int rate);

} // namespace vfe

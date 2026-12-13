// Low-latency PCM audio player on Android using AAudio (dynamically loaded on API 26+).
#pragma once

#include <atomic>
#include <cstdint>
#include <mutex>
#include <vector>

#include "dm/protocol.h"

namespace dm {

class AudioPlayer {
public:
    AudioPlayer() = default;
    ~AudioPlayer();

    AudioPlayer(const AudioPlayer&) = delete;
    AudioPlayer& operator=(const AudioPlayer&) = delete;

    // Configures and starts playback for `cfg`. Returns false if AAudio is unavailable (API < 26)
    // or couldn't open; in that case the caller may fall back to Java AudioTrack.
    bool configure(const proto::AudioConfig& cfg);
    void enqueue(const uint8_t* pcm, size_t bytes);
    void set_muted(bool muted);
    void release();
    bool active() const { return stream_ != nullptr; }

    // Called from AAudio's real-time audio thread.
    int32_t pull_audio(void* audio_data, int32_t num_frames);

private:
    bool load_aaudio();

    struct Api;
    Api* api_ = nullptr;
    void* lib_ = nullptr;
    void* stream_ = nullptr;

    uint32_t sample_rate_ = 48000;
    uint8_t channels_ = 2;
    std::atomic<bool> muted_{false};

    std::mutex mu_;
    std::vector<int16_t> ring_;
    size_t head_ = 0;
    size_t tail_ = 0;
    size_t count_ = 0;
    bool primed_ = false;
};

}  // namespace dm

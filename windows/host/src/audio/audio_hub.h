// System/virtual speaker audio capture via WASAPI loopback, shared across connected sessions.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/win.h"
#include "dm/protocol.h"

namespace dm {

enum class AudioMode { Virtual, Default, Off };

const char* audio_mode_name(AudioMode m);
AudioMode audio_mode_from_name(const std::string& s);

struct AudioEndpointInfo {
    std::string id;
    std::string name;
    bool is_virtual = false;
    bool is_default = false;
};

struct AudioStatus {
    AudioMode mode = AudioMode::Virtual;
    std::string endpoint_id;
    std::string endpoint_name;
    bool streaming = false;
    bool virtual_available = false;
    bool auto_switch = false;
};

// Enumerates active Windows audio playback endpoints (safe to call from any thread).
std::vector<AudioEndpointInfo> list_audio_endpoints();

// Pure helpers (exposed for unit tests).
namespace audio_detail {
// Converts interleaved IEEE float32 samples in [-1, 1] to signed 16-bit LE PCM.
void float_to_s16(const float* src, int16_t* dst, size_t sample_count);
// Resamples/remixes interleaved stereo/mono/multichannel PCM (float32 or s16) to 48 kHz stereo s16.
void convert_to_48k_stereo_s16(const uint8_t* src, size_t frames, uint32_t src_rate, uint16_t src_channels,
                               bool src_is_float, std::vector<int16_t>& out_stereo);
// True if all samples in the frame are near-zero silence.
bool is_silent_s16(const int16_t* samples, size_t sample_count);
// True if the endpoint metadata matches a known virtual speaker device.
bool is_virtual_audio_device(const std::string& friendly, const std::string& desc, const std::string& iface_name);
}  // namespace audio_detail

class AudioHub {
public:
    using FrameCallback = std::function<void(uint64_t timestamp_us, const std::vector<uint8_t>& pcm)>;
    using ConfigCallback = std::function<void(const proto::AudioConfig& cfg)>;

    AudioHub();
    ~AudioHub();

    AudioHub(const AudioHub&) = delete;
    AudioHub& operator=(const AudioHub&) = delete;

    void set_config(AudioMode mode, std::string endpoint_id = {}, bool auto_switch_default = false);
    AudioStatus status() const;

    // Registers a consumer (e.g. a connected Session). Starts capture when the first consumer joins
    // and mode != Off; stops capture when the last consumer leaves.
    uint64_t subscribe(FrameCallback on_frame, ConfigCallback on_config);
    void unsubscribe(uint64_t sub_id);

private:
    struct Consumer {
        FrameCallback on_frame;
        ConfigCallback on_config;
    };

    void ensure_thread_locked();
    void stop_thread();
    void run();
    void broadcast_config(const proto::AudioConfig& cfg);
    void broadcast_frame(uint64_t timestamp_us, const std::vector<uint8_t>& pcm);

    mutable std::mutex mu_;
    std::condition_variable cv_;
    AudioMode mode_ = AudioMode::Virtual;
    std::string endpoint_id_;
    std::string active_endpoint_name_;
    bool streaming_ = false;
    bool auto_switch_ = false;
    bool config_dirty_ = false;
    bool running_ = false;
    std::thread thread_;
    UniqueHandle wake_event_;

    std::mutex sub_mu_;
    std::map<uint64_t, Consumer> consumers_;
    uint64_t next_sub_id_ = 1;
};

}  // namespace dm

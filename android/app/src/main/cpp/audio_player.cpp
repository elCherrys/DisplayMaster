#include "audio_player.h"

#include <android/log.h>
#include <dlfcn.h>

#include <algorithm>
#include <cstring>

#define LOG_TAG "DMAudio"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

namespace dm {
namespace {

using aaudio_result_t = int32_t;
using aaudio_data_callback_result_t = int32_t;
struct AAudioStream;
struct AAudioStreamBuilder;

constexpr aaudio_result_t AAUDIO_OK = 0;
constexpr int32_t AAUDIO_FORMAT_PCM_I16 = 1;
constexpr int32_t AAUDIO_SHARING_MODE_SHARED = 1;
constexpr int32_t AAUDIO_PERFORMANCE_MODE_LOW_LATENCY = 12;
constexpr int32_t AAUDIO_USAGE_MEDIA = 1;
constexpr int32_t AAUDIO_CONTENT_TYPE_MUSIC = 2;
constexpr aaudio_data_callback_result_t AAUDIO_CALLBACK_RESULT_CONTINUE = 0;

using DataCallback = aaudio_data_callback_result_t (*)(AAudioStream*, void*, void*, int32_t);
using ErrorCallback = void (*)(AAudioStream*, void*, aaudio_result_t);

aaudio_data_callback_result_t on_audio_data(AAudioStream*, void* user_data, void* audio_data, int32_t num_frames) {
    return static_cast<AudioPlayer*>(user_data)->pull_audio(audio_data, num_frames);
}

}  // namespace

struct AudioPlayer::Api {
    aaudio_result_t (*create_builder)(AAudioStreamBuilder**) = nullptr;
    void (*set_sample_rate)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_channel_count)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_format)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_sharing_mode)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_performance_mode)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_usage)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_content_type)(AAudioStreamBuilder*, int32_t) = nullptr;
    void (*set_data_callback)(AAudioStreamBuilder*, DataCallback, void*) = nullptr;
    void (*set_error_callback)(AAudioStreamBuilder*, ErrorCallback, void*) = nullptr;
    aaudio_result_t (*open_stream)(AAudioStreamBuilder*, AAudioStream**) = nullptr;
    aaudio_result_t (*delete_builder)(AAudioStreamBuilder*) = nullptr;
    aaudio_result_t (*request_start)(AAudioStream*) = nullptr;
    aaudio_result_t (*request_stop)(AAudioStream*) = nullptr;
    aaudio_result_t (*close_stream)(AAudioStream*) = nullptr;
};

bool AudioPlayer::load_aaudio() {
    if (api_) return true;
    lib_ = dlopen("libaaudio.so", RTLD_NOW);
    if (!lib_) return false;
    auto* a = new Api();
    auto sym = [&](const char* name, auto& fn) {
        fn = reinterpret_cast<std::remove_reference_t<decltype(fn)>>(dlsym(lib_, name));
        return fn != nullptr;
    };
    const bool ok =
        sym("AAudio_createStreamBuilder", a->create_builder) &&
        sym("AAudioStreamBuilder_setSampleRate", a->set_sample_rate) &&
        sym("AAudioStreamBuilder_setChannelCount", a->set_channel_count) &&
        sym("AAudioStreamBuilder_setFormat", a->set_format) &&
        sym("AAudioStreamBuilder_setSharingMode", a->set_sharing_mode) &&
        sym("AAudioStreamBuilder_setPerformanceMode", a->set_performance_mode) &&
        sym("AAudioStreamBuilder_openStream", a->open_stream) &&
        sym("AAudioStreamBuilder_delete", a->delete_builder) &&
        sym("AAudioStreamBuilder_setDataCallback", a->set_data_callback) &&
        sym("AAudioStream_requestStart", a->request_start) &&
        sym("AAudioStream_requestStop", a->request_stop) &&
        sym("AAudioStream_close", a->close_stream);
    // Optional on older API 26/28 devices.
    sym("AAudioStreamBuilder_setUsage", a->set_usage);
    sym("AAudioStreamBuilder_setContentType", a->set_content_type);
    sym("AAudioStreamBuilder_setErrorCallback", a->set_error_callback);
    if (!ok) {
        delete a;
        dlclose(lib_);
        lib_ = nullptr;
        return false;
    }
    api_ = a;
    return true;
}

bool AudioPlayer::configure(const proto::AudioConfig& cfg) {
    release();
    if (!cfg.active || !cfg.sample_rate || (cfg.channels != 1 && cfg.channels != 2) || cfg.bits_per_sample != 16) {
        return true;
    }
    if (!load_aaudio()) return false;

    sample_rate_ = cfg.sample_rate;
    channels_ = cfg.channels;
    {
        std::lock_guard lock(mu_);
        // 120 ms ring buffer; prevents unbounded latency buildup on bursts.
        const size_t cap_samples = (sample_rate_ * channels_ * 120) / 1000;
        ring_.assign(cap_samples, 0);
        head_ = tail_ = count_ = 0;
        primed_ = false;
    }

    AAudioStreamBuilder* builder = nullptr;
    if (api_->create_builder(&builder) != AAUDIO_OK || !builder) return false;
    api_->set_sample_rate(builder, static_cast<int32_t>(sample_rate_));
    api_->set_channel_count(builder, channels_);
    api_->set_format(builder, AAUDIO_FORMAT_PCM_I16);
    api_->set_sharing_mode(builder, AAUDIO_SHARING_MODE_SHARED);
    api_->set_performance_mode(builder, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
    if (api_->set_usage) api_->set_usage(builder, AAUDIO_USAGE_MEDIA);
    if (api_->set_content_type) api_->set_content_type(builder, AAUDIO_CONTENT_TYPE_MUSIC);
    api_->set_data_callback(builder, on_audio_data, this);

    AAudioStream* stream = nullptr;
    const aaudio_result_t open_rc = api_->open_stream(builder, &stream);
    api_->delete_builder(builder);
    if (open_rc != AAUDIO_OK || !stream) {
        LOGW("AAudioStreamBuilder_openStream failed: %d", open_rc);
        return false;
    }
    if (api_->request_start(stream) != AAUDIO_OK) {
        api_->close_stream(stream);
        return false;
    }
    stream_ = stream;
    LOGI("AAudio started: %u Hz, %uch", sample_rate_, channels_);
    return true;
}

void AudioPlayer::enqueue(const uint8_t* pcm, size_t bytes) {
    if (!stream_ || !pcm || bytes < sizeof(int16_t) || muted_) return;
    const size_t samples = bytes / sizeof(int16_t);
    const auto* src = reinterpret_cast<const int16_t*>(pcm);

    std::lock_guard lock(mu_);
    if (ring_.empty()) return;
    const size_t cap = ring_.size();
    // Keep latency bounded: if incoming samples would overflow, drop oldest samples.
    if (samples >= cap) {
        const size_t skip = samples - cap;
        src += skip;
        const size_t take = cap;
        std::copy(src, src + take, ring_.begin());
        head_ = 0;
        tail_ = 0;
        count_ = cap;
        primed_ = true;
        return;
    }
    if (count_ + samples > cap) {
        const size_t drop = (count_ + samples) - cap;
        head_ = (head_ + drop) % cap;
        count_ -= drop;
    }
    const size_t first = std::min(samples, cap - tail_);
    std::copy(src, src + first, ring_.begin() + static_cast<ptrdiff_t>(tail_));
    if (first < samples) {
        std::copy(src + first, src + samples, ring_.begin());
    }
    tail_ = (tail_ + samples) % cap;
    count_ += samples;

    const size_t prime_threshold = (sample_rate_ * channels_ * 20) / 1000;  // 20 ms
    if (!primed_ && count_ >= prime_threshold) primed_ = true;
}

int32_t AudioPlayer::pull_audio(void* audio_data, int32_t num_frames) {
    auto* dst = static_cast<int16_t*>(audio_data);
    const size_t need = static_cast<size_t>(num_frames) * channels_;
    if (muted_) {
        std::fill_n(dst, need, int16_t{0});
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }

    std::lock_guard lock(mu_);
    if (!primed_ || count_ == 0 || ring_.empty()) {
        primed_ = false;
        std::fill_n(dst, need, int16_t{0});
        return AAUDIO_CALLBACK_RESULT_CONTINUE;
    }
    const size_t take = std::min(need, count_);
    const size_t cap = ring_.size();
    const size_t first = std::min(take, cap - head_);
    std::copy_n(ring_.begin() + static_cast<ptrdiff_t>(head_), first, dst);
    if (first < take) {
        std::copy_n(ring_.begin(), take - first, dst + first);
    }
    head_ = (head_ + take) % cap;
    count_ -= take;
    if (take < need) {
        std::fill(dst + take, dst + need, int16_t{0});
        primed_ = false;
    }
    return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void AudioPlayer::set_muted(bool muted) {
    muted_ = muted;
    if (muted) {
        std::lock_guard lock(mu_);
        head_ = tail_ = count_ = 0;
        primed_ = false;
    }
}

AudioPlayer::~AudioPlayer() {
    release();
    delete api_;
    api_ = nullptr;
    if (lib_) {
        dlclose(lib_);
        lib_ = nullptr;
    }
}

void AudioPlayer::release() {
    if (stream_ && api_) {
        auto* s = static_cast<AAudioStream*>(stream_);
        api_->request_stop(s);
        api_->close_stream(s);
        stream_ = nullptr;
    }
    std::lock_guard lock(mu_);
    ring_.clear();
    head_ = tail_ = count_ = 0;
    primed_ = false;
}

}  // namespace dm

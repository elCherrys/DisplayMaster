#include "audio/audio_hub.h"

#include <initguid.h>
#include <propkeydef.h>
#include <audioclient.h>
#include <ksmedia.h>
#include <mmdeviceapi.h>
#include <propsys.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstring>

#include "core/log.h"

#ifndef AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM
#define AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM 0x80000000u
#endif
#ifndef AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY
#define AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY 0x08000000u
#endif

namespace dm {

const char* audio_mode_name(AudioMode m) {
    switch (m) {
        case AudioMode::Virtual: return "virtual";
        case AudioMode::Default: return "default";
        case AudioMode::Off: return "off";
    }
    return "virtual";
}

AudioMode audio_mode_from_name(const std::string& s) {
    if (s == "default") return AudioMode::Default;
    if (s == "off") return AudioMode::Off;
    return AudioMode::Virtual;  // includes legacy "auto" -> never silently mirror PC speakers
}

namespace audio_detail {

void float_to_s16(const float* src, int16_t* dst, size_t sample_count) {
    for (size_t i = 0; i < sample_count; ++i) {
        const float clamped = std::clamp(src[i], -1.0f, 1.0f);
        dst[i] = static_cast<int16_t>(std::lrintf(clamped * 32767.0f));
    }
}

void convert_to_48k_stereo_s16(const uint8_t* src, size_t frames, uint32_t src_rate, uint16_t src_channels,
                               bool src_is_float, std::vector<int16_t>& out_stereo) {
    out_stereo.clear();
    if (!frames || !src_rate || !src_channels) return;

    constexpr uint32_t kDstRate = 48000;
    auto read_sample = [&](size_t frame, uint16_t ch) -> float {
        const size_t idx = frame * src_channels + ch;
        if (src_is_float) return reinterpret_cast<const float*>(src)[idx];
        return static_cast<float>(reinterpret_cast<const int16_t*>(src)[idx]) / 32768.0f;
    };

    auto read_stereo = [&](size_t frame, float& l, float& r) {
        if (src_channels == 1) {
            l = r = read_sample(frame, 0);
        } else {
            l = read_sample(frame, 0);
            r = read_sample(frame, 1);
        }
    };

    if (src_rate == kDstRate && !src_is_float && src_channels == 2) {
        const auto* s16 = reinterpret_cast<const int16_t*>(src);
        out_stereo.assign(s16, s16 + frames * 2);
        return;
    }

    const size_t out_frames =
        src_rate == kDstRate ? frames : std::max<size_t>(1, (frames * kDstRate + src_rate / 2) / src_rate);
    out_stereo.resize(out_frames * 2);
    const double step = static_cast<double>(src_rate) / static_cast<double>(kDstRate);
    for (size_t i = 0; i < out_frames; ++i) {
        const double pos = src_rate == kDstRate ? static_cast<double>(i) : i * step;
        const size_t i0 = std::min<size_t>(static_cast<size_t>(pos), frames - 1);
        const size_t i1 = std::min<size_t>(i0 + 1, frames - 1);
        const float frac = static_cast<float>(pos - static_cast<double>(i0));
        float l0 = 0, r0 = 0, l1 = 0, r1 = 0;
        read_stereo(i0, l0, r0);
        read_stereo(i1, l1, r1);
        const float l = std::clamp(l0 + (l1 - l0) * frac, -1.0f, 1.0f);
        const float r = std::clamp(r0 + (r1 - r0) * frac, -1.0f, 1.0f);
        out_stereo[i * 2] = static_cast<int16_t>(std::lrintf(l * 32767.0f));
        out_stereo[i * 2 + 1] = static_cast<int16_t>(std::lrintf(r * 32767.0f));
    }
}

bool is_silent_s16(const int16_t* samples, size_t sample_count) {
    for (size_t i = 0; i < sample_count; ++i) {
        if (samples[i] > 2 || samples[i] < -2) return false;
    }
    return true;
}

bool is_virtual_audio_device(const std::string& friendly, const std::string& desc, const std::string& iface_name) {
    auto lower_ascii_local = [](std::string s) {
        std::transform(s.begin(), s.end(), s.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        return s;
    };
    for (const auto* s : {&friendly, &desc, &iface_name}) {
        const auto l = lower_ascii_local(*s);
        if (l.find("virtual audio driver") != std::string::npos || l.find("vb-audio") != std::string::npos ||
            l.find("cable input") != std::string::npos || l.find("steam streaming speakers") != std::string::npos ||
            l.find("voicemeeter") != std::string::npos) {
            return true;
        }
    }
    return false;
}

}  // namespace audio_detail

namespace {

constexpr uint32_t kTargetRate = 48000;
constexpr uint8_t kTargetChannels = 2;
constexpr uint8_t kTargetBits = 16;
constexpr size_t kChunkFrames = 480;  // 10 ms at 48 kHz
constexpr size_t kChunkBytes = kChunkFrames * kTargetChannels * sizeof(int16_t);
constexpr int kSilentChunksBeforeIdle = 15;  // ~150 ms tail before pausing silent frames

std::string lower_ascii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

class ComInit {
public:
    ComInit() {
        const HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        owns_ = SUCCEEDED(hr);
    }
    ~ComInit() {
        if (owns_) CoUninitialize();
    }

private:
    bool owns_ = false;
};

// Undocumented COM interface used by Windows Sound Control Panel & EarTrumpet to switch the
// default playback device while a virtual display/speaker session is active.
DEFINE_GUID(CLSID_CPolicyConfigClient, 0x870af99c, 0x171d, 0x4f9e, 0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9);
DEFINE_GUID(IID_IPolicyConfig, 0xf8679f50, 0x850a, 0x41cf, 0x9c, 0x72, 0x43, 0x0f, 0x29, 0x02, 0x90, 0xc8);

MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, bool, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, bool, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR wszDeviceId, ERole eRole) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, bool) = 0;
};

bool set_default_playback_endpoint(const std::string& device_id) {
    if (device_id.empty()) return false;
    ComPtr<IPolicyConfig> cfg;
    if (FAILED(CoCreateInstance(CLSID_CPolicyConfigClient, nullptr, CLSCTX_INPROC_SERVER, IID_IPolicyConfig,
                                reinterpret_cast<void**>(cfg.GetAddressOf())))) {
        return false;
    }
    const std::wstring w = to_wide(device_id);
    const HRESULT hr0 = cfg->SetDefaultEndpoint(w.c_str(), eConsole);
    const HRESULT hr1 = cfg->SetDefaultEndpoint(w.c_str(), eMultimedia);
    const HRESULT hr2 = cfg->SetDefaultEndpoint(w.c_str(), eCommunications);
    return SUCCEEDED(hr0) && SUCCEEDED(hr1) && SUCCEEDED(hr2);
}

std::string default_playback_endpoint_id(IMMDeviceEnumerator* enumerator) {
    if (!enumerator) return {};
    ComPtr<IMMDevice> def_dev;
    if (FAILED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def_dev)) || !def_dev) return {};
    LPWSTR wid = nullptr;
    if (FAILED(def_dev->GetId(&wid)) || !wid) return {};
    std::string id = to_utf8(wid);
    CoTaskMemFree(wid);
    return id;
}

std::string prop_string(IPropertyStore* props, const PROPERTYKEY& key) {
    if (!props) return {};
    PROPVARIANT pv;
    PropVariantInit(&pv);
    std::string out;
    if (SUCCEEDED(props->GetValue(key, &pv)) && pv.vt == VT_LPWSTR && pv.pwszVal) out = to_utf8(pv.pwszVal);
    PropVariantClear(&pv);
    return out;
}

bool is_virtual_audio_device(const std::string& friendly, const std::string& desc, const std::string& iface_name) {
    for (const auto* s : {&friendly, &desc, &iface_name}) {
        const auto l = lower_ascii(*s);
        if (l.find("virtual audio driver") != std::string::npos) return true;
    }
    return false;
}

std::string device_id_utf8(IMMDevice* dev) {
    if (!dev) return {};
    LPWSTR wid = nullptr;
    if (FAILED(dev->GetId(&wid)) || !wid) return {};
    std::string id = to_utf8(wid);
    CoTaskMemFree(wid);
    return id;
}

std::vector<AudioEndpointInfo> enumerate_endpoints_com(IMMDeviceEnumerator* enumerator) {
    std::vector<AudioEndpointInfo> out;
    if (!enumerator) return out;

    std::string default_id;
    ComPtr<IMMDevice> def_dev;
    if (SUCCEEDED(enumerator->GetDefaultAudioEndpoint(eRender, eConsole, &def_dev)))
        default_id = device_id_utf8(def_dev.Get());

    ComPtr<IMMDeviceCollection> col;
    if (FAILED(enumerator->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return out;
    UINT count = 0;
    if (FAILED(col->GetCount(&count))) return out;
    for (UINT i = 0; i < count; ++i) {
        ComPtr<IMMDevice> dev;
        if (FAILED(col->Item(i, &dev))) continue;
        AudioEndpointInfo info;
        info.id = device_id_utf8(dev.Get());
        info.is_default = !default_id.empty() && info.id == default_id;
        ComPtr<IPropertyStore> props;
        if (SUCCEEDED(dev->OpenPropertyStore(STGM_READ, &props))) {
            const std::string friendly = prop_string(props.Get(), PKEY_Device_FriendlyName);
            const std::string desc = prop_string(props.Get(), PKEY_Device_DeviceDesc);
            const std::string iface_name = prop_string(props.Get(), PKEY_DeviceInterface_FriendlyName);
            info.name = friendly.empty() ? desc : friendly;
            info.is_virtual = audio_detail::is_virtual_audio_device(friendly, desc, iface_name);
        }
        if (info.name.empty()) info.name = info.id;
        out.push_back(std::move(info));
    }
    return out;
}

class DeviceNotifier final : public IMMNotificationClient {
public:
    explicit DeviceNotifier(HANDLE wake_event) : wake_event_(wake_event) {}

    bool take_changed() { return changed_.exchange(false); }

    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const ULONG n = --refs_;
        if (n == 0) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** ppv) override {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override {
        changed_ = true;
        SetEvent(wake_event_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override {
        changed_ = true;
        SetEvent(wake_event_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override {
        changed_ = true;
        SetEvent(wake_event_);
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow flow, ERole role, LPCWSTR) override {
        if (flow == eRender && role == eConsole) {
            changed_ = true;
            SetEvent(wake_event_);
        }
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    ~DeviceNotifier() = default;
    std::atomic<ULONG> refs_{1};
    std::atomic<bool> changed_{false};
    HANDLE wake_event_;
};

bool is_float_format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_IEEE_FLOAT) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ex->SubFormat, KSDATAFORMAT_SUBTYPE_IEEE_FLOAT);
    }
    return false;
}

bool is_pcm16_format(const WAVEFORMATEX* wf) {
    if (!wf) return false;
    if (wf->wFormatTag == WAVE_FORMAT_PCM && wf->wBitsPerSample == 16) return true;
    if (wf->wFormatTag == WAVE_FORMAT_EXTENSIBLE && wf->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
        const auto* ex = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(wf);
        return IsEqualGUID(ex->SubFormat, KSDATAFORMAT_SUBTYPE_PCM) && wf->wBitsPerSample == 16;
    }
    return false;
}

ComPtr<IMMDevice> pick_endpoint(IMMDeviceEnumerator* enumerator, AudioMode mode, const std::string& preferred_id,
                                std::string& out_name) {
    out_name.clear();
    if (!enumerator || mode == AudioMode::Off) return nullptr;

    const auto endpoints = enumerate_endpoints_com(enumerator);
    std::string chosen_id;

    if (!preferred_id.empty()) {
        for (const auto& ep : endpoints) {
            if (ep.id == preferred_id) {
                chosen_id = ep.id;
                out_name = ep.name;
                break;
            }
        }
    }
    if (chosen_id.empty() && mode == AudioMode::Virtual) {
        for (const auto& ep : endpoints) {
            if (ep.is_virtual) {
                chosen_id = ep.id;
                out_name = ep.name;
                break;
            }
        }
    }
    if (chosen_id.empty() && mode == AudioMode::Default) {
        for (const auto& ep : endpoints) {
            if (ep.is_default) {
                chosen_id = ep.id;
                out_name = ep.name;
                break;
            }
        }
    }
    if (chosen_id.empty()) return nullptr;

    ComPtr<IMMDevice> dev;
    if (FAILED(enumerator->GetDevice(to_wide(chosen_id).c_str(), &dev))) {
        out_name.clear();
        return nullptr;
    }
    return dev;
}

}  // namespace

std::vector<AudioEndpointInfo> list_audio_endpoints() {
    ComInit com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator))))
        return {};
    return enumerate_endpoints_com(enumerator.Get());
}

AudioHub::AudioHub() : wake_event_(CreateEventW(nullptr, FALSE, FALSE, nullptr)) {}

AudioHub::~AudioHub() {
    stop_thread();
}

void AudioHub::set_config(AudioMode mode, std::string endpoint_id, bool auto_switch_default) {
    {
        std::lock_guard lock(mu_);
        if (mode_ == mode && endpoint_id_ == endpoint_id && auto_switch_ == auto_switch_default) return;
        mode_ = mode;
        endpoint_id_ = std::move(endpoint_id);
        auto_switch_ = auto_switch_default;
        config_dirty_ = true;
    }
    if (wake_event_.valid()) SetEvent(wake_event_.get());
    cv_.notify_all();
}

AudioStatus AudioHub::status() const {
    AudioStatus st;
    {
        std::lock_guard lock(mu_);
        st.mode = mode_;
        st.endpoint_id = endpoint_id_;
        st.endpoint_name = active_endpoint_name_;
        st.streaming = streaming_;
        st.auto_switch = auto_switch_;
    }
    for (const auto& ep : list_audio_endpoints()) {
        if (ep.is_virtual) {
            st.virtual_available = true;
            break;
        }
    }
    return st;
}

uint64_t AudioHub::subscribe(FrameCallback on_frame, ConfigCallback on_config) {
    uint64_t id = 0;
    bool notify_active = false;
    {
        std::lock_guard lock(sub_mu_);
        id = next_sub_id_++;
        consumers_.emplace(id, Consumer{std::move(on_frame), std::move(on_config)});
    }
    {
        std::lock_guard lock(mu_);
        notify_active = streaming_;
        ensure_thread_locked();
    }
    if (notify_active) {
        std::lock_guard lock(sub_mu_);
        auto it = consumers_.find(id);
        if (it != consumers_.end() && it->second.on_config)
            it->second.on_config(proto::AudioConfig{kTargetRate, kTargetChannels, kTargetBits, true});
    }
    if (wake_event_.valid()) SetEvent(wake_event_.get());
    cv_.notify_all();
    return id;
}

void AudioHub::unsubscribe(uint64_t sub_id) {
    bool empty = false;
    {
        std::lock_guard lock(sub_mu_);
        consumers_.erase(sub_id);
        empty = consumers_.empty();
    }
    if (empty && wake_event_.valid()) SetEvent(wake_event_.get());
    cv_.notify_all();
}

void AudioHub::ensure_thread_locked() {
    if (running_) return;
    running_ = true;
    thread_ = std::thread([this] { run(); });
}

void AudioHub::stop_thread() {
    {
        std::lock_guard lock(mu_);
        if (!running_) return;
        running_ = false;
    }
    if (wake_event_.valid()) SetEvent(wake_event_.get());
    cv_.notify_all();
    if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) thread_.join();
}

void AudioHub::broadcast_config(const proto::AudioConfig& cfg) {
    std::vector<ConfigCallback> cbs;
    {
        std::lock_guard lock(sub_mu_);
        for (const auto& [_, c] : consumers_)
            if (c.on_config) cbs.push_back(c.on_config);
    }
    for (const auto& cb : cbs) cb(cfg);
}

void AudioHub::broadcast_frame(uint64_t timestamp_us, const std::vector<uint8_t>& pcm) {
    std::vector<FrameCallback> cbs;
    {
        std::lock_guard lock(sub_mu_);
        for (const auto& [_, c] : consumers_)
            if (c.on_frame) cbs.push_back(c.on_frame);
    }
    for (const auto& cb : cbs) cb(timestamp_us, pcm);
}

void AudioHub::run() {
    ComInit com;
    ComPtr<IMMDeviceEnumerator> enumerator;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&enumerator)))) {
        DM_LOGE("Audio: failed to create MMDeviceEnumerator");
        return;
    }
    ComPtr<DeviceNotifier> notifier;
    notifier.Attach(new DeviceNotifier(wake_event_.get()));
    enumerator->RegisterEndpointNotificationCallback(notifier.Get());

    std::vector<int16_t> converted;
    std::vector<uint8_t> pending;
    pending.reserve(kChunkBytes * 4);
    std::string saved_default_id;
    auto restore_default = [&] {
        if (saved_default_id.empty()) return;
        if (set_default_playback_endpoint(saved_default_id))
            DM_LOGI("Audio: restored default playback device");
        saved_default_id.clear();
    };

    for (;;) {
        AudioMode mode = AudioMode::Off;
        std::string pref_id;
        bool auto_switch = false;
        bool has_consumers = false;
        {
            std::lock_guard lock(sub_mu_);
            has_consumers = !consumers_.empty();
        }
        {
            std::unique_lock lock(mu_);
            if (!running_) break;
            if (!has_consumers || mode_ == AudioMode::Off) {
                if (streaming_) {
                    streaming_ = false;
                    active_endpoint_name_.clear();
                    lock.unlock();
                    restore_default();
                    broadcast_config(proto::AudioConfig{kTargetRate, kTargetChannels, kTargetBits, false});
                    lock.lock();
                } else {
                    active_endpoint_name_.clear();
                    lock.unlock();
                    restore_default();
                    lock.lock();
                }
                cv_.wait_for(lock, std::chrono::milliseconds(250), [&] {
                    std::lock_guard sl(sub_mu_);
                    return !running_ || (!consumers_.empty() && mode_ != AudioMode::Off);
                });
                continue;
            }
            mode = mode_;
            pref_id = endpoint_id_;
            auto_switch = auto_switch_;
            config_dirty_ = false;
        }
        notifier->take_changed();
        if (!auto_switch || mode == AudioMode::Default) restore_default();

        std::string ep_name;
        ComPtr<IMMDevice> dev = pick_endpoint(enumerator.Get(), mode, pref_id, ep_name);
        if (!dev) {
            restore_default();
            bool was_streaming = false;
            {
                std::lock_guard lock(mu_);
                was_streaming = streaming_;
                streaming_ = false;
                active_endpoint_name_.clear();
            }
            if (was_streaming) broadcast_config(proto::AudioConfig{kTargetRate, kTargetChannels, kTargetBits, false});
            WaitForSingleObject(wake_event_.get(), 1000);
            continue;
        }

        const std::string chosen_id = device_id_utf8(dev.Get());
        if (auto_switch && mode == AudioMode::Virtual && !chosen_id.empty()) {
            const std::string cur_def = default_playback_endpoint_id(enumerator.Get());
            if (!cur_def.empty() && cur_def != chosen_id) {
                if (saved_default_id.empty()) saved_default_id = cur_def;
                if (set_default_playback_endpoint(chosen_id))
                    DM_LOGI("Audio: switched default playback device to \"%s\"", ep_name.c_str());
            }
        }

        ComPtr<IAudioClient> client;
        HRESULT hr = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(client.GetAddressOf()));
        if (FAILED(hr)) {
            DM_LOGW("Audio: Activate failed on \"%s\" (%s)", ep_name.c_str(), hr_string(hr).c_str());
            WaitForSingleObject(wake_event_.get(), 1000);
            continue;
        }

        WAVEFORMATEX target_wf{};
        target_wf.wFormatTag = WAVE_FORMAT_PCM;
        target_wf.nChannels = kTargetChannels;
        target_wf.nSamplesPerSec = kTargetRate;
        target_wf.wBitsPerSample = kTargetBits;
        target_wf.nBlockAlign = target_wf.nChannels * target_wf.wBitsPerSample / 8;
        target_wf.nAvgBytesPerSec = target_wf.nSamplesPerSec * target_wf.nBlockAlign;

        constexpr REFERENCE_TIME kBufferDuration = 1000000;  // 100 ms in 100-ns units
        bool using_autoconvert = true;
        hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                    AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                kBufferDuration, 0, &target_wf, nullptr);

        uint32_t src_rate = kTargetRate;
        uint16_t src_channels = kTargetChannels;
        bool src_is_float = false;

        if (FAILED(hr)) {
            using_autoconvert = false;
            WAVEFORMATEX* mix = nullptr;
            hr = client->GetMixFormat(&mix);
            if (SUCCEEDED(hr) && mix) {
                src_rate = mix->nSamplesPerSec;
                src_channels = mix->nChannels;
                src_is_float = is_float_format(mix);
                if (!src_is_float && !is_pcm16_format(mix)) {
                    DM_LOGW("Audio: unsupported mix format on \"%s\" (tag=%u, bits=%u)", ep_name.c_str(),
                            mix->wFormatTag, mix->wBitsPerSample);
                    hr = E_FAIL;
                } else {
                    hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, kBufferDuration, 0,
                                            mix, nullptr);
                }
                CoTaskMemFree(mix);
            }
        }

        ComPtr<IAudioCaptureClient> capture;
        if (SUCCEEDED(hr)) hr = client->GetService(IID_PPV_ARGS(&capture));
        if (SUCCEEDED(hr)) hr = client->Start();
        if (FAILED(hr)) {
            DM_LOGW("Audio: start loopback failed on \"%s\" (%s)", ep_name.c_str(), hr_string(hr).c_str());
            WaitForSingleObject(wake_event_.get(), 1000);
            continue;
        }

        DM_LOGI("Audio: capturing \"%s\" (%s, %u Hz %uch)", ep_name.c_str(),
                using_autoconvert ? "48kHz PCM" : "native mix fallback", src_rate, src_channels);
        {
            std::lock_guard lock(mu_);
            active_endpoint_name_ = ep_name;
            streaming_ = true;
        }
        broadcast_config(proto::AudioConfig{kTargetRate, kTargetChannels, kTargetBits, true});
        pending.clear();
        int silent_chunks = 0;

        while (true) {
            {
                std::lock_guard sub_lock(sub_mu_);
                has_consumers = !consumers_.empty();
            }
            {
                std::lock_guard lock(mu_);
                if (!running_ || !has_consumers || config_dirty_ || mode_ == AudioMode::Off) break;
            }
            if (notifier->take_changed()) {
                // Re-evaluate endpoint if the active or default device changed.
                std::string next_name;
                ComPtr<IMMDevice> next_dev = pick_endpoint(enumerator.Get(), mode, pref_id, next_name);
                if (device_id_utf8(next_dev.Get()) != device_id_utf8(dev.Get())) break;
            }

            UINT32 packet_frames = 0;
            hr = capture->GetNextPacketSize(&packet_frames);
            if (FAILED(hr)) break;

            if (packet_frames == 0) {
                WaitForSingleObject(wake_event_.get(), 10);
                continue;
            }

            while (packet_frames > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                hr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr);
                if (FAILED(hr)) {
                    packet_frames = 0;
                    break;
                }
                if (frames > 0) {
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        converted.assign(static_cast<size_t>(frames) * kTargetChannels, 0);
                    } else if (using_autoconvert) {
                        const auto* s16 = reinterpret_cast<const int16_t*>(data);
                        converted.assign(s16, s16 + static_cast<size_t>(frames) * kTargetChannels);
                    } else {
                        audio_detail::convert_to_48k_stereo_s16(data, frames, src_rate, src_channels, src_is_float,
                                                                converted);
                    }
                    const auto* raw = reinterpret_cast<const uint8_t*>(converted.data());
                    pending.insert(pending.end(), raw, raw + converted.size() * sizeof(int16_t));
                }
                capture->ReleaseBuffer(frames);

                while (pending.size() >= kChunkBytes) {
                    const bool silent =
                        audio_detail::is_silent_s16(reinterpret_cast<const int16_t*>(pending.data()),
                                                    kChunkFrames * kTargetChannels);
                    if (silent) {
                        ++silent_chunks;
                    } else {
                        silent_chunks = 0;
                    }
                    if (!silent || silent_chunks <= kSilentChunksBeforeIdle) {
                        std::vector<uint8_t> chunk(pending.begin(), pending.begin() + kChunkBytes);
                        broadcast_frame(now_us(), chunk);
                    }
                    pending.erase(pending.begin(), pending.begin() + kChunkBytes);
                }

                if (FAILED(capture->GetNextPacketSize(&packet_frames))) break;
            }
        }

        client->Stop();
    }

    restore_default();
    enumerator->UnregisterEndpointNotificationCallback(notifier.Get());
}

}  // namespace dm

#include "capture/shared_capture.h"

#include <d3d11_4.h>
#include <dwmapi.h>
#include <roapi.h>
#include <windows.gaming.ui.h>
#include <winstring.h>

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <map>
#include <unordered_map>

#include "core/log.h"
#include "service/secure_desktop.h"

namespace dm {

const char* capture_method_name(CaptureMethod m) {
    switch (m) {
        case CaptureMethod::Auto: return "auto";
        case CaptureMethod::Wgc: return "wgc";
        case CaptureMethod::Dda: return "dda";
    }
    return "auto";
}

CaptureMethod capture_method_from_name(const std::string& s) {
    if (s == "wgc") return CaptureMethod::Wgc;
    if (s == "dda") return CaptureMethod::Dda;
    return CaptureMethod::Auto;
}

namespace {

bool check_winrt_gamebar_visible() {
    namespace GUI = ABI::Windows::Gaming::UI;
    (void)RoInitialize(RO_INIT_MULTITHREADED);
    HSTRING_HEADER hdr{};
    HSTRING hs = nullptr;
    const wchar_t* name = RuntimeClass_Windows_Gaming_UI_GameBar;
    if (FAILED(WindowsCreateStringReference(name, static_cast<UINT32>(wcslen(name)), &hdr, &hs))) return false;
    ComPtr<GUI::IGameBarStatics> statics;
    if (FAILED(RoGetActivationFactory(hs, IID_PPV_ARGS(&statics))) || !statics) return false;
    boolean vis = FALSE;
    return SUCCEEDED(statics->get_Visible(&vis)) && vis;
}

bool is_gamebar_process_pid(DWORD pid, std::unordered_map<DWORD, bool>& cache) {
    if (auto it = cache.find(pid); it != cache.end()) return it->second;
    if (cache.size() > 512) cache.clear();
    bool match = false;
    UniqueHandle proc(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
    if (proc.valid()) {
        wchar_t path[MAX_PATH]{};
        DWORD sz = MAX_PATH;
        if (QueryFullProcessImageNameW(proc.get(), 0, path, &sz)) {
            const std::wstring exe = std::filesystem::path(path).filename().wstring();
            match = _wcsicmp(exe.c_str(), L"GameBar.exe") == 0 ||
                    _wcsicmp(exe.c_str(), L"GameBarFTServer.exe") == 0;
        }
    }
    cache[pid] = match;
    return match;
}

}  // namespace

bool is_game_bar_visible() {
    if (check_winrt_gamebar_visible()) return true;

    struct Search {
        std::unordered_map<DWORD, bool> pid_cache;
        bool visible = false;
    } search;

    EnumWindows(
        [](HWND hwnd, LPARAM lp) -> BOOL {
            if (!IsWindowVisible(hwnd)) return TRUE;
            DWORD cloaked = 0;
            if (SUCCEEDED(DwmGetWindowAttribute(hwnd, DWMWA_CLOAKED, &cloaked, sizeof(cloaked))) && cloaked != 0)
                return TRUE;
            RECT rc{};
            if (!GetWindowRect(hwnd, &rc) || rc.right <= rc.left || rc.bottom <= rc.top) return TRUE;
            DWORD pid = 0;
            GetWindowThreadProcessId(hwnd, &pid);
            if (!pid) return TRUE;
            auto* st = reinterpret_cast<Search*>(lp);
            if (is_gamebar_process_pid(pid, st->pid_cache)) {
                st->visible = true;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&search));
    return search.visible;
}

namespace {

std::mutex g_registry_mu;
std::map<std::wstring, std::weak_ptr<SharedCapture>> g_registry;

ComPtr<ID3D11Texture2D> make_bgra(ID3D11Device* device, uint32_t w, uint32_t h) {
    D3D11_TEXTURE2D_DESC d{w, h, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                           D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
    ComPtr<ID3D11Texture2D> t;
    device->CreateTexture2D(&d, nullptr, &t);
    return t;
}

}  // namespace

std::shared_ptr<SharedCapture> SharedCapture::get(const std::wstring& gdi_name, CaptureMethod method) {
    std::lock_guard lock(g_registry_mu);
    if (auto existing = g_registry[gdi_name].lock()) {
        std::lock_guard l(existing->mu_);
        // A GPU reset (TDR) removes the device: everything created on it fails from then
        // on, so the capture needs a new device, not just a new duplication.
        const HRESULT removed = existing->device()->GetDeviceRemovedReason();
        if (FAILED(removed))
            DM_LOGW("GPU device of %s was removed (%s) - recreating it", to_utf8(gdi_name).c_str(),
                    hr_string(removed).c_str());
        else if (!existing->lost_ && existing->requested_method_ == method)
            return existing;  // a lost or reconfigured one is replaced
    }
    auto sc = std::shared_ptr<SharedCapture>(new SharedCapture());
    if (!sc->init(gdi_name, method)) return nullptr;
    g_registry[gdi_name] = sc;
    return sc;
}

bool SharedCapture::init_device(const std::wstring& gdi_name) {
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;

    ComPtr<IDXGIOutput> output;
    ComPtr<IDXGIAdapter1> adapter;
    for (UINT a = 0; factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
        ComPtr<IDXGIOutput> out;
        for (UINT o = 0; adapter->EnumOutputs(o, &out) != DXGI_ERROR_NOT_FOUND; ++o) {
            DXGI_OUTPUT_DESC desc{};
            out->GetDesc(&desc);
            if (gdi_name == desc.DeviceName) {
                adapter_ = adapter;
                output = out;
                width_ = static_cast<uint32_t>(desc.DesktopCoordinates.right - desc.DesktopCoordinates.left);
                height_ = static_cast<uint32_t>(desc.DesktopCoordinates.bottom - desc.DesktopCoordinates.top);
                break;
            }
        }
        if (output) break;
    }
    if (!output) {
        DM_LOGE("Capture: no DXGI output for %s", to_utf8(gdi_name).c_str());
        return false;
    }
    adapter_->GetDesc1(&adapter_desc_);

    const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
    const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
    const HRESULT hr = D3D11CreateDevice(adapter_.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                                         ARRAYSIZE(levels), D3D11_SDK_VERSION, &device_, nullptr, &context_);
    if (FAILED(hr)) {
        DM_LOGE("Capture: D3D11CreateDevice failed %s", hr_string(hr).c_str());
        return false;
    }
    ComPtr<ID3D11Multithread> mt;
    if (SUCCEEDED(context_.As(&mt))) mt->SetMultithreadProtected(TRUE);
    ComPtr<IDXGIDevice1> dxgi_dev1;
    if (SUCCEEDED(device_.As(&dxgi_dev1))) dxgi_dev1->SetMaximumFrameLatency(1);
    return true;
}

bool SharedCapture::init(const std::wstring& gdi_name, CaptureMethod method) {
    gdi_name_ = gdi_name;
    requested_method_ = method;
    use_wgc_ = false;
    wgc_supported_ = WgcCapture::is_supported();

    if (!init_device(gdi_name)) return false;

    const bool want_wgc =
        method == CaptureMethod::Wgc || (method == CaptureMethod::Auto && is_game_bar_visible());
    if (want_wgc && !is_secure_desktop_active() && wgc_supported_) {
        if (wgc_.init(gdi_name, device_.Get())) {
            use_wgc_ = true;
            last_overlay_seen_ = std::chrono::steady_clock::now();
        } else {
            DM_LOGW("WGC init failed for %s; falling back to DDA", to_utf8(gdi_name).c_str());
        }
    }
    if (!use_wgc_ && !dda_.init(gdi_name, device_.Get())) {
        // If DDA failed (e.g., unusual output) and user only passed Auto, try WGC before giving up.
        if (method == CaptureMethod::Auto && wgc_supported_ && wgc_.init(gdi_name, device_.Get()))
            use_wgc_ = true;
        else
            return false;
    }

    desktop_ = make_bgra(device_.Get(), width_, height_);
    composed_ = make_bgra(device_.Get(), width_, height_);
    active_src_ = desktop_.Get();
    return desktop_ && composed_;
}

void SharedCapture::update_auto_backend() {
    if (requested_method_ != CaptureMethod::Auto || !wgc_supported_) return;
    const auto now = std::chrono::steady_clock::now();
    if (now - last_overlay_check_ < std::chrono::milliseconds(100)) return;
    last_overlay_check_ = now;

    const bool overlay = is_game_bar_visible();
    if (overlay) {
        last_overlay_seen_ = now;
        if (!use_wgc_) {
            dda_.shutdown();
            if (wgc_.init(gdi_name_, device_.Get())) {
                use_wgc_ = true;
                DM_LOGI("Auto capture: Game Bar active -> switched %s to WGC", to_utf8(gdi_name_).c_str());
            } else {
                dda_.init(gdi_name_, device_.Get());
            }
        }
    } else if (use_wgc_ && (now - last_overlay_seen_ > std::chrono::milliseconds(500))) {
        wgc_.shutdown();
        if (dda_.init(gdi_name_, device_.Get())) {
            use_wgc_ = false;
            DM_LOGI("Auto capture: Game Bar closed -> switched %s back to DDA", to_utf8(gdi_name_).c_str());
        } else {
            wgc_.init(gdi_name_, device_.Get());
        }
    }
}

std::string SharedCapture::adapter_name() const {
    return to_utf8(adapter_desc_.Description);
}

SharedCapture::Result SharedCapture::next(uint64_t& seen, uint32_t timeout_ms, ID3D11Texture2D* dst) {
    std::unique_lock lock(mu_);
    auto deliver = [&] {
        // Queued on the same immediate context as later captures, so the GPU finishes
        // this copy before the source texture is overwritten.
        context_->CopyResource(dst, active_src_ ? active_src_ : desktop_.Get());
        seen = version_;
        return Result::Frame;
    };
    if (lost_) return Result::Lost;
    if (version_ > seen) return deliver();

    if (capturing_) {
        // Another session is capturing: wait for its frame.
        cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms), [&] { return version_ > seen || !capturing_ || lost_; });
    } else {
        capturing_ = true;
        lock.unlock();

        bool fresh = false;
        bool became_lost = false;
        const bool secure = is_secure_desktop_active();

        if (secure) {
            in_secure_desktop_ = true;
            const auto sr = SecureDesktopClient::instance().capture_frame(gdi_name_, timeout_ms, device_.Get(),
                                                                          context_.Get(), desktop_.Get());
            if (sr == SecureDesktopClient::FrameResult::Frame) {
                have_desktop_ = true;
                active_src_ = desktop_.Get();
                fresh = true;
            } else if (sr == SecureDesktopClient::FrameResult::Unavailable) {
                Sleep(std::min<uint32_t>(timeout_ms, 50));
            }
        } else {
            if (in_secure_desktop_) {
                in_secure_desktop_ = false;
                SecureDesktopClient::instance().reset_capture();
            }
            update_auto_backend();

            if (use_wgc_) {
                const auto r = wgc_.capture(timeout_ms, desktop_.Get());
                if (r == WgcCapture::Result::Frame) {
                    have_desktop_ = true;
                    active_src_ = desktop_.Get();
                    fresh = true;
                } else if (r == WgcCapture::Result::Lost || r == WgcCapture::Result::Error) {
                    became_lost = true;
                }
            } else {
                const auto r = dda_.capture(timeout_ms, desktop_.Get());
                if (r == DdaCapture::Result::Frame) have_desktop_ = true;
                if ((r == DdaCapture::Result::Frame || r == DdaCapture::Result::Pointer) && have_desktop_) {
                    // Performance: skip extra GPU copy when no software cursor needs drawing.
                    if (dda_.cursor().visible()) {
                        context_->CopyResource(composed_.Get(), desktop_.Get());
                        dda_.cursor().draw(composed_.Get(), width_, height_);
                        active_src_ = composed_.Get();
                    } else {
                        active_src_ = desktop_.Get();
                    }
                    fresh = true;
                } else if (r == DdaCapture::Result::Lost || r == DdaCapture::Result::Error) {
                    became_lost = true;
                }
            }
        }

        lock.lock();
        capturing_ = false;
        if (fresh) ++version_;
        if (became_lost) lost_ = true;
        cv_.notify_all();
    }
    if (lost_) return Result::Lost;
    return version_ > seen ? deliver() : Result::Timeout;
}

}  // namespace dm

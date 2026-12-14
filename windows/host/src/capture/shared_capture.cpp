#include "capture/shared_capture.h"

#include <chrono>
#include <map>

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

bool SharedCapture::init(const std::wstring& gdi_name, CaptureMethod method) {
    gdi_name_ = gdi_name;
    requested_method_ = method;
    use_wgc_ = false;

    const bool want_wgc = method == CaptureMethod::Auto || method == CaptureMethod::Wgc;
    if (want_wgc && !is_secure_desktop_active() && WgcCapture::is_supported()) {
        if (wgc_.init(gdi_name)) {
            use_wgc_ = true;
        } else {
            DM_LOGW("WGC init failed for %s; falling back to DDA", to_utf8(gdi_name).c_str());
        }
    }
    if (!use_wgc_ && !dda_.init(gdi_name)) return false;

    desktop_ = make_bgra(device(), width(), height());
    composed_ = make_bgra(device(), width(), height());
    active_src_ = desktop_.Get();
    return desktop_ && composed_;
}

std::string SharedCapture::adapter_name() const {
    return to_utf8((use_wgc_ ? wgc_.adapter_desc() : dda_.adapter_desc()).Description);
}

SharedCapture::Result SharedCapture::next(uint64_t& seen, uint32_t timeout_ms, ID3D11Texture2D* dst) {
    std::unique_lock lock(mu_);
    auto deliver = [&] {
        // Queued on the same immediate context as later captures, so the GPU finishes
        // this copy before the source texture is overwritten.
        context()->CopyResource(dst, active_src_ ? active_src_ : desktop_.Get());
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
            const auto sr =
                SecureDesktopClient::instance().capture_frame(gdi_name_, timeout_ms, device(), context(), desktop_.Get());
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
                        dda_.context()->CopyResource(composed_.Get(), desktop_.Get());
                        dda_.cursor().draw(composed_.Get(), dda_.width(), dda_.height());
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

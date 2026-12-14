// One monitor capture shared by every session that shows it.
//
// Capture backends:
//  - Auto (default): Windows.Graphics.Capture (WGC) so Xbox Game Bar and DWM
//    overlays are captured, with automatic fallback to DXGI Desktop Duplication (DDA).
//  - Wgc: force WGC (falls back to DDA only if WGC fails to start).
//  - Dda: force DXGI Desktop Duplication (lowest overhead, skips Game Bar overlay).
//
// While the Windows Secure Desktop (UAC prompt / Lock screen) is active, capture
// transparently switches to SecureDesktopClient (LocalSystem DDA helper) so the
// active stream and encoder never drop.
#pragma once

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

#include "capture/dda_capture.h"
#include "capture/wgc_capture.h"

namespace dm {

enum class CaptureMethod { Auto, Wgc, Dda };

const char* capture_method_name(CaptureMethod m);
CaptureMethod capture_method_from_name(const std::string& s);

class SharedCapture {
public:
    enum class Result { Frame, Timeout, Lost };

    // The capture for a monitor, created on first use; nullptr if it can't be started.
    static std::shared_ptr<SharedCapture> get(const std::wstring& gdi_name, CaptureMethod method = CaptureMethod::Auto);

    // Waits up to timeout_ms for a frame newer than `seen` and copies it into `dst`
    // (a BGRA texture of width() x height() on device()). Updates `seen`.
    Result next(uint64_t& seen, uint32_t timeout_ms, ID3D11Texture2D* dst);

    ID3D11Device* device() const { return use_wgc_ ? wgc_.device() : dda_.device(); }
    ID3D11DeviceContext* context() const { return use_wgc_ ? wgc_.context() : dda_.context(); }
    uint32_t width() const { return use_wgc_ ? wgc_.width() : dda_.width(); }
    uint32_t height() const { return use_wgc_ ? wgc_.height() : dda_.height(); }
    std::string adapter_name() const;
    const char* backend_name() const { return use_wgc_ ? "WGC" : "DDA"; }

private:
    bool init(const std::wstring& gdi_name, CaptureMethod method);

    CaptureMethod requested_method_ = CaptureMethod::Auto;
    bool use_wgc_ = false;
    WgcCapture wgc_;
    DdaCapture dda_;
    ComPtr<ID3D11Texture2D> desktop_;   // captured desktop image
    ComPtr<ID3D11Texture2D> composed_;  // desktop + pointer when cursor drawing runs
    ID3D11Texture2D* active_src_ = nullptr;
    std::mutex mu_;
    std::condition_variable cv_;
    uint64_t version_ = 0;
    bool capturing_ = false;
    bool have_desktop_ = false;
    bool in_secure_desktop_ = false;
    bool lost_ = false;
    std::wstring gdi_name_;
};

}  // namespace dm

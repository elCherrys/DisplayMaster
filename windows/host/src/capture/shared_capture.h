// One monitor capture shared by every session that shows it.
//
// Capture backends:
//  - Auto (default): DXGI Desktop Duplication (DDA) for lowest latency normally,
//    automatically hot-swapping in-place to Windows.Graphics.Capture (WGC) while
//    Xbox Game Bar / overlays are visible without restarting the stream or encoder.
//  - Wgc: force WGC permanently (falls back to DDA only if WGC fails to start).
//  - Dda: force DXGI Desktop Duplication permanently.
//
// While the Windows Secure Desktop (UAC prompt / Lock screen) is active, capture
// transparently switches to SecureDesktopClient (LocalSystem DDA helper) so the
// active stream and encoder never drop.
#pragma once

#include <chrono>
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

// Returns true if Xbox Game Bar is currently visible/uncloaked on screen.
bool is_game_bar_visible();

class SharedCapture {
public:
    enum class Result { Frame, Timeout, Lost };

    // The capture for a monitor, created on first use; nullptr if it can't be started.
    static std::shared_ptr<SharedCapture> get(const std::wstring& gdi_name, CaptureMethod method = CaptureMethod::Auto);

    // Waits up to timeout_ms for a frame newer than `seen` and copies it into `dst`
    // (a BGRA texture of width() x height() on device()). Updates `seen`.
    Result next(uint64_t& seen, uint32_t timeout_ms, ID3D11Texture2D* dst);

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    std::string adapter_name() const;
    const char* backend_name() const { return use_wgc_ ? "WGC" : "DDA"; }

private:
    bool init(const std::wstring& gdi_name, CaptureMethod method);
    bool init_device(const std::wstring& gdi_name);
    void update_auto_backend();

    CaptureMethod requested_method_ = CaptureMethod::Auto;
    bool use_wgc_ = false;
    bool wgc_supported_ = false;

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    DXGI_ADAPTER_DESC1 adapter_desc_{};
    uint32_t width_ = 0, height_ = 0;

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
    std::chrono::steady_clock::time_point last_overlay_check_{};
    std::chrono::steady_clock::time_point last_overlay_seen_{};
    std::wstring gdi_name_;
};

}  // namespace dm

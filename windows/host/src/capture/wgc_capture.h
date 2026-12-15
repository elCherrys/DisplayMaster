// Windows.Graphics.Capture (WGC) monitor capture. Captures DWM-composited desktop
// frames including overlays (such as Xbox Game Bar) directly onto the GPU adapter
// that owns the output. Runs in an interactive user session; cannot capture the
// Winlogon Secure Desktop (see SecureDesktopClient).
#pragma once

#include <d3d11.h>
#include <dxgi1_6.h>

#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>

#include "core/win.h"

namespace dm {

class WgcCapture {
public:
    enum class Result { Frame, Timeout, Lost, Error };

    WgcCapture() = default;
    ~WgcCapture();
    WgcCapture(const WgcCapture&) = delete;
    WgcCapture& operator=(const WgcCapture&) = delete;

    // gdi_name: "\\.\DISPLAYn". If `existing_device` is provided (created on the adapter
    // owning `gdi_name`), reuses it so capture backends can hot-swap without restarting encoders.
    bool init(const std::wstring& gdi_name, ID3D11Device* existing_device = nullptr);
    void shutdown();

    // Waits up to timeout_ms for a new frame (always consuming only the newest arrived frame
    // drained on FrameArrived) and copies it GPU-to-GPU into `copy_to`.
    Result capture(uint32_t timeout_ms, ID3D11Texture2D* copy_to);

    ID3D11Device* device() const { return device_.Get(); }
    ID3D11DeviceContext* context() const { return context_.Get(); }
    uint32_t width() const { return width_; }
    uint32_t height() const { return height_; }
    DXGI_ADAPTER_DESC1 adapter_desc() const { return adapter_desc_; }
    bool includes_cursor() const { return includes_cursor_; }

    static bool is_supported();

private:
    struct RuntimeState;

    ComPtr<IDXGIAdapter1> adapter_;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    DXGI_ADAPTER_DESC1 adapter_desc_{};
    uint32_t width_ = 0, height_ = 0;
    bool includes_cursor_ = false;

    std::mutex mu_;
    std::condition_variable cv_;
    uint64_t arrived_seq_ = 0;
    uint64_t handled_seq_ = 0;
    bool closed_ = false;

    RuntimeState* rt_ = nullptr;
};

}  // namespace dm

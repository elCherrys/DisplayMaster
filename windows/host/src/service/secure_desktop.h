// LocalSystem Windows Service + Session-1 helper for Secure Desktop (Winlogon / UAC / Lock screen).
//
// Why this exists:
// - Windows Graphics Capture (WGC) captures Xbox Game Bar & overlays on WinSta0\Default,
//   but requires an interactive user session and cannot capture WinSta0\Winlogon.
// - An elevated user process (even Administrator) cannot call DuplicateOutput1 or SendInput
//   on WinSta0\Winlogon; only NT AUTHORITY\SYSTEM can attach threads via OpenInputDesktop +
//   SetThreadDesktop.
// - A tiny LocalSystem service (`DisplayMasterService`) spawns `--secure-helper` inside the
//   active console session with a SYSTEM token. Whenever DisplayMasterHost detects the
//   Secure Desktop, it receives shared-GPU DDA frames (or staging fallback) and forwards
//   input events over an ACL-restricted named pipe (SYSTEM + Administrators only).
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <mutex>
#include <string>

#include "core/win.h"

namespace dm {

// Returns true when the current input desktop is unreachable from the user session or
// explicitly named Winlogon (UAC Secure Desktop / Lock screen / Ctrl+Alt+Del).
bool is_secure_desktop_active();

// Ensures the thread is attached to whichever input desktop (Default or Winlogon) is active.
// Safe only on worker threads that have not created windows or UI hooks.
bool sync_thread_to_input_desktop();

// Windows Service entry point (`DisplayMasterHost.exe --service`). Runs as LocalSystem.
int run_windows_service();

// Session-1 SYSTEM helper entry point (`DisplayMasterHost.exe --secure-helper`).
int run_secure_desktop_helper(uint32_t parent_pid = 0);

// Best-effort: if DisplayMasterService is installed and stopped, ask SCM to start it
// (requires elevation; returns quickly and never fails host startup if not installed).
bool ensure_secure_desktop_service_started();

// Stops DisplayMasterService if running (used on uninstall).
bool stop_secure_desktop_service();

// Client used by DisplayMasterHost (running elevated in the user session) to pull frames
// and inject input while Secure Desktop is active.
class SecureDesktopClient {
public:
    enum class FrameResult { Frame, Timeout, Unavailable };

    static SecureDesktopClient& instance();

    // True if the helper pipe responds to Ping.
    bool available();

    // Captures a frame of `gdi_name` on `host_device` (zero-copy via shared DXGI handle when
    // both sides share the adapter, or CPU staging fallback). `copy_to` must be BGRA on `host_device`.
    FrameResult capture_frame(const std::wstring& gdi_name, uint32_t timeout_ms, ID3D11Device* host_device,
                              ID3D11DeviceContext* host_ctx, ID3D11Texture2D* copy_to);

    // Tells the helper to release its DDA duplication immediately upon returning to Default desktop.
    void reset_capture();

    // Input forwarding while Secure Desktop is active.
    bool send_mouse_abs(int x, int y);
    bool send_mouse_rel(int dx, int dy);
    bool send_mouse_button(uint8_t button, bool down);  // 0=left, 1=right, 2=middle
    bool send_mouse_wheel(float dx, float dy);
    bool send_key_scancode(uint16_t scancode, bool extended, bool down);
    bool send_key_vk(uint16_t vk, uint16_t scancode, bool down);
    bool send_key_unicode(uint32_t codepoint);

    void shutdown();

private:
    SecureDesktopClient() = default;
    ~SecureDesktopClient();

    bool ensure_connected(HANDLE& pipe, std::mutex& mu);
    void drop_pipe(HANDLE& pipe);

    std::mutex cap_mu_;
    HANDLE cap_pipe_ = INVALID_HANDLE_VALUE;
    HANDLE cached_shared_handle_ = nullptr;
    ComPtr<ID3D11Device> cached_device_;
    ComPtr<ID3D11Texture2D> cached_shared_tex_;
    ComPtr<ID3D11Texture2D> staging_upload_;
    uint32_t staging_w_ = 0, staging_h_ = 0;

    std::mutex in_mu_;
    HANDLE in_pipe_ = INVALID_HANDLE_VALUE;
};

}  // namespace dm

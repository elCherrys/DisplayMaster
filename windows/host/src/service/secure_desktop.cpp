#include "service/secure_desktop.h"

#include <sddl.h>
#include <wtsapi32.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include "capture/dda_capture.h"
#include "core/log.h"

namespace dm {
namespace {

constexpr wchar_t kServiceName[] = L"DisplayMasterService";
constexpr wchar_t kPipeName[] = L"\\\\.\\pipe\\DisplayMaster.SecureDesktop";
// SYSTEM + Built-in Administrators only (never standard non-admin users).
constexpr wchar_t kPipeSddl[] = L"D:(A;;GA;;;SY)(A;;GA;;;BA)";

enum class Op : uint8_t {
    Ping = 1,
    CaptureFrame = 2,
    ResetCapture = 3,
    MouseAbs = 4,
    MouseRel = 5,
    MouseButton = 6,
    MouseWheel = 7,
    KeyScancode = 8,
    KeyVk = 9,
    KeyUnicode = 10,
};

#pragma pack(push, 1)
struct MsgHeader {
    uint8_t op = 0;
    uint8_t flags = 0;
    uint16_t extra = 0;
    uint32_t size = 0;
};

struct CaptureReq {
    uint32_t timeout_ms = 50;
    uint32_t gdi_chars = 0;  // followed by wchar_t[gdi_chars]
};

struct CaptureResp {
    uint8_t status = 2;  // 0=Frame, 1=Timeout, 2=Unavailable
    uint8_t shared = 0;  // 1=shared_handle valid, 0=raw BGRA pixels follow
    uint16_t reserved = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t shared_handle = 0;
};

struct MouseAbsReq {
    int32_t x = 0;
    int32_t y = 0;
};

struct MouseButtonReq {
    uint8_t button = 0;
    uint8_t down = 0;
};

struct MouseWheelReq {
    float dx = 0;
    float dy = 0;
};

struct KeyScancodeReq {
    uint16_t scancode = 0;
    uint8_t extended = 0;
    uint8_t down = 0;
};

struct KeyVkReq {
    uint16_t vk = 0;
    uint16_t scancode = 0;
    uint8_t down = 0;
};

struct KeyUnicodeReq {
    uint32_t codepoint = 0;
};
#pragma pack(pop)

bool write_exact(HANDLE h, const void* data, DWORD bytes) {
    const auto* p = static_cast<const uint8_t*>(data);
    DWORD off = 0;
    while (off < bytes) {
        DWORD n = 0;
        if (!WriteFile(h, p + off, bytes - off, &n, nullptr) || n == 0) return false;
        off += n;
    }
    return true;
}

bool read_exact(HANDLE h, void* data, DWORD bytes) {
    auto* p = static_cast<uint8_t*>(data);
    DWORD off = 0;
    while (off < bytes) {
        DWORD n = 0;
        if (!ReadFile(h, p + off, bytes - off, &n, nullptr) || n == 0) return false;
        off += n;
    }
    return true;
}

bool send_msg(HANDLE pipe, Op op, const void* payload, uint32_t size) {
    MsgHeader hdr{static_cast<uint8_t>(op), 0, 0, size};
    if (!write_exact(pipe, &hdr, sizeof(hdr))) return false;
    return size == 0 || write_exact(pipe, payload, size);
}

bool recv_msg(HANDLE pipe, MsgHeader& hdr, std::vector<uint8_t>& payload) {
    if (!read_exact(pipe, &hdr, sizeof(hdr))) return false;
    if (hdr.size > 64u * 1024u * 1024u) return false;
    payload.resize(hdr.size);
    return hdr.size == 0 || read_exact(pipe, payload.data(), hdr.size);
}

std::wstring desktop_name(HDESK d) {
    wchar_t name[128] = {};
    DWORD needed = 0;
    if (GetUserObjectInformationW(d, UOI_NAME, name, sizeof(name), &needed)) return name;
    return {};
}

void send_abs_mouse(int x, int y, DWORD extra_flags = 0) {
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    INPUT in{};
    in.type = INPUT_MOUSE;
    in.mi.dx = static_cast<LONG>((static_cast<int64_t>(x - vx) * 65535) / std::max(1, vw - 1));
    in.mi.dy = static_cast<LONG>((static_cast<int64_t>(y - vy) * 65535) / std::max(1, vh - 1));
    in.mi.dwFlags = MOUSEEVENTF_MOVE | MOUSEEVENTF_ABSOLUTE | MOUSEEVENTF_VIRTUALDESK | extra_flags;
    SendInput(1, &in, sizeof(in));
}

// ---------------------------------------------------------------- helper state (Session 1 SYSTEM)

struct HelperSession {
    std::wstring gdi_name;
    std::unique_ptr<DdaCapture> dda;
    ComPtr<ID3D11Texture2D> shared_bgra;
    ComPtr<ID3D11Texture2D> staging;
    HANDLE shared_handle = nullptr;
    uint32_t w = 0, h = 0;

    void reset() {
        shared_handle = nullptr;
        shared_bgra.Reset();
        staging.Reset();
        dda.reset();
        gdi_name.clear();
        w = h = 0;
    }
};

bool ensure_shared_textures(HelperSession& hs, uint32_t w, uint32_t h) {
    if (hs.shared_bgra && hs.w == w && hs.h == h) return true;
    hs.shared_bgra.Reset();
    hs.staging.Reset();
    hs.shared_handle = nullptr;
    hs.w = w;
    hs.h = h;

    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_DEFAULT;
    sd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    sd.MiscFlags = D3D11_RESOURCE_MISC_SHARED;
    if (SUCCEEDED(hs.dda->device()->CreateTexture2D(&sd, nullptr, &hs.shared_bgra))) {
        ComPtr<IDXGIResource> res;
        if (SUCCEEDED(hs.shared_bgra.As(&res))) res->GetSharedHandle(&hs.shared_handle);
    }

    D3D11_TEXTURE2D_DESC st{};
    st.Width = w;
    st.Height = h;
    st.MipLevels = 1;
    st.ArraySize = 1;
    st.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    st.SampleDesc.Count = 1;
    st.Usage = D3D11_USAGE_STAGING;
    st.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    hs.dda->device()->CreateTexture2D(&st, nullptr, &hs.staging);
    return hs.shared_bgra != nullptr || hs.staging != nullptr;
}

void handle_helper_client(HANDLE raw_pipe, std::atomic<bool>& running) {
    UniqueHandle pipe(raw_pipe);
    HelperSession hs;
    std::vector<uint8_t> payload;
    std::vector<uint8_t> out_buf;
    std::vector<uint8_t> pixel_buf;
    MsgHeader hdr{};

    while (running) {
        if (!recv_msg(pipe.get(), hdr, payload)) break;
        const auto op = static_cast<Op>(hdr.op);

        if (op == Op::Ping) {
            uint8_t pong = 1;
            if (!send_msg(pipe.get(), Op::Ping, &pong, 1)) break;
            continue;
        }

        if (op == Op::ResetCapture) {
            hs.reset();
            uint8_t ack = 1;
            if (!send_msg(pipe.get(), Op::ResetCapture, &ack, 1)) break;
            continue;
        }

        if (op == Op::CaptureFrame) {
            CaptureResp resp{};
            if (payload.size() < sizeof(CaptureReq)) {
                if (!send_msg(pipe.get(), Op::CaptureFrame, &resp, sizeof(resp))) break;
                continue;
            }
            CaptureReq req{};
            memcpy(&req, payload.data(), sizeof(req));
            if (payload.size() < sizeof(req) + req.gdi_chars * sizeof(wchar_t)) {
                if (!send_msg(pipe.get(), Op::CaptureFrame, &resp, sizeof(resp))) break;
                continue;
            }
            std::wstring gdi(reinterpret_cast<const wchar_t*>(payload.data() + sizeof(req)), req.gdi_chars);

            // Attach this dedicated capture thread to whichever desktop is currently accepting input
            // (Winlogon when UAC / Lock screen is open, Default otherwise).
            sync_thread_to_input_desktop();

            if (hs.gdi_name != gdi || !hs.dda) {
                hs.reset();
                hs.dda = std::make_unique<DdaCapture>();
                if (hs.dda->init(gdi) && ensure_shared_textures(hs, hs.dda->width(), hs.dda->height())) {
                    hs.gdi_name = gdi;
                } else {
                    hs.reset();
                }
            }

            if (hs.dda && hs.shared_bgra) {
                const auto r = hs.dda->capture(std::min<uint32_t>(req.timeout_ms, 100), hs.shared_bgra.Get());
                if (r == DdaCapture::Result::Frame || r == DdaCapture::Result::Pointer) {
                    hs.dda->cursor().draw(hs.shared_bgra.Get(), hs.w, hs.h);
                    hs.dda->context()->Flush();
                    resp.status = 0;
                    resp.width = hs.w;
                    resp.height = hs.h;
                    if (hs.shared_handle) {
                        resp.shared = 1;
                        resp.shared_handle = reinterpret_cast<uint64_t>(hs.shared_handle);
                        if (!send_msg(pipe.get(), Op::CaptureFrame, &resp, sizeof(resp))) break;
                        continue;
                    }
                    // Fallback: copy via staging buffer if shared handle wasn't issued.
                    if (hs.staging) {
                        hs.dda->context()->CopyResource(hs.staging.Get(), hs.shared_bgra.Get());
                        D3D11_MAPPED_SUBRESOURCE m{};
                        if (SUCCEEDED(hs.dda->context()->Map(hs.staging.Get(), 0, D3D11_MAP_READ, 0, &m))) {
                            const size_t row = static_cast<size_t>(hs.w) * 4;
                            const size_t total = row * hs.h;
                            out_buf.resize(sizeof(resp) + total);
                            resp.shared = 0;
                            memcpy(out_buf.data(), &resp, sizeof(resp));
                            uint8_t* dst = out_buf.data() + sizeof(resp);
                            const auto* src = static_cast<const uint8_t*>(m.pData);
                            for (uint32_t y = 0; y < hs.h; ++y) memcpy(dst + y * row, src + y * m.RowPitch, row);
                            hs.dda->context()->Unmap(hs.staging.Get(), 0);
                            if (!send_msg(pipe.get(), Op::CaptureFrame, out_buf.data(), static_cast<uint32_t>(out_buf.size())))
                                break;
                            continue;
                        }
                    }
                } else if (r == DdaCapture::Result::Lost || r == DdaCapture::Result::Error) {
                    hs.reset();
                    resp.status = 1;  // retry on next call after desktop switch finishes
                } else {
                    resp.status = 1;  // Timeout
                }
            } else {
                resp.status = 2;  // Unavailable
            }
            if (!send_msg(pipe.get(), Op::CaptureFrame, &resp, sizeof(resp))) break;
            continue;
        }

        // Input operations: bind thread to active input desktop before SendInput.
        sync_thread_to_input_desktop();
        switch (op) {
            case Op::MouseAbs:
                if (payload.size() >= sizeof(MouseAbsReq)) {
                    MouseAbsReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    send_abs_mouse(r.x, r.y);
                }
                break;
            case Op::MouseRel:
                if (payload.size() >= sizeof(MouseAbsReq)) {
                    MouseAbsReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    POINT cur{};
                    GetCursorPos(&cur);
                    send_abs_mouse(cur.x + r.x, cur.y + r.y);
                }
                break;
            case Op::MouseButton:
                if (payload.size() >= sizeof(MouseButtonReq)) {
                    MouseButtonReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    static constexpr DWORD kDown[] = {MOUSEEVENTF_LEFTDOWN, MOUSEEVENTF_RIGHTDOWN, MOUSEEVENTF_MIDDLEDOWN};
                    static constexpr DWORD kUp[] = {MOUSEEVENTF_LEFTUP, MOUSEEVENTF_RIGHTUP, MOUSEEVENTF_MIDDLEUP};
                    if (r.button < 3) {
                        INPUT in{};
                        in.type = INPUT_MOUSE;
                        in.mi.dwFlags = r.down ? kDown[r.button] : kUp[r.button];
                        SendInput(1, &in, sizeof(in));
                    }
                }
                break;
            case Op::MouseWheel:
                if (payload.size() >= sizeof(MouseWheelReq)) {
                    MouseWheelReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    if (r.dy != 0.0f) {
                        INPUT in{};
                        in.type = INPUT_MOUSE;
                        in.mi.dwFlags = MOUSEEVENTF_WHEEL;
                        in.mi.mouseData = static_cast<DWORD>(std::lround(r.dy * WHEEL_DELTA));
                        SendInput(1, &in, sizeof(in));
                    }
                    if (r.dx != 0.0f) {
                        INPUT in{};
                        in.type = INPUT_MOUSE;
                        in.mi.dwFlags = MOUSEEVENTF_HWHEEL;
                        in.mi.mouseData = static_cast<DWORD>(std::lround(r.dx * WHEEL_DELTA));
                        SendInput(1, &in, sizeof(in));
                    }
                }
                break;
            case Op::KeyScancode:
                if (payload.size() >= sizeof(KeyScancodeReq)) {
                    KeyScancodeReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    INPUT in{};
                    in.type = INPUT_KEYBOARD;
                    in.ki.wScan = r.scancode;
                    in.ki.dwFlags =
                        KEYEVENTF_SCANCODE | (r.down ? 0 : KEYEVENTF_KEYUP) | (r.extended ? KEYEVENTF_EXTENDEDKEY : 0);
                    SendInput(1, &in, sizeof(in));
                }
                break;
            case Op::KeyVk:
                if (payload.size() >= sizeof(KeyVkReq)) {
                    KeyVkReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    INPUT in{};
                    in.type = INPUT_KEYBOARD;
                    in.ki.wVk = r.vk;
                    in.ki.wScan = r.scancode;
                    in.ki.dwFlags = r.down ? 0 : KEYEVENTF_KEYUP;
                    SendInput(1, &in, sizeof(in));
                }
                break;
            case Op::KeyUnicode:
                if (payload.size() >= sizeof(KeyUnicodeReq)) {
                    KeyUnicodeReq r{};
                    memcpy(&r, payload.data(), sizeof(r));
                    wchar_t units[2]{};
                    int n = 1;
                    if (r.codepoint > 0xFFFF) {
                        const uint32_t v = r.codepoint - 0x10000;
                        units[0] = static_cast<wchar_t>(0xD800 + (v >> 10));
                        units[1] = static_cast<wchar_t>(0xDC00 + (v & 0x3FF));
                        n = 2;
                    } else {
                        units[0] = static_cast<wchar_t>(r.codepoint);
                    }
                    INPUT in[4]{};
                    for (int i = 0; i < n; ++i) {
                        in[i * 2].type = in[i * 2 + 1].type = INPUT_KEYBOARD;
                        in[i * 2].ki.wScan = in[i * 2 + 1].ki.wScan = units[i];
                        in[i * 2].ki.dwFlags = KEYEVENTF_UNICODE;
                        in[i * 2 + 1].ki.dwFlags = KEYEVENTF_UNICODE | KEYEVENTF_KEYUP;
                    }
                    SendInput(static_cast<UINT>(n * 2), in, sizeof(INPUT));
                }
                break;
            default: break;
        }
    }
}

// ---------------------------------------------------------------- Windows Service (Session 0)

DWORD find_active_console_session() {
    DWORD id = WTSGetActiveConsoleSessionId();
    if (id != 0xFFFFFFFF && id != 0) return id;
    PWTS_SESSION_INFOW info = nullptr;
    DWORD count = 0;
    if (WTSEnumerateSessionsW(WTS_CURRENT_SERVER_HANDLE, 0, 1, &info, &count)) {
        for (DWORD i = 0; i < count; ++i) {
            if (info[i].State == WTSActive && info[i].SessionId != 0) {
                id = info[i].SessionId;
                break;
            }
        }
        WTSFreeMemory(info);
    }
    return id;
}

bool spawn_helper_in_session(DWORD session_id, UniqueHandle& out_proc) {
    HANDLE self_tok = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_DUPLICATE | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT |
                                                   TOKEN_ADJUST_SESSIONID | TOKEN_ASSIGN_PRIMARY,
                          &self_tok))
        return false;
    UniqueHandle tok_guard(self_tok);

    HANDLE dup_tok = nullptr;
    if (!DuplicateTokenEx(self_tok, TOKEN_ALL_ACCESS, nullptr, SecurityImpersonation, TokenPrimary, &dup_tok))
        return false;
    UniqueHandle dup_guard(dup_tok);

    if (!SetTokenInformation(dup_tok, TokenSessionId, &session_id, sizeof(session_id))) return false;

    wchar_t exe[MAX_PATH]{};
    GetModuleFileNameW(nullptr, exe, MAX_PATH);
    std::wstring cmd = L"\"" + std::wstring(exe) + L"\" --secure-helper";
    wchar_t desk[] = L"WinSta0\\Default";
    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.lpDesktop = desk;
    PROCESS_INFORMATION pi{};
    if (!CreateProcessAsUserW(dup_tok, exe, cmd.data(), nullptr, nullptr, FALSE,
                              CREATE_NO_WINDOW | HIGH_PRIORITY_CLASS, nullptr, nullptr, &si, &pi)) {
        DM_LOGW("Service: CreateProcessAsUserW in session %lu failed (%lu)", session_id, GetLastError());
        return false;
    }
    CloseHandle(pi.hThread);
    out_proc.reset(pi.hProcess);
    DM_LOGI("Service: started secure-helper pid %lu in session %lu", pi.dwProcessId, session_id);
    return true;
}

SERVICE_STATUS_HANDLE g_svc_handle = nullptr;
SERVICE_STATUS g_svc_status{};
HANDLE g_svc_stop = nullptr;

void set_svc_state(DWORD state, DWORD exit_code = NO_ERROR, DWORD wait_ms = 0) {
    g_svc_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_svc_status.dwCurrentState = state;
    g_svc_status.dwControlsAccepted = state == SERVICE_RUNNING ? (SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN) : 0;
    g_svc_status.dwWin32ExitCode = exit_code;
    g_svc_status.dwWaitHint = wait_ms;
    SetServiceStatus(g_svc_handle, &g_svc_status);
}

DWORD WINAPI svc_ctrl_handler(DWORD ctrl, DWORD, LPVOID, LPVOID) {
    if (ctrl == SERVICE_CONTROL_STOP || ctrl == SERVICE_CONTROL_SHUTDOWN) {
        set_svc_state(SERVICE_STOP_PENDING, NO_ERROR, 3000);
        if (g_svc_stop) SetEvent(g_svc_stop);
        return NO_ERROR;
    }
    return ERROR_CALL_NOT_IMPLEMENTED;
}

void WINAPI svc_main(DWORD, LPWSTR*) {
    g_svc_handle = RegisterServiceCtrlHandlerExW(kServiceName, svc_ctrl_handler, nullptr);
    if (!g_svc_handle) return;
    g_svc_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    set_svc_state(SERVICE_RUNNING);

    UniqueHandle helper;
    DWORD helper_session = 0xFFFFFFFF;
    while (WaitForSingleObject(g_svc_stop, 500) == WAIT_TIMEOUT) {
        if (helper.valid() && WaitForSingleObject(helper.get(), 0) == WAIT_OBJECT_0) {
            helper.reset();
            helper_session = 0xFFFFFFFF;
        }
        const DWORD sess = find_active_console_session();
        if (sess == 0xFFFFFFFF || sess == 0) continue;
        if (helper.valid() && helper_session != sess) {
            TerminateProcess(helper.get(), 0);
            helper.reset();
            helper_session = 0xFFFFFFFF;
        }
        if (!helper.valid()) {
            if (spawn_helper_in_session(sess, helper)) helper_session = sess;
        }
    }

    if (helper.valid()) {
        TerminateProcess(helper.get(), 0);
        WaitForSingleObject(helper.get(), 2000);
    }
    CloseHandle(g_svc_stop);
    g_svc_stop = nullptr;
    set_svc_state(SERVICE_STOPPED);
}

}  // namespace

// ---------------------------------------------------------------- public helpers

bool is_secure_desktop_active() {
    HDESK d = OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!d) return GetLastError() == ERROR_ACCESS_DENIED;
    const std::wstring name = desktop_name(d);
    CloseDesktop(d);
    return !name.empty() && _wcsicmp(name.c_str(), L"Default") != 0;
}

bool sync_thread_to_input_desktop() {
    HDESK current = GetThreadDesktop(GetCurrentThreadId());
    HDESK input = OpenInputDesktop(0, FALSE, GENERIC_ALL);
    if (!input) return false;
    const bool same = current && desktop_name(current) == desktop_name(input);
    const bool ok = same ? true : SetThreadDesktop(input) != FALSE;
    CloseDesktop(input);
    return ok;
}

int run_windows_service() {
    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), svc_main},
        {nullptr, nullptr},
    };
    return StartServiceCtrlDispatcherW(table) ? 0 : 1;
}

int run_secure_desktop_helper(uint32_t) {
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
    SetPriorityClass(GetCurrentProcess(), HIGH_PRIORITY_CLASS);

    // Ensure our process runs in the interactive window station.
    if (HWINSTA winsta = OpenWindowStationW(L"WinSta0", FALSE, WINSTA_ALL_ACCESS)) SetProcessWindowStation(winsta);

    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(kPipeSddl, SDDL_REVISION_1, &sd, nullptr)) return 1;

    std::atomic<bool> running{true};
    std::mutex mu;
    std::vector<std::thread> workers;
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};

    DM_LOGI("SecureDesktopHelper: listening on %ls", kPipeName);
    while (running) {
        HANDLE pipe = CreateNamedPipeW(kPipeName, PIPE_ACCESS_DUPLEX, PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT,
                                       PIPE_UNLIMITED_INSTANCES, 16 * 1024 * 1024, 64 * 1024, 0, &sa);
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(250);
            continue;
        }
        if (ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
            std::lock_guard lock(mu);
            workers.emplace_back([pipe, &running] { handle_helper_client(pipe, running); });
        } else {
            CloseHandle(pipe);
        }
    }
    LocalFree(sd);
    for (auto& t : workers)
        if (t.joinable()) t.join();
    return 0;
}

bool ensure_secure_desktop_service_started() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS | SERVICE_START);
    bool ok = false;
    if (svc) {
        SERVICE_STATUS_PROCESS st{};
        DWORD bytes = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&st), sizeof(st), &bytes)) {
            if (st.dwCurrentState == SERVICE_RUNNING) {
                ok = true;
            } else if (st.dwCurrentState == SERVICE_STOPPED || st.dwCurrentState == SERVICE_STOP_PENDING) {
                if (StartServiceW(svc, 0, nullptr)) {
                    for (int i = 0; i < 20; ++i) {
                        Sleep(50);
                        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, reinterpret_cast<LPBYTE>(&st),
                                                 sizeof(st), &bytes) &&
                            st.dwCurrentState == SERVICE_RUNNING) {
                            ok = true;
                            break;
                        }
                    }
                }
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return ok;
}

bool stop_secure_desktop_service() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_QUERY_STATUS | SERVICE_STOP);
    bool ok = false;
    if (svc) {
        SERVICE_STATUS st{};
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        for (int i = 0; i < 30; ++i) {
            if (QueryServiceStatus(svc, &st) && st.dwCurrentState == SERVICE_STOPPED) {
                ok = true;
                break;
            }
            Sleep(100);
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return ok;
}

// ---------------------------------------------------------------- SecureDesktopClient

SecureDesktopClient& SecureDesktopClient::instance() {
    static SecureDesktopClient s;
    return s;
}

SecureDesktopClient::~SecureDesktopClient() {
    shutdown();
}

void SecureDesktopClient::shutdown() {
    {
        std::lock_guard lock(cap_mu_);
        drop_pipe(cap_pipe_);
        cached_shared_tex_.Reset();
        cached_device_.Reset();
        staging_upload_.Reset();
        cached_shared_handle_ = nullptr;
    }
    {
        std::lock_guard lock(in_mu_);
        drop_pipe(in_pipe_);
    }
}

void SecureDesktopClient::drop_pipe(HANDLE& pipe) {
    if (pipe != INVALID_HANDLE_VALUE) {
        CloseHandle(pipe);
        pipe = INVALID_HANDLE_VALUE;
    }
}

bool SecureDesktopClient::ensure_connected(HANDLE& pipe, std::mutex&) {
    if (pipe != INVALID_HANDLE_VALUE) return true;
    HANDLE h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        if (GetLastError() == ERROR_PIPE_BUSY && WaitNamedPipeW(kPipeName, 200))
            h = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
    }
    if (h == INVALID_HANDLE_VALUE) return false;
    pipe = h;
    return true;
}

bool SecureDesktopClient::available() {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    if (!send_msg(in_pipe_, Op::Ping, nullptr, 0)) {
        drop_pipe(in_pipe_);
        return false;
    }
    MsgHeader hdr{};
    std::vector<uint8_t> payload;
    if (!recv_msg(in_pipe_, hdr, payload)) {
        drop_pipe(in_pipe_);
        return false;
    }
    return true;
}

SecureDesktopClient::FrameResult SecureDesktopClient::capture_frame(const std::wstring& gdi_name, uint32_t timeout_ms,
                                                                    ID3D11Device* host_device,
                                                                    ID3D11DeviceContext* host_ctx,
                                                                    ID3D11Texture2D* copy_to) {
    std::lock_guard lock(cap_mu_);
    if (!ensure_connected(cap_pipe_, cap_mu_)) return FrameResult::Unavailable;

    const size_t req_bytes = sizeof(CaptureReq) + gdi_name.size() * sizeof(wchar_t);
    std::vector<uint8_t> req_buf(req_bytes);
    CaptureReq req{timeout_ms, static_cast<uint32_t>(gdi_name.size())};
    memcpy(req_buf.data(), &req, sizeof(req));
    memcpy(req_buf.data() + sizeof(req), gdi_name.data(), gdi_name.size() * sizeof(wchar_t));

    if (!send_msg(cap_pipe_, Op::CaptureFrame, req_buf.data(), static_cast<uint32_t>(req_buf.size()))) {
        drop_pipe(cap_pipe_);
        return FrameResult::Unavailable;
    }
    MsgHeader hdr{};
    std::vector<uint8_t> payload;
    if (!recv_msg(cap_pipe_, hdr, payload) || payload.size() < sizeof(CaptureResp)) {
        drop_pipe(cap_pipe_);
        return FrameResult::Unavailable;
    }
    CaptureResp resp{};
    memcpy(&resp, payload.data(), sizeof(resp));
    if (resp.status == 1) return FrameResult::Timeout;
    if (resp.status != 0) return FrameResult::Unavailable;

    D3D11_TEXTURE2D_DESC dst_desc{};
    copy_to->GetDesc(&dst_desc);
    if (resp.width != dst_desc.Width || resp.height != dst_desc.Height) return FrameResult::Timeout;

    if (resp.shared && resp.shared_handle) {
        HANDLE sh = reinterpret_cast<HANDLE>(resp.shared_handle);
        if (cached_device_.Get() != host_device || cached_shared_handle_ != sh || !cached_shared_tex_) {
            cached_shared_tex_.Reset();
            cached_device_ = host_device;
            cached_shared_handle_ = sh;
            host_device->OpenSharedResource(sh, IID_PPV_ARGS(&cached_shared_tex_));
        }
        if (cached_shared_tex_) {
            host_ctx->CopyResource(copy_to, cached_shared_tex_.Get());
            return FrameResult::Frame;
        }
    }

    const size_t expected = static_cast<size_t>(resp.width) * resp.height * 4;
    if (payload.size() >= sizeof(CaptureResp) + expected) {
        host_ctx->UpdateSubresource(copy_to, 0, nullptr, payload.data() + sizeof(CaptureResp), resp.width * 4, 0);
        return FrameResult::Frame;
    }
    return FrameResult::Timeout;
}

void SecureDesktopClient::reset_capture() {
    std::lock_guard lock(cap_mu_);
    cached_shared_tex_.Reset();
    cached_shared_handle_ = nullptr;
    if (cap_pipe_ == INVALID_HANDLE_VALUE) return;
    if (!send_msg(cap_pipe_, Op::ResetCapture, nullptr, 0)) {
        drop_pipe(cap_pipe_);
        return;
    }
    MsgHeader hdr{};
    std::vector<uint8_t> payload;
    if (!recv_msg(cap_pipe_, hdr, payload)) drop_pipe(cap_pipe_);
}

bool SecureDesktopClient::send_mouse_abs(int x, int y) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    MouseAbsReq r{x, y};
    if (send_msg(in_pipe_, Op::MouseAbs, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_mouse_rel(int dx, int dy) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    MouseAbsReq r{dx, dy};
    if (send_msg(in_pipe_, Op::MouseRel, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_mouse_button(uint8_t button, bool down) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    MouseButtonReq r{button, down ? uint8_t{1} : uint8_t{0}};
    if (send_msg(in_pipe_, Op::MouseButton, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_mouse_wheel(float dx, float dy) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    MouseWheelReq r{dx, dy};
    if (send_msg(in_pipe_, Op::MouseWheel, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_key_scancode(uint16_t scancode, bool extended, bool down) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    KeyScancodeReq r{scancode, extended ? uint8_t{1} : uint8_t{0}, down ? uint8_t{1} : uint8_t{0}};
    if (send_msg(in_pipe_, Op::KeyScancode, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_key_vk(uint16_t vk, uint16_t scancode, bool down) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    KeyVkReq r{vk, scancode, down ? uint8_t{1} : uint8_t{0}};
    if (send_msg(in_pipe_, Op::KeyVk, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

bool SecureDesktopClient::send_key_unicode(uint32_t codepoint) {
    std::lock_guard lock(in_mu_);
    if (!ensure_connected(in_pipe_, in_mu_)) return false;
    KeyUnicodeReq r{codepoint};
    if (send_msg(in_pipe_, Op::KeyUnicode, &r, sizeof(r))) return true;
    drop_pipe(in_pipe_);
    return false;
}

}  // namespace dm

#include "capture/wgc_capture.h"

#include <d3d11_4.h>
#include <roapi.h>
#include <windows.foundation.h>
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <windows.graphics.directx.direct3d11.interop.h>
#include <winstring.h>
#include <wrl/event.h>

#include <algorithm>
#include <chrono>

#include "core/log.h"

namespace dm {
namespace {

namespace WGC = ABI::Windows::Graphics::Capture;
namespace WGD = ABI::Windows::Graphics::DirectX;
namespace WGD11 = ABI::Windows::Graphics::DirectX::Direct3D11;
namespace WF = ABI::Windows::Foundation;

using FrameArrivedHandler = WF::ITypedEventHandler<WGC::Direct3D11CaptureFramePool*, IInspectable*>;
using ItemClosedHandler = WF::ITypedEventHandler<WGC::GraphicsCaptureItem*, IInspectable*>;

HMONITOR find_hmonitor(const std::wstring& gdi_name) {
    struct Search {
        const std::wstring& target;
        HMONITOR found = nullptr;
    } s{gdi_name};
    EnumDisplayMonitors(
        nullptr, nullptr,
        [](HMONITOR hm, HDC, LPRECT, LPARAM lp) -> BOOL {
            auto* st = reinterpret_cast<Search*>(lp);
            MONITORINFOEXW mi{};
            mi.cbSize = sizeof(mi);
            if (GetMonitorInfoW(hm, &mi) && st->target == mi.szDevice) {
                st->found = hm;
                return FALSE;
            }
            return TRUE;
        },
        reinterpret_cast<LPARAM>(&s));
    return s.found;
}

class ScopedHString {
public:
    explicit ScopedHString(const wchar_t* s) {
        WindowsCreateStringReference(s, static_cast<UINT32>(wcslen(s)), &hdr_, &hs_);
    }
    HSTRING get() const { return hs_; }

private:
    HSTRING_HEADER hdr_{};
    HSTRING hs_ = nullptr;
};

HRESULT make_d3d_device_interop(IDXGIDevice* dxgi_dev, IInspectable** out) {
    using Fn = HRESULT(WINAPI*)(IDXGIDevice*, IInspectable**);
    static Fn fn = []() -> Fn {
        HMODULE d3d = GetModuleHandleW(L"d3d11.dll");
        if (!d3d) d3d = LoadLibraryExW(L"d3d11.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return d3d ? reinterpret_cast<Fn>(GetProcAddress(d3d, "CreateDirect3D11DeviceFromDXGIDevice")) : nullptr;
    }();
    return fn ? fn(dxgi_dev, out) : E_NOTIMPL;
}

void close_frame(WGC::IDirect3D11CaptureFrame* f) {
    if (!f) return;
    ComPtr<WF::IClosable> c;
    if (SUCCEEDED(f->QueryInterface(IID_PPV_ARGS(&c)))) c->Close();
}

}  // namespace

struct WgcCapture::RuntimeState {
    ComPtr<WGD11::IDirect3DDevice> d3d_dev;
    ComPtr<WGC::IGraphicsCaptureItem> item;
    ComPtr<WGC::IDirect3D11CaptureFramePool> pool;
    ComPtr<WGC::IGraphicsCaptureSession> session;
    ComPtr<WGC::IDirect3D11CaptureFrame> latest_frame;
    EventRegistrationToken arrived_tok{};
    EventRegistrationToken closed_tok{};
    bool has_arrived = false;
    bool has_closed = false;
};

WgcCapture::~WgcCapture() {
    shutdown();
}

bool WgcCapture::is_supported() {
    (void)RoInitialize(RO_INIT_MULTITHREADED);
    ComPtr<WGC::IGraphicsCaptureSessionStatics> statics;
    ScopedHString cls(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureSession);
    if (FAILED(RoGetActivationFactory(cls.get(), IID_PPV_ARGS(&statics)))) return false;
    boolean supported = FALSE;
    return SUCCEEDED(statics->IsSupported(&supported)) && supported;
}

bool WgcCapture::init(const std::wstring& gdi_name, ID3D11Device* existing_device) {
    shutdown();
    closed_ = false;
    arrived_seq_ = handled_seq_ = 0;
    includes_cursor_ = false;

    const HRESULT ro_hr = RoInitialize(RO_INIT_MULTITHREADED);
    if (FAILED(ro_hr) && ro_hr != RPC_E_CHANGED_MODE) {
        DM_LOGW("WGC: RoInitialize failed %s", hr_string(ro_hr).c_str());
        return false;
    }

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
        DM_LOGE("WGC: no DXGI output for %s", to_utf8(gdi_name).c_str());
        return false;
    }
    adapter_->GetDesc1(&adapter_desc_);

    if (existing_device) {
        device_ = existing_device;
        device_->GetImmediateContext(&context_);
    } else {
        const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0};
        const UINT flags = D3D11_CREATE_DEVICE_BGRA_SUPPORT | D3D11_CREATE_DEVICE_VIDEO_SUPPORT;
        HRESULT hr = D3D11CreateDevice(adapter_.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, flags, levels,
                                       ARRAYSIZE(levels), D3D11_SDK_VERSION, &device_, nullptr, &context_);
        if (FAILED(hr)) {
            DM_LOGW("WGC: D3D11CreateDevice failed %s", hr_string(hr).c_str());
            return false;
        }
        ComPtr<ID3D11Multithread> mt;
        if (SUCCEEDED(context_.As(&mt))) mt->SetMultithreadProtected(TRUE);
        ComPtr<IDXGIDevice1> dxgi_dev1;
        if (SUCCEEDED(device_.As(&dxgi_dev1))) dxgi_dev1->SetMaximumFrameLatency(1);
    }

    rt_ = new RuntimeState();
    ComPtr<IInspectable> d3d_insp;
    ComPtr<IDXGIDevice> dxgi_dev;
    HRESULT hr = S_OK;
    if (FAILED(device_.As(&dxgi_dev)) || FAILED(hr = make_d3d_device_interop(dxgi_dev.Get(), &d3d_insp)) ||
        FAILED(hr = d3d_insp.As(&rt_->d3d_dev))) {
        DM_LOGW("WGC: CreateDirect3D11DeviceFromDXGIDevice failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    ComPtr<IGraphicsCaptureItemInterop> item_interop;
    ScopedHString item_cls(RuntimeClass_Windows_Graphics_Capture_GraphicsCaptureItem);
    if (FAILED(hr = RoGetActivationFactory(item_cls.get(), IID_PPV_ARGS(&item_interop)))) {
        DM_LOGW("WGC: item activation factory failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    // Freshly enabled virtual displays (MttVDD) can take ~50-200ms before DWM binds an HMONITOR
    // that CreateForMonitor accepts (otherwise returning E_INVALIDARG / 0x80070057).
    HMONITOR hmon = nullptr;
    for (int attempt = 0; attempt < 6; ++attempt) {
        hmon = find_hmonitor(gdi_name);
        if (hmon) {
            hr = item_interop->CreateForMonitor(hmon, IID_PPV_ARGS(&rt_->item));
            if (SUCCEEDED(hr) && rt_->item) break;
        } else {
            hr = E_INVALIDARG;
        }
        if (attempt < 5) Sleep(50);
    }
    if (FAILED(hr) || !rt_->item) {
        DM_LOGW("WGC: CreateForMonitor failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    ABI::Windows::Graphics::SizeInt32 item_size{};
    if (FAILED(hr = rt_->item->get_Size(&item_size)) || item_size.Width <= 0 || item_size.Height <= 0) {
        DM_LOGW("WGC: invalid capture item size (%dx%d, %s)", item_size.Width, item_size.Height, hr_string(hr).c_str());
        shutdown();
        return false;
    }
    width_ = static_cast<uint32_t>(item_size.Width);
    height_ = static_cast<uint32_t>(item_size.Height);

    ComPtr<WGC::IDirect3D11CaptureFramePoolStatics2> pool_statics;
    ScopedHString pool_cls(RuntimeClass_Windows_Graphics_Capture_Direct3D11CaptureFramePool);
    if (FAILED(hr = RoGetActivationFactory(pool_cls.get(), IID_PPV_ARGS(&pool_statics))) ||
        FAILED(hr = pool_statics->CreateFreeThreaded(rt_->d3d_dev.Get(),
                                                     WGD::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, item_size,
                                                     &rt_->pool))) {
        DM_LOGW("WGC: CreateFreeThreaded failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    // Drain incoming frames immediately on the FrameArrived callback so the pool never fills
    // and blocks DWM, keeping only the single newest unconsumed frame.
    auto on_arrived = Microsoft::WRL::Callback<FrameArrivedHandler>(
        [this](WGC::IDirect3D11CaptureFramePool* pool, IInspectable*) -> HRESULT {
            ComPtr<WGC::IDirect3D11CaptureFrame> newest;
            for (;;) {
                ComPtr<WGC::IDirect3D11CaptureFrame> f;
                if (FAILED(pool->TryGetNextFrame(&f)) || !f) break;
                if (newest) close_frame(newest.Get());
                newest = std::move(f);
            }
            if (!newest) return S_OK;
            ComPtr<WGC::IDirect3D11CaptureFrame> prev;
            {
                std::lock_guard lock(mu_);
                if (closed_ || !rt_) {
                    close_frame(newest.Get());
                    return S_OK;
                }
                prev = std::move(rt_->latest_frame);
                rt_->latest_frame = std::move(newest);
                ++arrived_seq_;
            }
            cv_.notify_all();
            if (prev) close_frame(prev.Get());
            return S_OK;
        });
    if (SUCCEEDED(rt_->pool->add_FrameArrived(on_arrived.Get(), &rt_->arrived_tok))) rt_->has_arrived = true;

    auto on_closed = Microsoft::WRL::Callback<ItemClosedHandler>(
        [this](WGC::IGraphicsCaptureItem*, IInspectable*) -> HRESULT {
            {
                std::lock_guard lock(mu_);
                closed_ = true;
            }
            cv_.notify_all();
            return S_OK;
        });
    if (SUCCEEDED(rt_->item->add_Closed(on_closed.Get(), &rt_->closed_tok))) rt_->has_closed = true;

    if (FAILED(hr = rt_->pool->CreateCaptureSession(rt_->item.Get(), &rt_->session))) {
        DM_LOGW("WGC: CreateCaptureSession failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    ComPtr<WGC::IGraphicsCaptureSession2> session2;
    if (SUCCEEDED(rt_->session.As(&session2)) && SUCCEEDED(session2->put_IsCursorCaptureEnabled(TRUE))) {
        includes_cursor_ = true;
    }

    // Best-effort border suppression on Windows 11 (20348+).
    ComPtr<WGC::IGraphicsCaptureSession3> session3;
    if (SUCCEEDED(rt_->session.As(&session3))) session3->put_IsBorderRequired(FALSE);

    // Uncap capture cadence on Windows 11 24H2/25H2+ (26100+): prevents default throttling.
    ComPtr<WGC::IGraphicsCaptureSession5> session5;
    if (SUCCEEDED(rt_->session.As(&session5))) {
        WF::TimeSpan zero{0};
        session5->put_MinUpdateInterval(zero);
    }

    if (FAILED(hr = rt_->session->StartCapture())) {
        DM_LOGW("WGC: StartCapture failed %s", hr_string(hr).c_str());
        shutdown();
        return false;
    }

    DM_LOGI("WGC: %s on \"%s\" %ux%u (cursor=%s)", to_utf8(gdi_name).c_str(), to_utf8(adapter_desc_.Description).c_str(),
            width_, height_, includes_cursor_ ? "dwm" : "off");
    return true;
}

void WgcCapture::shutdown() {
    ComPtr<WGC::IDirect3D11CaptureFrame> pending;
    RuntimeState* rt = nullptr;
    {
        std::lock_guard lock(mu_);
        closed_ = true;
        rt = rt_;
        if (rt_) pending = std::move(rt_->latest_frame);
    }
    cv_.notify_all();
    if (pending) close_frame(pending.Get());

    if (rt) {
        if (rt->pool && rt->has_arrived) {
            rt->pool->remove_FrameArrived(rt->arrived_tok);
            rt->has_arrived = false;
        }
        if (rt->item && rt->has_closed) {
            rt->item->remove_Closed(rt->closed_tok);
            rt->has_closed = false;
        }
        ComPtr<WF::IClosable> closeable;
        if (rt->session && SUCCEEDED(rt->session.As(&closeable))) closeable->Close();
        closeable.Reset();
        if (rt->pool && SUCCEEDED(rt->pool.As(&closeable))) closeable->Close();
        std::lock_guard lock(mu_);
        rt_ = nullptr;
        delete rt;
    }
    context_.Reset();
    device_.Reset();
    adapter_.Reset();
}

WgcCapture::Result WgcCapture::capture(uint32_t timeout_ms, ID3D11Texture2D* copy_to) {
    if (!copy_to) return Result::Error;

    ComPtr<WGC::IDirect3D11CaptureFrame> frame;
    {
        std::unique_lock lock(mu_);
        if (!rt_ || closed_) return Result::Lost;
        if (!rt_->latest_frame) {
            cv_.wait_for(lock, std::chrono::milliseconds(timeout_ms),
                         [&] { return (rt_ && rt_->latest_frame != nullptr) || closed_; });
        }
        if (closed_ || !rt_) return Result::Lost;
        frame = std::move(rt_->latest_frame);
        handled_seq_ = arrived_seq_;
    }

    if (!frame) return Result::Timeout;

    ComPtr<WGD11::IDirect3DSurface> surf;
    ComPtr<Windows::Graphics::DirectX::Direct3D11::IDirect3DDxgiInterfaceAccess> access;
    ComPtr<ID3D11Texture2D> src_tex;
    if (FAILED(frame->get_Surface(&surf)) || FAILED(surf.As(&access)) ||
        FAILED(access->GetInterface(IID_PPV_ARGS(&src_tex)))) {
        close_frame(frame.Get());
        return Result::Error;
    }

    D3D11_TEXTURE2D_DESC sd{};
    src_tex->GetDesc(&sd);
    if (sd.Width != width_ || sd.Height != height_) {
        close_frame(frame.Get());
        DM_LOGI("WGC: monitor resized %ux%u -> %ux%u", width_, height_, sd.Width, sd.Height);
        return Result::Lost;
    }

    context_->CopyResource(copy_to, src_tex.Get());
    close_frame(frame.Get());
    return Result::Frame;
}

}  // namespace dm

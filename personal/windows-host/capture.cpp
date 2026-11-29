#include "capture.hpp"

#include "frame_slot.hpp"

#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>

namespace jlh {

namespace {

template <class T>
void release(T*& p) {
    if (p) { p->Release(); p = nullptr; }
}

// "dda.acquire hr=0x887a0026 (access_lost)": the name when capture_output.hpp knows it.
std::string hr(const char* what, HRESULT h) {
    char b[128];
    const char* name = dxgiErrorName(static_cast<uint32_t>(h));
    std::snprintf(b, sizeof(b), name ? "%s hr=0x%08lx (%s)" : "%s hr=0x%08lx", what, static_cast<unsigned long>(h),
                  name);
    return b;
}

HRESULT makeStaging(ID3D11Device* device, UINT w, UINT h, ID3D11Texture2D** out) {
    D3D11_TEXTURE2D_DESC sd{};
    sd.Width = w;
    sd.Height = h;
    sd.MipLevels = 1;
    sd.ArraySize = 1;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    return device->CreateTexture2D(&sd, nullptr, out);
}

std::string narrow(const wchar_t* w) {
    std::string s;
    for (; *w; ++w) s.push_back(*w < 128 ? char(*w) : '?');
    return s;
}

// Every adapter's outputs, in DXGI's order (2026-11-29). Holds a reference
// to each output and its adapter until it goes.
struct DxgiOutputs {
    std::vector<OutputEntry> entries;
    std::vector<IDXGIAdapter1*> adapters;  // one per entry
    std::vector<IDXGIOutput*> outputs;     // one per entry

    DxgiOutputs() = default;
    DxgiOutputs(const DxgiOutputs&) = delete;
    DxgiOutputs& operator=(const DxgiOutputs&) = delete;
    ~DxgiOutputs() {
        for (auto*& a : adapters) release(a);
        for (auto*& o : outputs) release(o);
    }

    // A new factory each time: one made before a display change lists the
    // outputs as they were. Empty, or the error.
    std::string enumerate() {
        IDXGIFactory1* factory = nullptr;
        const HRESULT h = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
        if (FAILED(h)) return hr("dda.factory", h);
        IDXGIAdapter1* adapter = nullptr;
        for (UINT a = 0; SUCCEEDED(factory->EnumAdapters1(a, &adapter)); ++a) {
            DXGI_ADAPTER_DESC1 ad{};
            adapter->GetDesc1(&ad);
            IDXGIOutput* output = nullptr;
            for (UINT i = 0; SUCCEEDED(adapter->EnumOutputs(i, &output)); ++i) {
                DXGI_OUTPUT_DESC od{};
                output->GetDesc(&od);
                OutputEntry e;
                e.adapter = narrow(ad.Description);
                e.device = narrow(od.DeviceName);
                e.attached = od.AttachedToDesktop != FALSE;
                e.left = int(od.DesktopCoordinates.left);
                e.top = int(od.DesktopCoordinates.top);
                e.width = int(od.DesktopCoordinates.right - od.DesktopCoordinates.left);
                e.height = int(od.DesktopCoordinates.bottom - od.DesktopCoordinates.top);
                e.adapterLuid = (uint64_t(uint32_t(ad.AdapterLuid.HighPart)) << 32) | ad.AdapterLuid.LowPart;
                entries.push_back(e);
                adapter->AddRef();
                adapters.push_back(adapter);
                outputs.push_back(output);  // this entry's reference
                output = nullptr;
            }
            release(adapter);
        }
        release(factory);
        return {};
    }
};

}  // namespace

bool listDxgiOutputs(std::vector<OutputEntry>& out, std::string& error) {
    DxgiOutputs d;
    error = d.enumerate();
    out = d.entries;
    return error.empty();
}

struct ScreenCapture::Impl {
    CaptureMode backend = CaptureMode::Auto;  // Auto = none open
    std::string description;
    // DDA
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    IDXGIOutputDuplication* dup = nullptr;
    ID3D11Texture2D* staging = nullptr;
    bool frameHeld = false;
    bool mapped = false;
    bool staged = false;  // staging holds the frame acquire() last returned 1 for (repeat())
    const uint8_t* mappedBits = nullptr;
    size_t mappedPitch = 0;
    int w = 0, h = 0;
    int left = 0, top = 0;  // DesktopCoordinates of the output (GDI: the primary screen, 0,0)
    // GDI
    HDC screenDc = nullptr, memDc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previousBitmap = nullptr;  // memDc's own bitmap, put back before DeleteObject
    void* bits = nullptr;
};

ScreenCapture::ScreenCapture() = default;
ScreenCapture::~ScreenCapture() { close(); }

const char* ScreenCapture::backend() const {
    if (!impl_) return "none";
    return impl_->backend == CaptureMode::Dda ? "dda" : impl_->backend == CaptureMode::Gdi ? "gdi" : "none";
}

std::string ScreenCapture::describe() const { return impl_ ? impl_->description : std::string(); }

DesktopRect ScreenCapture::desktopRect() const {
    if (!impl_ || impl_->backend == CaptureMode::Auto) return DesktopRect{};
    return DesktopRect{impl_->left, impl_->top, impl_->w, impl_->h};
}

void ScreenCapture::close() {
    if (!impl_) return;
    if (impl_->mapped) impl_->ctx->Unmap(impl_->staging, 0);
    if (impl_->frameHeld) impl_->dup->ReleaseFrame();
    release(impl_->staging);
    release(impl_->dup);
    release(impl_->ctx);
    release(impl_->device);
    if (impl_->previousBitmap) SelectObject(impl_->memDc, impl_->previousBitmap);
    if (impl_->bitmap) DeleteObject(impl_->bitmap);
    if (impl_->memDc) DeleteDC(impl_->memDc);
    if (impl_->screenDc) ReleaseDC(nullptr, impl_->screenDc);
    delete impl_;
    impl_ = nullptr;
}


bool ScreenCapture::open(CaptureMode mode, std::string& error) {
    close();
    impl_ = new Impl;
    std::string ddaError;
    if (mode == CaptureMode::Auto && !ddaUnusable_.empty()) ddaError = "dda.disabled " + ddaUnusable_;
    else if (mode != CaptureMode::Gdi) {
        // 2026-11-29: every adapter's outputs, then the one --capture-output
        // names (the first when it names none, as before); once one was
        // found, only that one (OutputChoice).
        DxgiOutputs outs;
        ddaError = outs.enumerate();
        int pick = -1;
        if (ddaError.empty() && (pick = ddaOutput_.pick(outs.entries)) < 0) ddaError = ddaOutput_.missing(outs.entries);
        if (pick >= 0) {
            const OutputEntry& e = outs.entries[size_t(pick)];
            IDXGIAdapter1* adapter = outs.adapters[size_t(pick)];
            IDXGIOutput* output = outs.outputs[size_t(pick)];
            impl_->description = "adapter=\"" + e.adapter + "\" output=\"" + e.device + "\" index=" +
                                 std::to_string(pick) + " outputs=" + std::to_string(outs.entries.size()) +
                                 " luid=" + luidText(e.adapterLuid) + (ddaOutput_.pinned() ? " pinned" : "");
            impl_->left = e.left;
            impl_->top = e.top;
            const D3D_FEATURE_LEVEL levels[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
            HRESULT h = D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                          levels, UINT(std::size(levels)), D3D11_SDK_VERSION, &impl_->device, nullptr,
                                          &impl_->ctx);
            IDXGIOutput1* out1 = nullptr;
            if (FAILED(h)) ddaError = hr("dda.device", h);
            else if (FAILED(h = output->QueryInterface(IID_PPV_ARGS(&out1)))) ddaError = hr("dda.output1", h);
            else if (FAILED(h = out1->DuplicateOutput(impl_->device, &impl_->dup))) ddaError = hr("dda.duplicate", h);
            release(out1);
            DXGI_OUTDUPL_DESC dd{};
            if (impl_->dup) impl_->dup->GetDesc(&dd);
            // DDA hands back the unrotated scan-out image. H1 does not rotate
            // it: a rotated screen goes to GDI (Auto) or fails (Dda).
            if (impl_->dup && dd.Rotation != DXGI_MODE_ROTATION_IDENTITY &&
                dd.Rotation != DXGI_MODE_ROTATION_UNSPECIFIED) {
                ddaError = "dda.rotated rotation=" + std::to_string(int(dd.Rotation));
                release(impl_->dup);
            }
            // Staging is made here so a device that cannot make one sends Auto
            // to GDI; acquire() remakes it if a frame comes back another size.
            if (impl_->dup && FAILED(h = makeStaging(impl_->device, dd.ModeDesc.Width, dd.ModeDesc.Height,
                                                     &impl_->staging))) {
                ddaError = hr("dda.staging", h);
                release(impl_->dup);
            }
            if (impl_->dup) {
                impl_->w = int(dd.ModeDesc.Width);
                impl_->h = int(dd.ModeDesc.Height);
                impl_->backend = CaptureMode::Dda;
                return true;
            }
        }
        release(impl_->ctx);
        release(impl_->device);
        if (mode == CaptureMode::Dda) {
            error = ddaError;
            close();
            return false;
        }
    }
    // GDI fallback: the primary screen.
    impl_->left = 0;
    impl_->top = 0;
    impl_->w = GetSystemMetrics(SM_CXSCREEN);
    impl_->h = GetSystemMetrics(SM_CYSCREEN);
    impl_->screenDc = GetDC(nullptr);
    impl_->memDc = impl_->screenDc ? CreateCompatibleDC(impl_->screenDc) : nullptr;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = impl_->w;
    bi.bmiHeader.biHeight = -impl_->h;  // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    if (impl_->memDc && impl_->w > 0 && impl_->h > 0)
        impl_->bitmap = CreateDIBSection(impl_->memDc, &bi, DIB_RGB_COLORS, &impl_->bits, nullptr, 0);
    if (!impl_->bitmap) {
        error = (ddaError.empty() ? std::string() : ddaError + "; ") + "gdi.open failed";
        close();
        return false;
    }
    impl_->previousBitmap = SelectObject(impl_->memDc, impl_->bitmap);
    if (!impl_->previousBitmap || impl_->previousBitmap == HGDI_ERROR) {
        impl_->previousBitmap = nullptr;
        error = (ddaError.empty() ? std::string() : ddaError + "; ") + "gdi.select failed";
        close();
        return false;
    }
    impl_->description = (ddaError.empty() ? std::string() : "dda_unavailable=\"" + ddaError + "\" ") + "gdi primary" +
                         (gdiCaptureBlt_ ? " captureblt=on" : " captureblt=off");
    impl_->backend = CaptureMode::Gdi;
    return true;
}

int ScreenCapture::acquire(int timeoutMs, CapturedFrame& out, std::string& error) {
    if (!impl_) { error = "capture.not_open"; return -1; }
    Impl& m = *impl_;
    if (m.backend == CaptureMode::Gdi) {
        // GDI has no change signal: every call is a new frame; the caller paces.
        (void)timeoutMs;
        if (GetSystemMetrics(SM_CXSCREEN) != m.w || GetSystemMetrics(SM_CYSCREEN) != m.h) {
            error = "gdi.size_changed";
            return -1;
        }
        if (!BitBlt(m.memDc, 0, 0, m.w, m.h, m.screenDc, 0, 0, SRCCOPY | (gdiCaptureBlt_ ? CAPTUREBLT : 0))) {
            error = "gdi.bitblt failed err=" + std::to_string(GetLastError());
            return -1;
        }
        GdiFlush();
        out.bgra = static_cast<const uint8_t*>(m.bits);
        out.width = m.w;
        out.height = m.h;
        out.stride = size_t(m.w) * 4;
        return 1;
    }
    if (m.mapped) { m.ctx->Unmap(m.staging, 0); m.mapped = false; }
    if (m.frameHeld) { m.dup->ReleaseFrame(); m.frameHeld = false; }
    // Every exit below with 0 leaves the staging copy as it was (repeat()).
    DXGI_OUTDUPL_FRAME_INFO fi{};
    IDXGIResource* res = nullptr;
    HRESULT h = m.dup->AcquireNextFrame(UINT(timeoutMs), &fi, &res);
    if (h == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (FAILED(h)) { error = hr("dda.acquire", h); return -1; }
    m.frameHeld = true;
    if (fi.LastPresentTime.QuadPart == 0) {  // pointer-only update: no new pixels
        release(res);
        return 0;
    }
    ID3D11Texture2D* tex = nullptr;
    h = res->QueryInterface(IID_PPV_ARGS(&tex));
    release(res);
    if (FAILED(h)) { error = hr("dda.texture", h); return -1; }
    // CopyResource needs identical shapes: size the staging texture from
    // the frame DDA actually returned, not from the mode description.
    D3D11_TEXTURE2D_DESC td{};
    tex->GetDesc(&td);
    // These two would fail the same way after a reopen: mark DDA unusable
    // so Auto moves to GDI instead of reopening DDA forever.
    if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        error = ddaUnusable_ = "dda.format " + std::to_string(int(td.Format));
        release(tex);
        return -1;
    }
    if (int(td.Width) != m.w || int(td.Height) != m.h) {
        m.staged = false;
        release(m.staging);
        h = makeStaging(m.device, td.Width, td.Height, &m.staging);
        if (FAILED(h)) {
            error = ddaUnusable_ = hr("dda.staging", h);
            release(tex);
            return -1;
        }
        m.w = int(td.Width);
        m.h = int(td.Height);
    }
    m.ctx->CopyResource(m.staging, tex);
    m.ctx->Flush();  // submit the copy now: repeat() polls for it instead of waiting in Map
    release(tex);
    m.staged = true;
    return repeat(out, error);
}

int ScreenCapture::repeat(CapturedFrame& out, std::string& error) {
    if (!impl_ || impl_->backend != CaptureMode::Dda || !impl_->staged) return 0;
    Impl& m = *impl_;
    if (!m.mapped) {
        // 2026-11-29 (review of #86): DO_NOT_WAIT, tried again until the
        // copy is done or the capture thread stops, never a blocking Map.
        D3D11_MAPPED_SUBRESOURCE map{};
        HRESULT h = S_OK;
        const bool done = pollUntil(
            [&] {
                h = m.ctx->Map(m.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &map);
                return h != DXGI_ERROR_WAS_STILL_DRAWING;
            },
            stop_, std::chrono::milliseconds(20), std::chrono::milliseconds(1));
        if (!done) return 0;  // stopped
        if (FAILED(h)) { error = hr("dda.map", h); return -1; }
        m.mapped = true;
        m.mappedBits = static_cast<const uint8_t*>(map.pData);
        m.mappedPitch = map.RowPitch;
    }
    out.bgra = m.mappedBits;
    out.width = m.w;
    out.height = m.h;
    out.stride = m.mappedPitch;
    return 1;
}

}  // namespace jlh

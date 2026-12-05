#include "capture.hpp"

#include "capture_rotation.hpp"
#include "desktop_gate_win.hpp"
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

// QueryPerformanceCounter in microseconds (CapturedFrame::captureUs): the
// clock of MRA1 audio's capture times (LoopbackSource::nowUs).
uint64_t qpcFrequency() {
    static const uint64_t freq = [] {
        LARGE_INTEGER f{};
        return QueryPerformanceFrequency(&f) ? uint64_t(f.QuadPart) : uint64_t(0);
    }();
    return freq;
}

uint64_t qpcTicks() {
    LARGE_INTEGER c{};
    QueryPerformanceCounter(&c);
    return uint64_t(c.QuadPart);
}

uint64_t luidOf(const LUID& l) { return (uint64_t(uint32_t(l.HighPart)) << 32) | l.LowPart; }

// The active display paths (2026-11-30, review of #86 r2): each one's GDI
// source name and its target, the monitor that source is shown on, for
// OutputChoice. Empty and the error when any of it cannot be read: a cloned
// source whose second path was left out would look like one on a single
// monitor.
std::string queryDisplayPaths(std::vector<DisplayPath>& out) {
    out.clear();
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    std::vector<DISPLAYCONFIG_MODE_INFO> modes;
    LONG r = ERROR_INSUFFICIENT_BUFFER;
    // A display that comes between the two calls makes the buffers short.
    for (int tries = 0; tries < 3 && r == ERROR_INSUFFICIENT_BUFFER; ++tries) {
        UINT32 np = 0, nm = 0;
        r = GetDisplayConfigBufferSizes(QDC_ONLY_ACTIVE_PATHS, &np, &nm);
        if (r != ERROR_SUCCESS) break;
        if (np == 0) {
            paths.clear();
            break;
        }
        paths.resize(np);
        modes.resize(nm ? nm : 1);
        r = QueryDisplayConfig(QDC_ONLY_ACTIVE_PATHS, &np, paths.data(), &nm, modes.data(), nullptr);
        if (r == ERROR_SUCCESS) paths.resize(np);
    }
    if (r != ERROR_SUCCESS) return "display_config.query err=" + std::to_string(r);
    for (const DISPLAYCONFIG_PATH_INFO& p : paths) {
        DISPLAYCONFIG_SOURCE_DEVICE_NAME sn{};
        sn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME;
        sn.header.size = sizeof(sn);
        sn.header.adapterId = p.sourceInfo.adapterId;
        sn.header.id = p.sourceInfo.id;
        DISPLAYCONFIG_TARGET_DEVICE_NAME tn{};
        tn.header.type = DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME;
        tn.header.size = sizeof(tn);
        tn.header.adapterId = p.targetInfo.adapterId;
        tn.header.id = p.targetInfo.id;
        if ((r = DisplayConfigGetDeviceInfo(&sn.header)) != ERROR_SUCCESS ||
            (r = DisplayConfigGetDeviceInfo(&tn.header)) != ERROR_SUCCESS) {
            out.clear();
            return "display_config.name err=" + std::to_string(r);
        }
        DisplayPath d;
        d.source = narrow(sn.viewGdiDeviceName);
        d.target.adapterLuid = luidOf(p.targetInfo.adapterId);
        d.target.id = p.targetInfo.id;
        d.target.monitor = narrow(tn.monitorDevicePath);
        // Set only with edidIdsValid (review of #86 r3). They name the
        // model, not the monitor: compared along with the path, never
        // instead of it (review of #86 r4).
        d.target.edidIds = tn.flags.edidIdsValid != 0;
        if (d.target.edidIds) {
            d.target.edidManufacturer = tn.edidManufactureId;
            d.target.edidProduct = tn.edidProductCodeId;
        }
        out.push_back(std::move(d));
    }
    return {};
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
    // outputs as they were. Then each output's monitors (attachTargets()),
    // read after the outputs: a change between the two is a mode change,
    // which loses the duplication opened on them, and the reopen reads both
    // again. Empty, or the error; displayConfigError gets the error of the
    // monitors, whose outputs then have none.
    std::string enumerate(std::string& displayConfigError) {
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
                e.adapterLuid = luidOf(ad.AdapterLuid);
                entries.push_back(e);
                adapter->AddRef();
                adapters.push_back(adapter);
                outputs.push_back(output);  // this entry's reference
                output = nullptr;
            }
            release(adapter);
        }
        release(factory);
        std::vector<DisplayPath> paths;
        displayConfigError = queryDisplayPaths(paths);
        attachTargets(entries, paths);
        return {};
    }
};

// The GDI device `device` as Windows has it now (review of #100 r3): its
// mode (EnumDisplaySettingsEx; present is false when it has none: gone),
// then the monitors its source is on, from the same display paths
// DxgiOutputs::enumerate() gives the outputs (attachTargets()), so the two
// compare like with like (gdiOpenCheck(), gdiFrameCheck()).
GdiOutputState readGdiOutput(const std::string& device) {
    GdiOutputState s;
    DEVMODEA dm{};
    dm.dmSize = sizeof(dm);
    if (!EnumDisplaySettingsExA(device.c_str(), ENUM_CURRENT_SETTINGS, &dm, 0)) return s;
    s.present = true;
    s.left = int(dm.dmPosition.x);
    s.top = int(dm.dmPosition.y);
    s.width = int(dm.dmPelsWidth);
    s.height = int(dm.dmPelsHeight);
    s.orientation = (dm.dmFields & DM_DISPLAYORIENTATION) ? int(dm.dmDisplayOrientation) : 0;
    std::vector<DisplayPath> paths;
    s.targetsError = queryDisplayPaths(paths);
    s.targets = targetsOf(device, paths);
    return s;
}

}  // namespace

bool listDxgiOutputs(std::vector<OutputEntry>& out, std::string& error, std::string& displayConfigError) {
    DxgiOutputs d;
    error = d.enumerate(displayConfigError);
    out = d.entries;
    return error.empty();
}

std::string checkGdiOutput(const OutputEntry& e, const std::string& displayConfigError, GdiOutputState& state,
                           double& readUs) {
    const uint64_t before = qpcTicks();
    state = readGdiOutput(e.device);
    const uint64_t freq = qpcFrequency();
    readUs = freq ? double(qpcTicks() - before) * 1e6 / double(freq) : 0.0;
    return gdiOpenCheck(e, displayConfigError, state);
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
    // H7a, review of #102 r2: the desktop gate's count of closings when the
    // staging copy was made (desktop_gate_win.hpp; 0 with the gate off).
    // repeat() hands the copy out only while the count is the same.
    uint64_t stagedClosings = 0;
    const uint8_t* mappedBits = nullptr;
    size_t mappedPitch = 0;
    // #99: the output's rotation, the scan-out size and the turned picture
    // (capture_rotation.hpp). On a rotated output repeat() turns the mapped
    // copy into the caller's CapturedFrame::turnInto, or else into `turned`
    // once per frame.
    DdaGeometry geo;
    std::vector<uint8_t> turned;
    bool turnedValid = false;
    // GDI: the primary screen, or (review of #100 r2) the output DDA had,
    // at its place on the virtual desktop; gdiDevice names that output
    // ("" on the primary screen) and gdiState is that output as open()
    // checked it (review of #100 r3): w, h, left and top are its rectangle.
    int w = 0, h = 0;
    int left = 0, top = 0;
    std::string gdiDevice;
    GdiOutputState gdiState;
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
    if (impl_->backend == CaptureMode::Dda) return impl_->geo.desktopRect();
    return DesktopRect{impl_->left, impl_->top, impl_->w, impl_->h};
}

void ScreenCapture::newStream() { ddaOutput_.newStream(); }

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
    // 2026-11-29: every adapter's outputs, then the one --capture-output
    // names (the first when it names none, as before); once one was found,
    // only that one, on the same monitor (OutputChoice). Read in Auto even
    // when DDA is not tried (review of #100 r2): GDI then finds the output
    // DDA had in them.
    DxgiOutputs outs;
    std::string outsError, displayConfigError;
    if (mode != CaptureMode::Gdi) outsError = outs.enumerate(displayConfigError);
    if (mode == CaptureMode::Auto && !ddaUnusable_.empty()) ddaError = "dda.disabled " + ddaUnusable_;
    else if (mode != CaptureMode::Gdi) {
        ddaError = outsError;
        int pick = -1;
        if (ddaError.empty() && (pick = ddaOutput_.pick(outs.entries)) < 0) {
            ddaError = ddaOutput_.missing(outs.entries);
            if (!displayConfigError.empty()) ddaError += " " + displayConfigError;
        }
        if (pick >= 0) {
            const OutputEntry& e = outs.entries[size_t(pick)];
            IDXGIAdapter1* adapter = outs.adapters[size_t(pick)];
            IDXGIOutput* output = outs.outputs[size_t(pick)];
            const std::string head = "adapter=\"" + e.adapter + "\" output=\"" + e.device + "\" index=" +
                                     std::to_string(pick) + " outputs=" + std::to_string(outs.entries.size()) +
                                     " luid=" + luidText(e.adapterLuid);
            std::string tail;
            for (const DisplayTarget& tg : e.targets) tail += " target=" + targetText(tg);
            if (ddaOutput_.pinned()) tail += " pinned";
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
            // #99: DDA hands back the unrotated scan-out image. Its rotation
            // is read here, on every open (so again after a rotation
            // mid-session lost the duplication), never set by hand, and
            // repeat() turns each frame to the desktop.
            static_assert(DXGI_MODE_ROTATION_UNSPECIFIED == 0 && DXGI_MODE_ROTATION_IDENTITY == 1 &&
                              DXGI_MODE_ROTATION_ROTATE90 == 2 && DXGI_MODE_ROTATION_ROTATE180 == 3 &&
                              DXGI_MODE_ROTATION_ROTATE270 == 4,
                          "rotationFromDxgi() takes DXGI_MODE_ROTATION values");
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);
            Rotation rot = Rotation::R0;
            if (impl_->dup && !rotationFromDxgi(int(dd.Rotation), int(od.Rotation), rot)) {
                ddaError = "dda.rotation_unknown rotation=" + std::to_string(int(dd.Rotation)) +
                           " output_rotation=" + std::to_string(int(od.Rotation));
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
                impl_->geo.open(rot, int(dd.ModeDesc.Width), int(dd.ModeDesc.Height),
                                DesktopRect{e.left, e.top, e.width, e.height});
                impl_->description = head + " rotation=" + std::to_string(rotationDegrees(rot)) + tail;
                impl_->backend = CaptureMode::Dda;
                ddaOutput_.opened(e);  // review of #100 r2: the stream keeps to this output
                ddaRecovery_.ddaOpened();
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
    // Auto: what instead of DDA (autoFallback()). Review of #100: DDA worked
    // before (a rotation's mode change still settling, say), so the caller
    // opens again, DDA first. Review of #100 r2: then GDI on the output DDA
    // had, or no capture while that output is not there, never another
    // monitor; the primary screen only when DDA opened on none in this
    // stream. --capture gdi: the primary screen, as before.
    int gdiOutput = -1;
    if (mode == CaptureMode::Auto) {
        const AutoFallback fb = autoFallback(ddaRecovery_, ddaUnusable_.empty(), ddaOutput_, outs.entries);
        switch (fb.kind) {
        case AutoFallback::Kind::RetryDda:
            error = ddaError + " dda.retry=" + std::to_string(ddaRecovery_.failures()) + "/" +
                    std::to_string(DdaRecovery::kRetries);
            close();
            return false;
        case AutoFallback::Kind::NoOutput:
            error = ddaError + "; " + gdiNoOutput(ddaOutput_);  // review of #100 r5: or gdi.output_unverified
            if (!outsError.empty() && outsError != ddaError) error += " " + outsError;
            close();
            return false;
        case AutoFallback::Kind::GdiOutput: gdiOutput = fb.index; break;
        case AutoFallback::Kind::GdiPrimary: break;
        }
    }
    if (gdiOutput >= 0) {
        // The output's desktop, as the user sees it: GDI needs no turn.
        // Review of #100 r3: read again for GDI, and captured only as it is
        // the entry find() matched to the pin (same place, size and
        // monitors, and r4: both reads say which monitors); the rectangle
        // comes from that checked read. Anything else (moved between the
        // two reads, monitors not said): the caller opens again.
        const OutputEntry& e = outs.entries[size_t(gdiOutput)];
        GdiOutputState now = readGdiOutput(e.device);
        const std::string why = gdiOpenCheck(e, displayConfigError, now);
        if (!why.empty()) {
            error = ddaError + "; " + why;
            close();
            return false;
        }
        impl_->left = now.left;
        impl_->top = now.top;
        impl_->w = now.width;
        impl_->h = now.height;
        impl_->gdiDevice = e.device;
        impl_->gdiState = std::move(now);
    } else {
        // The primary screen.
        impl_->left = 0;
        impl_->top = 0;
        impl_->w = GetSystemMetrics(SM_CXSCREEN);
        impl_->h = GetSystemMetrics(SM_CYSCREEN);
    }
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
    const std::string where =
        impl_->gdiDevice.empty()
            ? std::string("gdi primary")
            : "gdi output=\"" + impl_->gdiDevice + "\" index=" + std::to_string(gdiOutput) + " rect=" +
                  std::to_string(impl_->left) + "," + std::to_string(impl_->top) + " " + std::to_string(impl_->w) +
                  "x" + std::to_string(impl_->h) + " pinned=" + ddaOutput_.pinText();
    impl_->description = (ddaError.empty() ? std::string() : "dda_unavailable=\"" + ddaError + "\" ") + where +
                         (gdiCaptureBlt_ ? " captureblt=on" : " captureblt=off");
    impl_->backend = CaptureMode::Gdi;
    if (mode == CaptureMode::Auto && ddaUnusable_.empty()) {
        ddaRecovery_.gdiOpened(std::chrono::steady_clock::now());
        if (ddaRecovery_.probeWait().count() > 0)
            impl_->description += " dda_probe_in_ms=" + std::to_string(ddaRecovery_.probeWait().count());
    }
    return true;
}

// H7a, review of #102 r2: the gate is closed, which is not "no new frame":
// DDA's staging copy is dropped (it is never handed out again, not even
// after the gate opens: only a frame acquired after that is), and the
// caller is told (gated) so that it does not ask repeat() for it.
static int gateClosed(ID3D11DeviceContext* ctx, ID3D11Texture2D* staging, bool& mapped, bool& staged,
                      bool& turnedValid, CapturedFrame& out) {
    if (mapped) {
        ctx->Unmap(staging, 0);
        mapped = false;
    }
    staged = false;
    turnedValid = false;
    out.gated = true;
    return 0;
}

int ScreenCapture::acquire(int timeoutMs, CapturedFrame& out, std::string& error) {
    if (!impl_) { error = "capture.not_open"; return -1; }
    Impl& m = *impl_;
    out.gated = false;
    if (m.backend == CaptureMode::Gdi) {
        // GDI has no change signal: every call is a new frame; the caller paces.
        (void)timeoutMs;
        // H7a, review of #102 (item 4): nothing from a secure desktop (the
        // UAC prompt, the lock or sign-in screen) while the agent's gate is
        // on: no new frame. Asked before the copy and again after it, so a
        // copy made while the desktop switched is dropped too (review of
        // #102 r2: also when the gate closed and opened again in between).
        uint64_t closings = 0;
        if (!desktopgate::open(closings)) {
            out.gated = true;
            return 0;
        }
        // Auto fell back here after DDA had worked: now and then the caller
        // opens again so DDA is tried first (review of #100).
        if (ddaRecovery_.probeDue(std::chrono::steady_clock::now())) {
            error = "gdi.dda_probe";
            return -1;
        }
        if (m.gdiDevice.empty() &&
            (GetSystemMetrics(SM_CXSCREEN) != m.w || GetSystemMetrics(SM_CYSCREEN) != m.h)) {
            error = "gdi.size_changed";
            return -1;
        }
        const uint64_t before = qpcTicks();
        if (!BitBlt(m.memDc, 0, 0, m.w, m.h, m.screenDc, m.left, m.top, SRCCOPY | (gdiCaptureBlt_ ? CAPTUREBLT : 0))) {
            error = "gdi.bitblt failed err=" + std::to_string(GetLastError());
            return -1;
        }
        GdiFlush();
        const uint64_t after = qpcTicks();
        if (!m.gdiDevice.empty()) {
            // Review of #100 r2 and r3: the output DDA had, read again
            // after the copy. Moved, resized, turned, gone or on other
            // monitors since open() checked it, or (r4) its monitors not
            // said: this frame may hold another part of the desktop, so it
            // is dropped and the caller opens again (DDA first, the pinned
            // output, checked again).
            const std::string why = gdiFrameCheck(m.gdiDevice, m.gdiState, readGdiOutput(m.gdiDevice));
            if (!why.empty()) {
                error = why;
                return -1;
            }
        }
        uint64_t closingsAfter = 0;
        const bool openAfter = desktopgate::open(closingsAfter);
        if (!gateHandOut(openAfter, closings, closingsAfter)) {
            out.gated = true;
            return 0;
        }
        out.bgra = static_cast<const uint8_t*>(m.bits);
        out.width = m.w;
        out.height = m.h;
        out.stride = size_t(m.w) * 4;
        // The middle of the copy: BitBlt reads the screen somewhere in it.
        out.captureUs = qpcTicksToUs(before + (after - before) / 2, qpcFrequency());
        return 1;
    }
    if (m.mapped) { m.ctx->Unmap(m.staging, 0); m.mapped = false; }
    if (m.frameHeld) { m.dup->ReleaseFrame(); m.frameHeld = false; }
    // Every exit below with 0 leaves the staging copy as it was (repeat()),
    // except a closed gate (gateClosed).
    // H7a, review of #102 (item 4): as for GDI, no frame from a secure
    // desktop, asked before the acquire, again before the copy, and (review
    // of #102 r2) in repeat() as the frame is handed out; the count of
    // closings must not move in between.
    uint64_t closings = 0;
    if (!desktopgate::open(closings)) return gateClosed(m.ctx, m.staging, m.mapped, m.staged, m.turnedValid, out);
    DXGI_OUTDUPL_FRAME_INFO fi{};
    IDXGIResource* res = nullptr;
    HRESULT h = m.dup->AcquireNextFrame(UINT(timeoutMs), &fi, &res);
    if (h == DXGI_ERROR_WAIT_TIMEOUT) return 0;
    if (FAILED(h)) { error = hr("dda.acquire", h); return -1; }
    m.frameHeld = true;
    uint64_t closingsAfter = 0;
    const bool openAfter = desktopgate::open(closingsAfter);
    if (!gateHandOut(openAfter, closings, closingsAfter)) {
        release(res);
        return gateClosed(m.ctx, m.staging, m.mapped, m.staged, m.turnedValid, out);
    }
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
    const int srcW = m.geo.sourceWidth(), srcH = m.geo.sourceHeight();
    // These two would fail the same way after a reopen: mark DDA unusable
    // so Auto moves to GDI instead of reopening DDA forever.
    if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM) {
        error = ddaUnusable_ = "dda.format " + std::to_string(int(td.Format));
        release(tex);
        return -1;
    }
    switch (m.geo.frame(int(td.Width), int(td.Height))) {
    case DdaGeometry::Frame::Same: break;
    case DdaGeometry::Frame::Resized:  // the first frame of this open
        m.staged = false;
        release(m.staging);
        h = makeStaging(m.device, td.Width, td.Height, &m.staging);
        if (FAILED(h)) {
            error = ddaUnusable_ = hr("dda.staging", h);
            release(tex);
            return -1;
        }
        break;
    case DdaGeometry::Frame::ModeChanged:
        // #99: a mode change (a rotation among them) that came without
        // ACCESS_LOST. Lost like one: the next open reads the rotation and
        // the sizes again.
        error = "dda.mode_changed from=" + std::to_string(srcW) + "x" + std::to_string(srcH) +
                " to=" + std::to_string(td.Width) + "x" + std::to_string(td.Height);
        release(tex);
        return -1;
    }
    m.ctx->CopyResource(m.staging, tex);
    m.ctx->Flush();  // submit the copy now: repeat() polls for it instead of waiting in Map
    release(tex);
    m.staged = true;
    m.stagedClosings = closings;
    m.turnedValid = false;
    // LastPresentTime is a QueryPerformanceCounter value: when this
    // picture was put on the screen.
    const uint64_t presentUs = qpcTicksToUs(uint64_t(fi.LastPresentTime.QuadPart), qpcFrequency());
    const int r = repeat(out, error);
    if (r == 1) out.captureUs = presentUs;
    return r;
}

int ScreenCapture::repeat(CapturedFrame& out, std::string& error) {
    if (!impl_ || impl_->backend != CaptureMode::Dda || !impl_->staged) return 0;
    Impl& m = *impl_;
    // H7a, review of #102 r2: the copy goes out only while the gate is open
    // and has not closed since the copy was made; else it is dropped.
    uint64_t closings = 0;
    const bool gateOpenNow = desktopgate::open(closings);
    if (!stagedCopyUsable(m.staged, m.stagedClosings, gateOpenNow, closings))
        return gateClosed(m.ctx, m.staging, m.mapped, m.staged, m.turnedValid, out);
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
    const Rotation rot = m.geo.rotation();
    if (rot == Rotation::R0) {
        out.bgra = m.mappedBits;
        out.stride = m.mappedPitch;
    } else {
        // #99: turned on the CPU, straight from the mapped copy. Into the
        // caller's buffer when it gave one (review of #100: the capture
        // thread's grab, so the turned picture is not copied again), else
        // once per frame into `turned`, which a repeat of the frame reuses.
        const size_t row = size_t(m.geo.width()) * 4;
        if (out.turnInto) {
            out.turnInto->resize(row * size_t(m.geo.height()));
            rotateBgra(rot, m.mappedBits, m.geo.sourceWidth(), m.geo.sourceHeight(), m.mappedPitch,
                       out.turnInto->data(), row);
            out.bgra = out.turnInto->data();
        } else {
            if (!m.turnedValid) {
                m.turned.resize(row * size_t(m.geo.height()));
                rotateBgra(rot, m.mappedBits, m.geo.sourceWidth(), m.geo.sourceHeight(), m.mappedPitch,
                           m.turned.data(), row);
                m.turnedValid = true;
            }
            out.bgra = m.turned.data();
        }
        out.stride = row;
    }
    out.width = m.geo.width();
    out.height = m.geo.height();
    out.captureUs = 0;  // an old picture again; acquire() sets it for a new one
    return 1;
}

}  // namespace jlh

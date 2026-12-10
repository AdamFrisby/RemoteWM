// Desktop capture for the native stream on Windows: DXGI Desktop Duplication (damage = dirty + move rects, pointer
// shape from the duplication), with a GDI BitBlt + tile-compare fallback where duplication is unavailable
// (e.g. no WDDM 1.2 driver). Runs on the sender's capture thread only.
#include <winsock2.h>
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>

#include <algorithm>
#include <cstring>

#include "remotewm/base/log.h"
#include "remotewm/stream/packetizer.h"
#include "stream_win.h"

namespace remotewm::host::win {
namespace {

using stream::CursorImage;
using stream::Rect;
constexpr const char* kLog = "host.stream";
constexpr int kTile = 64;
constexpr std::uint16_t kMaxCursor = 128;  // wire limit (CursorShape)

template <typename T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

bool wakerFired(const stream::Waker& w) {
    WSAPOLLFD p{static_cast<SOCKET>(w.fd()), POLLRDNORM, 0};
    return ::WSAPoll(&p, 1, 0) > 0;
}

void premultiply(std::vector<std::uint8_t>& bgra) {
    for (std::size_t i = 0; i + 3 < bgra.size(); i += 4) {
        const unsigned a = bgra[i + 3];
        for (int c = 0; c < 3; ++c) bgra[i + c] = static_cast<std::uint8_t>(bgra[i + c] * a / 255);
    }
}

// DXGI pointer shape -> premultiplied BGRA (cropped to the wire limit). Invert pixels (XOR) become black.
std::optional<CursorImage> convertShape(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si, const std::vector<std::uint8_t>& buf) {
    const bool mono = si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME;
    const std::uint32_t w = si.Width, h = mono ? si.Height / 2 : si.Height;
    if (w == 0 || h == 0) return std::nullopt;
    CursorImage c;
    c.width = static_cast<std::uint16_t>(std::min<std::uint32_t>(w, kMaxCursor));
    c.height = static_cast<std::uint16_t>(std::min<std::uint32_t>(h, kMaxCursor));
    c.hotX = static_cast<std::uint16_t>(std::min<std::uint32_t>(si.HotSpot.x, c.width - 1));
    c.hotY = static_cast<std::uint16_t>(std::min<std::uint32_t>(si.HotSpot.y, c.height - 1));
    c.bgra.assign(std::size_t{c.width} * c.height * 4, 0);
    for (std::uint32_t y = 0; y < c.height; ++y)
        for (std::uint32_t x = 0; x < c.width; ++x) {
            std::uint8_t* o = &c.bgra[(std::size_t{y} * c.width + x) * 4];
            if (mono) {
                const std::size_t andOff = std::size_t{y} * si.Pitch + x / 8, xorOff = std::size_t{y + h} * si.Pitch + x / 8;
                if (xorOff >= buf.size()) continue;
                const bool andBit = (buf[andOff] >> (7 - x % 8)) & 1, xorBit = (buf[xorOff] >> (7 - x % 8)) & 1;
                if (andBit && !xorBit) continue;                        // transparent
                const std::uint8_t v = (!andBit && xorBit) ? 0xff : 0;  // white, else black (incl. invert)
                o[0] = o[1] = o[2] = v;
                o[3] = 0xff;
                continue;
            }
            const std::size_t off = std::size_t{y} * si.Pitch + std::size_t{x} * 4;
            if (off + 3 >= buf.size()) continue;
            std::memcpy(o, &buf[off], 4);
            if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR) {
                // alpha 0: replace with the colour; alpha 0xFF: XOR with the screen (drawn opaque when non-black).
                const bool xorPixel = o[3] == 0xff;
                o[3] = xorPixel ? ((o[0] | o[1] | o[2]) ? 0xff : 0) : 0xff;
            }
        }
    premultiply(c.bgra);
    return c;
}

bool prepareCaptureDesktop(DesktopAccess access) {
    switch (access) {
        case DesktopAccess::Current: return true;
        case DesktopAccess::DefaultOnly: return attachThreadToDefaultDesktop();
        case DesktopAccess::FollowInput: return attachThreadToInputDesktop();
    }
    return false;
}

bool captureAllowed(DesktopAccess access) {
    return access != DesktopAccess::DefaultOnly ||
           (attachThreadToDefaultDesktop() && inputDesktopName() == L"Default");
}

class DxgiCapture final : public stream::CaptureSource {
public:
    explicit DxgiCapture(DesktopAccess access) : access_(access) {}
    ~DxgiCapture() override { teardown(); }

    Status init() {
        if (!prepareCaptureDesktop(access_)) return fail(ErrorCode::PermissionDenied, "cannot attach to capture desktop");
        IDXGIFactory1* factory = nullptr;
        if (FAILED(::CreateDXGIFactory1(__uuidof(IDXGIFactory1), reinterpret_cast<void**>(&factory))))
            return fail(ErrorCode::Unavailable, "CreateDXGIFactory1 failed");
        // The output that holds the primary desktop (contains 0,0); its adapter owns the device.
        IDXGIAdapter1* adapter = nullptr;
        IDXGIOutput* output = nullptr;
        for (UINT a = 0; !output && factory->EnumAdapters1(a, &adapter) != DXGI_ERROR_NOT_FOUND; ++a) {
            IDXGIOutput* o = nullptr;
            for (UINT i = 0; adapter->EnumOutputs(i, &o) != DXGI_ERROR_NOT_FOUND; ++i) {
                DXGI_OUTPUT_DESC d{};
                o->GetDesc(&d);
                if (d.AttachedToDesktop && d.DesktopCoordinates.left <= 0 && d.DesktopCoordinates.top <= 0 &&
                    d.DesktopCoordinates.right > 0 && d.DesktopCoordinates.bottom > 0) {
                    output = o;
                    originX_ = d.DesktopCoordinates.left;
                    originY_ = d.DesktopCoordinates.top;
                    break;
                }
                o->Release();
            }
            if (!output) release(adapter);
        }
        release(factory);
        if (!output) return fail(ErrorCode::Unavailable, "no DXGI output holds the primary desktop");
        D3D_FEATURE_LEVEL got{};
        const HRESULT hr = ::D3D11CreateDevice(adapter, D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev_, &got, &ctx_);
        release(adapter);
        if (FAILED(hr)) {
            output->Release();
            return fail(ErrorCode::Unavailable, "D3D11CreateDevice failed");
        }
        output->QueryInterface(__uuidof(IDXGIOutput1), reinterpret_cast<void**>(&output1_));
        output->Release();
        if (!output1_) return fail(ErrorCode::Unavailable, "IDXGIOutput1 unavailable");
        return duplicate();
    }

    int originX() const { return originX_; }
    int originY() const { return originY_; }

    std::uint32_t width() const override { return w_; }
    std::uint32_t height() const override { return h_; }
    bool pump() override {
        for (int i = 0; i < 4 && next(0); ++i) {
        }
        return damagePending();
    }
    bool damagePending() const override { return all_ || !damage_.empty(); }
    std::uint64_t firstDamageNs() const override { return firstDamageNs_; }
    void markAllDamaged() override { noteDamage(true, {}); }
    std::vector<Rect> capture(bool& full) override {
        full = all_;
        std::vector<Rect> out = full ? std::vector<Rect>{} : std::move(damage_);
        damage_.clear();
        all_ = false;
        firstDamageNs_ = 0;
        return out;
    }
    const std::uint8_t* frame() const override { return frame_.data(); }
    std::uint32_t stride() const override { return w_ * 4; }
    std::optional<CursorImage> takeCursorShape() override {
        auto s = std::move(shape_);
        shape_.reset();
        return s;
    }
    bool pointer(std::int32_t& x, std::int32_t& y) override {
        POINT p{};
        if (!::GetCursorPos(&p)) return false;
        x = p.x - originX_;
        y = p.y - originY_;
        return true;
    }
    bool cursorVisible() const override { return cursorVisible_; }
    void wait(std::uint64_t timeoutNs, const stream::Waker& waker) override {
        const std::uint64_t deadline = stream::nowNs() + timeoutNs;
        // AcquireNextFrame returns as soon as the desktop presents; the 1 ms slices only bound how long a wake from
        // the network thread (keyframe request, backlog drained) waits (timeBeginPeriod(1) is held per session).
        for (;;) {
            const std::uint64_t now = stream::nowNs();
            if (now >= deadline || wakerFired(waker)) return;
            const UINT ms = static_cast<UINT>(std::clamp<std::uint64_t>((deadline - now) / 1'000'000, 0, 1));
            if (next(ms)) return;
        }
    }
    std::string describe() const override {
        return "DXGI Desktop Duplication " + std::to_string(w_) + "x" + std::to_string(h_) + " at " + std::to_string(originX_) + "," +
               std::to_string(originY_);
    }
    bool geometryChanged() override { return std::exchange(geometryChanged_, false); }

private:
    Status duplicate() {
        release(dup_);
        release(staging_);
        if (!captureAllowed(access_)) return fail(ErrorCode::Unavailable, "the user desktop is inactive");
        if (FAILED(output1_->DuplicateOutput(dev_, &dup_))) return fail(ErrorCode::Unavailable, "DuplicateOutput failed");
        if (!captureAllowed(access_)) {
            release(dup_);
            return fail(ErrorCode::Unavailable, "the user desktop changed during capture setup");
        }
        DXGI_OUTDUPL_DESC d{};
        dup_->GetDesc(&d);
        const std::uint32_t w = d.ModeDesc.Width, h = d.ModeDesc.Height;
        if (w == 0 || h == 0) return fail(ErrorCode::Unavailable, "empty output");
        if (w != w_ || h != h_) {
            geometryChanged_ = w_ != 0;
            w_ = w;
            h_ = h;
            frame_.assign(std::size_t{w} * h * 4, 0);
        }
        D3D11_TEXTURE2D_DESC td{};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(dev_->CreateTexture2D(&td, nullptr, &staging_))) return fail(ErrorCode::Unavailable, "staging texture failed");
        needFull_ = true;
        noteDamage(true, {});
        return {};
    }
    void teardown() {
        release(staging_);
        release(dup_);
        release(output1_);
        release(ctx_);
        release(dev_);
    }
    void noteDamage(bool all, const Rect& r) {
        if (!firstDamageNs_) firstDamageNs_ = stream::nowNs();
        if (all) {
            all_ = true;
            damage_.clear();
        } else if (!all_) {
            damage_.push_back(r);
        }
    }

    // Takes at most one frame from the duplication. True when it carried something (image or pointer change).
    bool next(UINT timeoutMs) {
        if (!captureAllowed(access_)) {
            release(dup_);
            ::Sleep(timeoutMs);
            return false;
        }
        if (!dup_) {
            // Lost (desktop switch, mode change, secure desktop): retry at most every 250 ms.
            const std::uint64_t now = stream::nowNs();
            if (now - lastRetryNs_ < (access_ == DesktopAccess::FollowInput ? 50'000'000ull : 250'000'000ull)) {
                ::Sleep(timeoutMs);
                return false;
            }
            lastRetryNs_ = now;
            // SYSTEM helper (ADR 0014): move this thread to the new input desktop (lock / logon screen, UAC) and
            // build the duplication there from scratch.
            bool ok = false;
            if (access_ == DesktopAccess::FollowInput) {
                teardown();
                ok = static_cast<bool>(init());
            } else {
                ok = static_cast<bool>(duplicate());
            }
            if (!ok) {
                ::Sleep(timeoutMs);
                return false;
            }
            log::info(kLog, "capture.duplication_restored", {{"width", w_}, {"height", h_}});
        }
        DXGI_OUTDUPL_FRAME_INFO fi{};
        IDXGIResource* res = nullptr;
        const HRESULT hr = dup_->AcquireNextFrame(timeoutMs, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) return false;
        if (FAILED(hr)) {
            log::info(kLog, "capture.duplication_lost", {{"hr", static_cast<std::int64_t>(static_cast<std::uint32_t>(hr))}});
            release(dup_);
            return false;
        }
        if (!captureAllowed(access_)) {
            release(res);
            dup_->ReleaseFrame();
            release(dup_);
            return false;
        }
        bool any = false;
        if (fi.LastMouseUpdateTime.QuadPart != 0) {
            if (cursorVisible_ != static_cast<bool>(fi.PointerPosition.Visible)) any = true;
            cursorVisible_ = fi.PointerPosition.Visible;
        }
        if (fi.PointerShapeBufferSize > 0 && fi.PointerShapeBufferSize < 4 * 1024 * 1024) {
            std::vector<std::uint8_t> buf(fi.PointerShapeBufferSize);
            UINT need = 0;
            DXGI_OUTDUPL_POINTER_SHAPE_INFO si{};
            if (SUCCEEDED(dup_->GetFramePointerShape(static_cast<UINT>(buf.size()), buf.data(), &need, &si)))
                if (auto c = convertShape(si, buf)) {
                    c->serial = ++shapeSerial_;
                    shape_ = std::move(*c);
                    any = true;
                }
        }
        if (fi.LastPresentTime.QuadPart != 0 && res) {
            any = true;
            ID3D11Texture2D* tex = nullptr;
            res->QueryInterface(__uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&tex));
            std::vector<Rect> rects;
            if (!needFull_ && fi.TotalMetadataBufferSize > 0) {
                meta_.resize(fi.TotalMetadataBufferSize);
                UINT used = 0;
                if (SUCCEEDED(dup_->GetFrameMoveRects(static_cast<UINT>(meta_.size()), reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta_.data()), &used)))
                    for (UINT i = 0; i < used / sizeof(DXGI_OUTDUPL_MOVE_RECT); ++i)
                        addRect(rects, reinterpret_cast<DXGI_OUTDUPL_MOVE_RECT*>(meta_.data())[i].DestinationRect);
                const UINT moveBytes = used;
                used = 0;
                if (SUCCEEDED(dup_->GetFrameDirtyRects(static_cast<UINT>(meta_.size() - moveBytes),
                                                       reinterpret_cast<RECT*>(meta_.data() + moveBytes), &used)))
                    for (UINT i = 0; i < used / sizeof(RECT); ++i) addRect(rects, reinterpret_cast<RECT*>(meta_.data() + moveBytes)[i]);
            }
            const bool full = needFull_ || rects.empty();
            if (tex) {
                ctx_->CopyResource(staging_, tex);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(ctx_->Map(staging_, 0, D3D11_MAP_READ, 0, &m))) {
                    const auto* src = static_cast<const std::uint8_t*>(m.pData);
                    if (full) {
                        for (std::uint32_t y = 0; y < h_; ++y) std::memcpy(&frame_[std::size_t{y} * w_ * 4], src + std::size_t{y} * m.RowPitch, std::size_t{w_} * 4);
                    } else {
                        for (const auto& r : rects)
                            for (std::uint32_t y = r.y; y < r.y + r.h; ++y)
                                std::memcpy(&frame_[(std::size_t{y} * w_ + r.x) * 4], src + std::size_t{y} * m.RowPitch + std::size_t{r.x} * 4, std::size_t{r.w} * 4);
                    }
                    ctx_->Unmap(staging_, 0);
                    if (full) noteDamage(true, {});
                    else
                        for (const auto& r : rects) noteDamage(false, r);
                    needFull_ = false;
                }
                tex->Release();
            }
        }
        release(res);
        dup_->ReleaseFrame();
        return any;
    }
    void addRect(std::vector<Rect>& out, const RECT& r) const {
        const LONG l = std::clamp<LONG>(r.left, 0, static_cast<LONG>(w_)), t = std::clamp<LONG>(r.top, 0, static_cast<LONG>(h_));
        const LONG rr = std::clamp<LONG>(r.right, 0, static_cast<LONG>(w_)), b = std::clamp<LONG>(r.bottom, 0, static_cast<LONG>(h_));
        if (rr > l && b > t)
            out.push_back(Rect{static_cast<std::uint32_t>(l), static_cast<std::uint32_t>(t), static_cast<std::uint32_t>(rr - l),
                               static_cast<std::uint32_t>(b - t)});
    }

    DesktopAccess access_;
    ID3D11Device* dev_ = nullptr;
    ID3D11DeviceContext* ctx_ = nullptr;
    IDXGIOutput1* output1_ = nullptr;
    IDXGIOutputDuplication* dup_ = nullptr;
    ID3D11Texture2D* staging_ = nullptr;
    std::uint32_t w_ = 0, h_ = 0;
    int originX_ = 0, originY_ = 0;
    std::vector<std::uint8_t> frame_, meta_;
    std::vector<Rect> damage_;
    bool all_ = true, needFull_ = true, geometryChanged_ = false, cursorVisible_ = true;
    std::uint64_t firstDamageNs_ = 0, lastRetryNs_ = 0;
    std::optional<CursorImage> shape_;
    std::uint32_t shapeSerial_ = 0;
};

// Fallback: BitBlt of the primary screen every ~16 ms, damage = changed 64x64 tiles. No pointer shape.
class GdiCapture final : public stream::CaptureSource {
public:
    explicit GdiCapture(DesktopAccess access) : access_(access) {}
    ~GdiCapture() override {
        if (bmp_) ::DeleteObject(bmp_);
        if (mem_) ::DeleteDC(mem_);
    }
    Status init() {
        if (!prepareCaptureDesktop(access_)) return fail(ErrorCode::PermissionDenied, "cannot attach to capture desktop");
        w_ = static_cast<std::uint32_t>(::GetSystemMetrics(SM_CXSCREEN));
        h_ = static_cast<std::uint32_t>(::GetSystemMetrics(SM_CYSCREEN));
        if (!w_ || !h_) return fail(ErrorCode::Unavailable, "no screen");
        mem_ = ::CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof bi.bmiHeader;
        bi.bmiHeader.biWidth = static_cast<LONG>(w_);
        bi.bmiHeader.biHeight = -static_cast<LONG>(h_);
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bmp_ = ::CreateDIBSection(mem_, &bi, DIB_RGB_COLORS, reinterpret_cast<void**>(&bits_), nullptr, 0);
        if (!bmp_ || !bits_) return fail(ErrorCode::Unavailable, "CreateDIBSection failed");
        ::SelectObject(mem_, bmp_);
        frame_.assign(std::size_t{w_} * h_ * 4, 0);
        return {};
    }
    std::uint32_t width() const override { return w_; }
    std::uint32_t height() const override { return h_; }
    bool pump() override {
        if (access_ == DesktopAccess::FollowInput && stream::nowNs() - lastFollowNs_ >= 250'000'000) {
            lastFollowNs_ = stream::nowNs();
            bool changed = false;
            if (attachThreadToInputDesktop(&changed) && changed)
                grab(true);
        }
        if (stream::nowNs() - lastGrabNs_ >= 16'000'000) grab(false);
        return damagePending();
    }
    bool damagePending() const override { return all_ || !damage_.empty(); }
    std::uint64_t firstDamageNs() const override { return firstDamageNs_; }
    void markAllDamaged() override {
        all_ = true;
        if (!firstDamageNs_) firstDamageNs_ = stream::nowNs();
    }
    std::vector<Rect> capture(bool& full) override {
        full = all_;
        std::vector<Rect> out = full ? std::vector<Rect>{} : std::move(damage_);
        damage_.clear();
        all_ = false;
        firstDamageNs_ = 0;
        return out;
    }
    const std::uint8_t* frame() const override { return frame_.data(); }
    std::uint32_t stride() const override { return w_ * 4; }
    std::optional<CursorImage> takeCursorShape() override { return std::nullopt; }
    bool pointer(std::int32_t& x, std::int32_t& y) override {
        POINT p{};
        if (!::GetCursorPos(&p)) return false;
        x = p.x;
        y = p.y;
        return true;
    }
    void wait(std::uint64_t timeoutNs, const stream::Waker& waker) override {
        WSAPOLLFD p{static_cast<SOCKET>(waker.fd()), POLLRDNORM, 0};
        ::WSAPoll(&p, 1, static_cast<int>(std::clamp<std::uint64_t>(timeoutNs / 1'000'000, 1, 16)));
    }
    std::string describe() const override { return "GDI BitBlt " + std::to_string(w_) + "x" + std::to_string(h_); }

private:
    void grab(bool all) {
        lastGrabNs_ = stream::nowNs();
        if (!captureAllowed(access_)) return;
        HDC screen = ::GetDC(nullptr);
        if (!screen) return;
        const bool copied =
            ::BitBlt(mem_, 0, 0, static_cast<int>(w_), static_cast<int>(h_), screen, 0, 0, SRCCOPY | CAPTUREBLT) != FALSE;
        ::GdiFlush();
        ::ReleaseDC(nullptr, screen);
        if (!copied || !captureAllowed(access_)) return;
        for (std::uint32_t ty = 0; ty < h_; ty += kTile)
            for (std::uint32_t tx = 0; tx < w_; tx += kTile) {
                const std::uint32_t tw = std::min<std::uint32_t>(kTile, w_ - tx), th = std::min<std::uint32_t>(kTile, h_ - ty);
                bool diff = all;
                for (std::uint32_t y = ty; y < ty + th && !diff; ++y)
                    diff = std::memcmp(&frame_[(std::size_t{y} * w_ + tx) * 4], bits_ + (std::size_t{y} * w_ + tx) * 4, std::size_t{tw} * 4) != 0;
                if (!diff) continue;
                for (std::uint32_t y = ty; y < ty + th; ++y)
                    std::memcpy(&frame_[(std::size_t{y} * w_ + tx) * 4], bits_ + (std::size_t{y} * w_ + tx) * 4, std::size_t{tw} * 4);
                if (!firstDamageNs_) firstDamageNs_ = stream::nowNs();
                if (!all_) damage_.push_back(Rect{tx, ty, tw, th});
            }
        if (all) markAllDamaged();
    }
    DesktopAccess access_;
    std::uint64_t lastFollowNs_ = 0;
    HDC mem_ = nullptr;
    HBITMAP bmp_ = nullptr;
    std::uint8_t* bits_ = nullptr;
    std::uint32_t w_ = 0, h_ = 0;
    std::vector<std::uint8_t> frame_;
    std::vector<Rect> damage_;
    bool all_ = true;
    std::uint64_t firstDamageNs_ = 0, lastGrabNs_ = 0;
};

std::wstring desktopName(HDESK d) {
    wchar_t name[256] = {};
    DWORD n = 0;
    if (!d || !::GetUserObjectInformationW(d, UOI_NAME, name, sizeof name, &n)) return {};
    return name;
}
std::string ascii(const std::wstring& w) {
    std::string out;
    for (wchar_t c : w) out.push_back(c > 0 && c < 0x7f ? static_cast<char>(c) : '?');
    return out;
}

}  // namespace

std::wstring inputDesktopName() {
    HDESK in = ::OpenInputDesktop(0, FALSE, DESKTOP_READOBJECTS);
    if (!in) return {};
    std::wstring name = desktopName(in);
    ::CloseDesktop(in);
    return name;
}

static bool attachThreadToDesktop(HDESK in, bool* changed) {
    if (changed) *changed = false;
    if (!in) return false;
    const auto name = desktopName(in);
    if (name.empty()) {
        ::CloseDesktop(in);
        return false;
    }
    if (name == desktopName(::GetThreadDesktop(::GetCurrentThreadId()))) {
        ::CloseDesktop(in);
        return true;
    }
    if (!::SetThreadDesktop(in)) {
        log::warn(kLog, "desktop.attach_failed", {{"error", static_cast<std::int64_t>(::GetLastError())}});
        ::CloseDesktop(in);
        return false;
    }
    // The thread now uses `in`: keep it open; the desktop it left is closed.
    thread_local HDESK held = nullptr;
    if (held) ::CloseDesktop(held);
    held = in;
    if (changed) *changed = true;
    log::info(kLog, "desktop.attached", {{"desktop", ascii(desktopName(in))}});
    return true;
}

bool attachThreadToInputDesktop(bool* changed) {
    return attachThreadToDesktop(::OpenInputDesktop(0, FALSE, GENERIC_ALL), changed);
}

bool attachThreadToDefaultDesktop() {
    if (desktopName(::GetThreadDesktop(::GetCurrentThreadId())) == L"Default") return true;
    return attachThreadToDesktop(::OpenDesktopW(L"Default", 0, FALSE, GENERIC_ALL), nullptr);
}

Result<DesktopCapture> openDesktopCapture(DesktopAccess access) {
    DesktopCapture out;
    auto dxgi = std::make_unique<DxgiCapture>(access);
    if (auto s = dxgi->init()) {
        out.originX = dxgi->originX();
        out.originY = dxgi->originY();
        out.kind = "dxgi-desktop-duplication";
        out.source = std::move(dxgi);
        return out;
    } else {
        log::warn(kLog, "capture.dxgi_unavailable", {{"reason", s.error().message}});
    }
    auto gdi = std::make_unique<GdiCapture>(access);
    if (auto s = gdi->init(); !s) return std::unexpected(s.error());
    out.kind = "gdi-bitblt";
    out.source = std::move(gdi);
    return out;
}

}  // namespace remotewm::host::win

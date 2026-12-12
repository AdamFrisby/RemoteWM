#include "window_capture.h"

#if __has_include(<windows.graphics.capture.interop.h>) && __has_include(<windows.graphics.capture.h>)
#include <d3d11.h>
#include <dwmapi.h>
#include <roapi.h>
#include <winstring.h>
#ifdef __MINGW32__
// Some MinGW SDKs specialize IReference twice for the same unsigned char type (BYTE and boolean).
#define ____FIReference_1_BYTE_INTERFACE_DEFINED__
#endif
#include <windows.graphics.capture.h>
#include <windows.graphics.capture.interop.h>
#include <wrl/client.h>

#include <cstring>

namespace remotewm::host::win {
namespace {
using Microsoft::WRL::ComPtr;
namespace gfx = ABI::Windows::Graphics;
namespace cap = gfx::Capture;
namespace d3d = gfx::DirectX::Direct3D11;

// The MinGW SDK has the WinRT interfaces but lacks windows.graphics.directx.direct3d11.interop.h.
extern "C" HRESULT WINAPI CreateDirect3D11DeviceFromDXGIDevice(IDXGIDevice*, IInspectable**);
struct SurfaceAccess : IUnknown {
    virtual HRESULT STDMETHODCALLTYPE GetInterface(REFIID, void**) = 0;
};
constexpr GUID kSurfaceAccess{0xa9b3d012, 0x3df2, 0x4ee3, {0xb8,0xd1,0x86,0x95,0xf4,0x57,0xd3,0xc1}};

template <typename T>
bool factory(const wchar_t* name, ComPtr<T>& out) {
    HSTRING id = nullptr;
    if (FAILED(WindowsCreateString(name, static_cast<UINT32>(wcslen(name)), &id))) return false;
    const auto hr = RoGetActivationFactory(id, IID_PPV_ARGS(out.GetAddressOf()));
    WindowsDeleteString(id);
    return SUCCEEDED(hr);
}

template <typename T>
void closeObject(ComPtr<T>& value) {
    ComPtr<ABI::Windows::Foundation::IClosable> closable;
    if (value && SUCCEEDED(value.As(&closable))) closable->Close();
    value.Reset();
}

class GraphicsCapture final : public WindowCapture {
public:
    ~GraphicsCapture() override { stop(); }

    bool initialize() {
        ComPtr<IDXGIDevice> dxgi;
        ComPtr<IInspectable> inspectable;
        return SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                         nullptr, 0, D3D11_SDK_VERSION, &device_, nullptr, &context_)) &&
               SUCCEEDED(device_.As(&dxgi)) &&
               SUCCEEDED(CreateDirect3D11DeviceFromDXGIDevice(dxgi.Get(), &inspectable)) &&
               SUCCEEDED(inspectable.As(&winrtDevice_)) &&
               factory(L"Windows.Graphics.Capture.GraphicsCaptureItem", items_) &&
               factory(L"Windows.Graphics.Capture.Direct3D11CaptureFramePool", pools_);
    }

    void expire() override {
        if (window_ && (window_ != GetForegroundWindow() || GetTickCount64() - used_ > 500)) stop();
    }

    void stop() override {
        closeObject(session_);
        closeObject(pool_);
        staging_.Reset();
        window_ = nullptr;
    }

    std::optional<CapturedWindow> read(HWND window, RECT bounds, POINT origin, int width, int height) override {
        used_ = GetTickCount64();
        if (used_ < retry_) return {};
        if (window != window_ || width != width_ || height != height_) {
            stop();
            if (!start(window, width, height)) return failed();
        }
        ComPtr<cap::IDirect3D11CaptureFrame> frame;
        if (FAILED(pool_->TryGetNextFrame(&frame))) return failed();
        if (!frame) return {};  // never block the input thread awaiting the first frame
        auto image = copy(frame.Get(), bounds, origin);
        closeObject(frame);
        if (!image) return failed();
        return image;
    }

private:
    std::optional<CapturedWindow> failed() {
        stop();
        retry_ = used_ + 2000;
        return {};
    }

    bool start(HWND window, int width, int height) {
        ComPtr<cap::IGraphicsCaptureItem> item;
        if (FAILED(items_->CreateForWindow(window, IID_PPV_ARGS(item.GetAddressOf())))) return false;
        gfx::SizeInt32 size{};
        if (FAILED(item->get_Size(&size)) || size.Width < width || size.Height < height ||
            size.Width > 8192 || size.Height > 8192) return false;
        if (FAILED(pools_->CreateFreeThreaded(winrtDevice_.Get(),
                gfx::DirectX::DirectXPixelFormat_B8G8R8A8UIntNormalized, 2, size, &pool_)) ||
            FAILED(pool_->CreateCaptureSession(item.Get(), &session_))) return false;
        ComPtr<cap::IGraphicsCaptureSession2> options;
        if (FAILED(session_.As(&options)) || FAILED(options->put_IsCursorCaptureEnabled(false))) return false;
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = static_cast<UINT>(width);
        desc.Height = static_cast<UINT>(height);
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        desc.Usage = D3D11_USAGE_STAGING;
        desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(device_->CreateTexture2D(&desc, nullptr, &staging_)) || FAILED(session_->StartCapture())) return false;
        window_ = window;
        width_ = width;
        height_ = height;
        return true;
    }

    std::optional<CapturedWindow> copy(cap::IDirect3D11CaptureFrame* frame, RECT bounds, POINT origin) {
        ComPtr<d3d::IDirect3DSurface> surface;
        ComPtr<SurfaceAccess> access;
        ComPtr<ID3D11Texture2D> source;
        gfx::SizeInt32 size{};
        if (FAILED(frame->get_ContentSize(&size)) || FAILED(frame->get_Surface(&surface)) ||
            FAILED(surface->QueryInterface(kSurfaceAccess, reinterpret_cast<void**>(access.GetAddressOf()))) ||
            FAILED(access->GetInterface(IID_PPV_ARGS(source.GetAddressOf())))) return {};
        D3D11_TEXTURE2D_DESC desc{};
        source->GetDesc(&desc);
        if (size.Width != static_cast<int>(desc.Width) || size.Height != static_cast<int>(desc.Height)) return {};
        const auto matches = [&] { return bounds.right - bounds.left == size.Width && bounds.bottom - bounds.top == size.Height; };
        if (!matches() && (FAILED(DwmGetWindowAttribute(window_, DWMWA_EXTENDED_FRAME_BOUNDS, &bounds, sizeof(bounds))) ||
                           !matches())) return {};
        const LONG x = origin.x - bounds.left, y = origin.y - bounds.top;
        if (x < 0 || y < 0 || x + width_ > size.Width || y + height_ > size.Height) return {};
        D3D11_BOX box{static_cast<UINT>(x), static_cast<UINT>(y), 0,
                      static_cast<UINT>(x + width_), static_cast<UINT>(y + height_), 1};
        context_->CopySubresourceRegion(staging_.Get(), 0, 0, 0, 0, source.Get(), 0, &box);
        CapturedWindow result;
        result.width = width_;
        result.height = height_;
        const auto stride = static_cast<std::size_t>(width_) * 4;
        result.bgra.resize(stride * static_cast<std::size_t>(height_));
        D3D11_MAPPED_SUBRESOURCE mapped{};
        if (FAILED(context_->Map(staging_.Get(), 0, D3D11_MAP_READ, 0, &mapped))) return {};
        for (std::size_t row = 0; row < static_cast<std::size_t>(height_); ++row)
            std::memcpy(result.bgra.data() + row * stride, static_cast<const std::uint8_t*>(mapped.pData) + row * mapped.RowPitch, stride);
        context_->Unmap(staging_.Get(), 0);
        return result;
    }

    HWND window_ = nullptr;
    int width_ = 0, height_ = 0;
    ULONGLONG used_ = 0, retry_ = 0;
    ComPtr<ID3D11Device> device_;
    ComPtr<ID3D11DeviceContext> context_;
    ComPtr<d3d::IDirect3DDevice> winrtDevice_;
    ComPtr<IGraphicsCaptureItemInterop> items_;
    ComPtr<cap::IDirect3D11CaptureFramePoolStatics2> pools_;
    ComPtr<cap::IDirect3D11CaptureFramePool> pool_;
    ComPtr<cap::IGraphicsCaptureSession> session_;
    ComPtr<ID3D11Texture2D> staging_;
};
}  // namespace

std::unique_ptr<WindowCapture> makeWindowCapture() {
    auto capture = std::make_unique<GraphicsCapture>();
    if (!capture->initialize()) return {};
    return capture;
}
}  // namespace remotewm::host::win
#else
namespace remotewm::host::win {
std::unique_ptr<WindowCapture> makeWindowCapture() { return {}; }
}  // namespace remotewm::host::win
#endif

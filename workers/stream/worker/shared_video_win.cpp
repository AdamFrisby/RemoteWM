#include "shared_video_win.h"

#include <windows.h>
// DirectX headers depend on Windows base types.
#include <d3d11_1.h>
#include <dxgi1_2.h>
#include <wrl/client.h>

#include <cstdlib>
#include <cstring>
#include <string_view>

namespace remotewm::stream {
using Microsoft::WRL::ComPtr;

struct SharedVideo::State {
    ComPtr<ID3D11Device> device;
    ComPtr<ID3D11VideoDevice> video;
    ComPtr<ID3D11VideoContext> context;
    ComPtr<ID3D11VideoProcessorEnumerator> formats;
    ComPtr<ID3D11VideoProcessor> processor;
    UINT width{}, height{};

    struct Output {
        ComPtr<ID3D11Texture2D> texture;
        ComPtr<ID3D11VideoProcessorOutputView> view;
        ComPtr<IDXGIKeyedMutex> mutex;
        HANDLE handle = nullptr;
        SharedTexture descriptor{};
        ~Output() {
            if (handle)
                ::CloseHandle(handle);
        }
    };
    Output outputs[frame::kMaxBuffers];

    bool init(ID3D11Device* source, UINT w, UINT h) {
        device = source;
        width = w;
        height = h;
        ComPtr<ID3D11DeviceContext> immediate;
        device->GetImmediateContext(&immediate);
        if (FAILED(device.As(&video)) || FAILED(immediate.As(&context)))
            return false;
        D3D11_VIDEO_PROCESSOR_CONTENT_DESC desc{};
        desc.InputFrameFormat = D3D11_VIDEO_FRAME_FORMAT_PROGRESSIVE;
        desc.InputFrameRate = desc.OutputFrameRate = {60, 1};
        desc.InputWidth = desc.OutputWidth = w;
        desc.InputHeight = desc.OutputHeight = h;
        desc.Usage = D3D11_VIDEO_USAGE_PLAYBACK_NORMAL;
        if (FAILED(video->CreateVideoProcessorEnumerator(&desc, &formats)) ||
            FAILED(video->CreateVideoProcessor(formats.Get(), 0, &processor)))
            return false;
        RECT crop{0, 0, static_cast<LONG>(w), static_cast<LONG>(h)};
        context->VideoProcessorSetStreamSourceRect(processor.Get(), 0, TRUE, &crop);
        context->VideoProcessorSetStreamAutoProcessingMode(processor.Get(), 0, FALSE);
        return true;
    }

    bool createOutput(Output& out) {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = desc.ArraySize = desc.SampleDesc.Count = 1;
        desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        desc.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
        D3D11_VIDEO_PROCESSOR_OUTPUT_VIEW_DESC view{};
        view.ViewDimension = D3D11_VPOV_DIMENSION_TEXTURE2D;
        ComPtr<IDXGIResource1> resource;
        GUID token{};
        if (FAILED(device->CreateTexture2D(&desc, nullptr, &out.texture)) ||
            FAILED(video->CreateVideoProcessorOutputView(out.texture.Get(), formats.Get(), &view, &out.view)) ||
            FAILED(out.texture.As(&out.mutex)) || FAILED(out.texture.As(&resource)) || FAILED(::CoCreateGuid(&token)))
            return false;
        std::memcpy(out.descriptor.nonce.data(), &token, sizeof(token));
        return SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ, out.descriptor.name().c_str(),
                                                      &out.handle));
    }
};

SharedVideo::SharedVideo() {
    const char* setting = std::getenv("REMOTEWM_D3D11_SHARE");
    enabled_ = setting && std::string_view(setting) == "1";
}
SharedVideo::~SharedVideo() = default;

void SharedVideo::prepare(DecodeTarget& target, frame::FrameRingWriter& writer, bool preserve) {
    texture_ = {};
    if (!enabled_ || preserve)
        return;
    writer_ = &writer;
    target.sink = this;
    target.shareTexture = [](void* sink, void* decoded, std::uintptr_t slice) {
        return static_cast<SharedVideo*>(sink)->publish(decoded, slice);
    };
}

bool SharedVideo::publish(void* decoded, std::uintptr_t slice) {
    texture_ = {};
    auto* src = static_cast<ID3D11Texture2D*>(decoded);
    if (!src || !enabled_ || writer_->writingSlot() >= frame::kMaxBuffers)
        return false;
    D3D11_TEXTURE2D_DESC desc{};
    src->GetDesc(&desc);
    if (slice >= desc.ArraySize || desc.Format != DXGI_FORMAT_NV12 || desc.Width < writer_->width() ||
        desc.Height < writer_->height())
        return false;

    const auto fallback = [this] {
        enabled_ = false;
        state_.reset();
        return false;
    };
    ComPtr<ID3D11Device> device;
    src->GetDevice(&device);
    if (!state_ || state_->device.Get() != device.Get() || state_->width != writer_->width() ||
        state_->height != writer_->height()) {
        state_ = std::make_unique<State>();
        if (!state_->init(device.Get(), writer_->width(), writer_->height()))
            return fallback();
    }
    auto& out = state_->outputs[writer_->writingSlot()];
    if (!out.handle && !state_->createOutput(out))
        return fallback();
    D3D11_VIDEO_PROCESSOR_INPUT_VIEW_DESC input{};
    input.ViewDimension = D3D11_VPIV_DIMENSION_TEXTURE2D;
    input.Texture2D.ArraySlice = static_cast<UINT>(slice);
    ComPtr<ID3D11VideoProcessorInputView> view;
    if (FAILED(state_->video->CreateVideoProcessorInputView(src, state_->formats.Get(), &input, &view)))
        return fallback();
    // Never wait on the renderer. A busy slot gets an ordinary CPU frame.
    if (out.mutex->AcquireSync(out.descriptor.key, 0) != S_OK)
        return false;
    D3D11_VIDEO_PROCESSOR_STREAM stream{};
    stream.Enable = TRUE;
    stream.pInputSurface = view.Get();
    const HRESULT result = state_->context->VideoProcessorBlt(state_->processor.Get(), out.view.Get(), 0, 1, &stream);
    const auto key = writer_->publishedFrame() + 1;
    const HRESULT released = out.mutex->ReleaseSync(key);
    if (FAILED(result) || FAILED(released))
        return fallback();
    out.descriptor.key = key;
    texture_ = out.descriptor;
    texture_.gpuOnly = writer_->gpuReady();
    return texture_.gpuOnly != 0;
}
}  // namespace remotewm::stream

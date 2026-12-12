// Optional desktop sharing for the interactive Windows Host. Both permissions expire at disconnect.
#include "win_backend.h"
#include "tray.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <wrl/client.h>

#include <cstring>
#include <mutex>
#include <thread>

namespace remotewm::host::win {
namespace {
using Packet = seamless::DesktopPacket;
using Microsoft::WRL::ComPtr;

UINT nativeFormat(std::uint8_t format) {
    switch (format) {
        case Packet::Text: return CF_UNICODETEXT;
        case Packet::Html: return ::RegisterClipboardFormatW(L"HTML Format");
        case Packet::Png: return ::RegisterClipboardFormatW(L"PNG");
        default: return 0;
    }
}

bool privateItem() {
    // Treat a privacy marker as an opt-out even if another format is present.
    for (auto name : {L"ExcludeClipboardContentFromMonitorProcessing", L"CanIncludeInClipboardHistory",
                      L"CanUploadToCloudClipboard", L"Clipboard Viewer Ignore"})
        if (::IsClipboardFormatAvailable(::RegisterClipboardFormatW(name))) return true;
    return false;
}

struct ClipboardLock {
    explicit ClipboardLock(HWND owner) : open(owner && ::OpenClipboard(owner)) {}
    ~ClipboardLock() { if (open) ::CloseClipboard(); }
    bool open;
};
}  // namespace

std::uint8_t WinBackend::sharingPermissions() const {
    return tray_ ? tray_->sharing() : 0;
}

std::uint32_t WinBackend::clipboardSequence() const { return ::GetClipboardSequenceNumber(); }

std::uint8_t WinBackend::clipboardFormat() const {
    if (privateItem()) return 0;
    for (const auto fmt : {Packet::Text, Packet::Png, Packet::Html})
        if (::IsClipboardFormatAvailable(nativeFormat(fmt))) return fmt;
    return 0;
}

std::string WinBackend::readClipboard(std::uint32_t sequence, std::uint8_t format) {
    if (!(sharingPermissions() & Packet::clipboard)) return {};
    ClipboardLock lock(tray_->clipboardOwner());
    if (!lock.open || sequence != clipboardSequence() || format != clipboardFormat()) return {};
    const auto handle = ::GetClipboardData(nativeFormat(format));
    if (!handle) return {};
    const SIZE_T size = ::GlobalSize(handle);
    if (!size || size > 2 * Packet::maxData) return {};
    auto* bytes = static_cast<const char*>(::GlobalLock(handle));
    if (!bytes) return {};
    std::string result;
    if (format == Packet::Text) {
        const auto* text = reinterpret_cast<const wchar_t*>(bytes);
        const auto length = wcsnlen(text, size / sizeof(wchar_t));
        if (length < size / sizeof(wchar_t)) result = toUtf8(std::wstring(text, length));
    } else if (size <= Packet::maxData) {
        result.assign(bytes, size);
    }
    ::GlobalUnlock(handle);
    return result;
}

bool WinBackend::writeClipboard(std::uint8_t format, const std::string& data) {
    if (!(sharingPermissions() & Packet::clipboard) || data.empty() || data.size() > Packet::maxData) return false;
    const auto fmt = nativeFormat(format);
    if (!fmt) return false;
    std::string bytes;
    if (format == Packet::Text) {
        if (data.find('\0') != std::string::npos) return false;
        auto text = toWide(data);
        if (text.empty() || toUtf8(text) != data) return false;
        bytes.assign(reinterpret_cast<const char*>(text.c_str()), (text.size() + 1) * sizeof(wchar_t));
    } else {
        bytes = data;
        if (format == Packet::Html) bytes.push_back('\0');
    }
    ClipboardLock lock(tray_->clipboardOwner());
    if (!lock.open) return false;
    auto memory = ::GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, bytes.size());
    if (!memory) return false;
    if (auto* dest = ::GlobalLock(memory)) {
        std::memcpy(dest, bytes.data(), bytes.size());
        ::GlobalUnlock(memory);
        if (::EmptyClipboard() && ::SetClipboardData(fmt, memory)) return true;
    }
    ::GlobalFree(memory);
    return false;
}

// Capture the default multimedia endpoint on its own COM thread. Device changes and
// invalidation reopen it. The engine only takes a bounded, recent batch without waiting on WASAPI.
class PlaybackCapture {
    std::mutex mutex_;
    std::string pending_;
    std::jthread thread_{[this](std::stop_token stop) {
        if (FAILED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED))) return;
        while (!stop.stop_requested()) {
            run(stop);
            for (int i = 0; i < 100 && !stop.stop_requested(); ++i) ::Sleep(10);
        }
        ::CoUninitialize();
    }};

    void run(std::stop_token stop) {
        ComPtr<IMMDeviceEnumerator> devices;
        ComPtr<IMMDevice> output;
        ComPtr<IAudioClient> audio;
        ComPtr<IAudioCaptureClient> capture;
        WAVEFORMATEX fmt{WAVE_FORMAT_PCM, 2, 48000, 192000, 4, 16, 0};
        constexpr DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM |
                                AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                       IID_PPV_ARGS(devices.GetAddressOf()))) ||
            FAILED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &output)) ||
            FAILED(output->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                    reinterpret_cast<void**>(audio.GetAddressOf()))) ||
            FAILED(audio->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &fmt, nullptr)) ||
            FAILED(audio->GetService(IID_PPV_ARGS(capture.GetAddressOf()))) || FAILED(audio->Start())) return;
        auto check = ::GetTickCount64();
        while (!stop.stop_requested()) {
            if (::GetTickCount64() - check >= 2000) {
                check = ::GetTickCount64();
                ComPtr<IMMDevice> current;
                if (FAILED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &current))) break;
                LPWSTR before = nullptr, after = nullptr;
                const bool same = SUCCEEDED(output->GetId(&before)) && SUCCEEDED(current->GetId(&after)) &&
                                  wcscmp(before, after) == 0;
                ::CoTaskMemFree(before);
                ::CoTaskMemFree(after);
                if (!same) break;
            }
            BYTE* data = nullptr;
            UINT32 frames = 0;
            DWORD status = 0;
            auto hr = capture->GetBuffer(&data, &frames, &status, nullptr, nullptr);
            if (FAILED(hr)) break;
            if (hr == AUDCLNT_S_BUFFER_EMPTY) {
                ::Sleep(5);
                continue;
            }
            if (data && frames <= 2400 && !(status & AUDCLNT_BUFFERFLAGS_SILENT)) {
                std::lock_guard lock(mutex_);
                if (pending_.size() + frames * 4 > 9600) pending_.clear();
                pending_.append(reinterpret_cast<const char*>(data), frames * 4);
            }
            if (FAILED(capture->ReleaseBuffer(frames))) break;
        }
        audio->Stop();
    }

public:
    std::string take() {
        std::lock_guard lock(mutex_);
        return std::exchange(pending_, {});
    }
};

std::string WinBackend::pollPlayback(bool enabled) {
    if (!enabled || !(sharingPermissions() & Packet::sound)) {
        playbackCapture_.reset();
        return {};
    }
    if (!playbackCapture_) playbackCapture_ = std::make_shared<PlaybackCapture>();
    return playbackCapture_->take();
}
}  // namespace remotewm::host::win

// Optional desktop sharing for the interactive Windows Host. Permissions expire at disconnect.
#include "win_backend.h"
#include "tray.h"
#include "remotewm/base/clipboard_html.h"

#include <audioclient.h>
#include <mmdeviceapi.h>
#include <shellapi.h>
#include <wrl/client.h>

#include <atomic>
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

bool WinBackend::openWebLink(std::string_view url) {
    if (!validWebLink(url) || !(sharingPermissions() & Packet::webLinks)) return false;
    const std::wstring link(url.begin(), url.end());
    return reinterpret_cast<INT_PTR>(::ShellExecuteW(nullptr, L"open", link.c_str(), nullptr, nullptr,
                                                    SW_SHOWNORMAL)) > 32;
}

void WinBackend::receiveMicrophone(std::string_view samples) {
    if (tray_) tray_->receiveMicrophone(samples);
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
    } else if (format == Packet::Html) {
        auto html = clipboard::clipboardHtmlFormatToHtml(
            {reinterpret_cast<const std::uint8_t*>(bytes), size}, Packet::maxData);
        if (html) result = std::move(*html);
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
    } else if (format == Packet::Html) {
        const auto native = clipboard::htmlToClipboardHtmlFormat(data, Packet::maxData);
        if (!native) return false;
        bytes.assign(reinterpret_cast<const char*>(native->data()), native->size());
    } else {
        bytes = data;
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

namespace {
// The Windows callback can outlive a cancelled activation. Keep the event owned by COM until the
// last reference is released. Activation and completion use the multithreaded apartment.
class LoopbackReady final : public IActivateAudioInterfaceCompletionHandler {
    std::atomic<ULONG> refs_{1};
    ~LoopbackReady() { if (event) ::CloseHandle(event); }
public:
    HANDLE event = ::CreateEventW(nullptr, TRUE, FALSE, nullptr);
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid != IID_IUnknown && iid != __uuidof(IActivateAudioInterfaceCompletionHandler) &&
            iid != __uuidof(IAgileObject)) return E_NOINTERFACE;
        *out = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n = --refs_;
        if (!n) delete this;
        return n;
    }
    HRESULT STDMETHODCALLTYPE ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        ::SetEvent(event);
        return S_OK;
    }
};

bool activateProcess(DWORD pid, std::stop_token stop, ComPtr<IAudioClient>& client) {
    // MinGW versions without audioclientactivationparams.h still expose the activation API.
    // AUDIOCLIENT_ACTIVATION_PARAMS with PROCESS_LOOPBACK and INCLUDE_TARGET_PROCESS_TREE.
    struct Params { DWORD type, target, mode; } params{1, pid, 0};
    PROPVARIANT input{};
    input.vt = VT_BLOB;
    input.blob = {sizeof(params), reinterpret_cast<BYTE*>(&params)};
    ComPtr<LoopbackReady> ready;
    ready.Attach(new LoopbackReady);
    ComPtr<IActivateAudioInterfaceAsyncOperation> operation;
    if (!ready->event || FAILED(::ActivateAudioInterfaceAsync(L"VAD\\Process_Loopback",
            __uuidof(IAudioClient), &input, ready.Get(), operation.GetAddressOf()))) return false;
    const auto deadline = ::GetTickCount64() + 5000;
    while (!stop.stop_requested() && ::GetTickCount64() < deadline) {
        const auto signalled = ::WaitForSingleObject(ready->event, 10);
        if (signalled == WAIT_TIMEOUT) continue;
        ComPtr<IUnknown> object;
        HRESULT result = E_FAIL;
        return signalled == WAIT_OBJECT_0 &&
               SUCCEEDED(operation->GetActivateResult(&result, object.GetAddressOf())) &&
               SUCCEEDED(result) && object && SUCCEEDED(object.As(&client));
    }
    return false;
}
}  // namespace

// Capture the default multimedia endpoint or one process tree on its own COM thread. Device changes and
// invalidation reopen it. The engine only takes a bounded, recent batch without waiting on WASAPI.
class PlaybackCapture {
    const DWORD pid_;
    std::atomic<bool> failed_{false};
    std::mutex mutex_;
    std::string pending_;
    std::jthread thread_{[this](std::stop_token stop) {
        if (FAILED(::CoInitializeEx(nullptr, COINIT_MULTITHREADED))) { failed_ = true; return; }
        while (!stop.stop_requested()) {
            run(stop);
            if (pid_) { failed_ = true; break; }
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
        if (pid_) {
            if (!activateProcess(pid_, stop, audio)) return;
        } else if (FAILED(::CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_INPROC_SERVER,
                                             IID_PPV_ARGS(devices.GetAddressOf()))) ||
                   FAILED(devices->GetDefaultAudioEndpoint(eRender, eMultimedia, &output)) ||
                   FAILED(output->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                           reinterpret_cast<void**>(audio.GetAddressOf())))) return;
        if (FAILED(audio->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000, 0, &fmt, nullptr)) ||
            FAILED(audio->GetService(IID_PPV_ARGS(capture.GetAddressOf()))) || FAILED(audio->Start())) return;
        auto check = ::GetTickCount64();
        while (!stop.stop_requested()) {
            if (!pid_ && ::GetTickCount64() - check >= 2000) {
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
    explicit PlaybackCapture(DWORD pid = 0) : pid_(pid) {}
    bool failed() const { return failed_.load(); }
    DWORD sourcePid() const { return pid_; }
    std::string take() {
        std::lock_guard lock(mutex_);
        return std::exchange(pending_, {});
    }
};

std::string WinBackend::pollProcessPlayback(const seamless::RemoteWindow& w, bool& failed) {
    const auto hwnd = hwndOf(w);
    DWORD owner = 0;
    failed = true;
    if (!(sharingPermissions() & Packet::sound) || !liveTopLevel(hwnd) ||
        !::GetWindowThreadProcessId(hwnd, &owner) || !w.pid || w.pid == selfPid_) return {};
    if (w.pid != owner) {
        const auto child = ::FindWindowExW(hwnd, nullptr, L"Windows.UI.Core.CoreWindow", nullptr);
        if (!child || !::GetWindowThreadProcessId(child, &owner) || owner != w.pid) return {};
    }
    if (playbackCapture_ && playbackCapture_->sourcePid() != owner) playbackCapture_.reset();
    if (!playbackCapture_) playbackCapture_ = std::make_shared<PlaybackCapture>(owner);
    failed = playbackCapture_->failed();
    return playbackCapture_->take();
}

std::string WinBackend::pollPlayback(bool enabled) {
    if (!enabled || !(sharingPermissions() & Packet::sound)) {
        playbackCapture_.reset();
        return {};
    }
    if (playbackCapture_ && playbackCapture_->sourcePid()) playbackCapture_.reset();
    if (!playbackCapture_) playbackCapture_ = std::make_shared<PlaybackCapture>();
    return playbackCapture_->take();
}
}  // namespace remotewm::host::win

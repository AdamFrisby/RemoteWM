// Copy-only shell drops. The COM apartment belongs to the interactive Host, never its system service.
#include "win_backend.h"

#include <ole2.h>
#include <shellapi.h>
#include <shlobj.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <memory>
#include <thread>

namespace remotewm::host::win {
namespace {
using Microsoft::WRL::ComPtr;

template <typename Interface>
class OleObject : public Interface {
public:
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID type, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (type != IID_IUnknown && type != __uuidof(Interface)) return E_NOINTERFACE;
        *out = static_cast<Interface*>(this);
        AddRef();
        return S_OK;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs_; }
    ULONG STDMETHODCALLTYPE Release() override {
        const auto n = --refs_;
        if (!n) delete this;
        return n;
    }

protected:
    virtual ~OleObject() = default;

private:
    std::atomic<ULONG> refs_{1};
};

// Start and finish the copy over the requested window. Never release over a different application.
class CopySource final : public OleObject<IDropSource> {
public:
    explicit CopySource(HWND target) : target_(target) {}
    HRESULT STDMETHODCALLTYPE QueryContinueDrag(BOOL escape, DWORD) override {
        POINT pt{};
        if (escape || ::GetTickCount64() >= deadline_ || !::GetCursorPos(&pt) ||
            ::GetAncestor(::WindowFromPoint(pt), GA_ROOT) != target_)
            return DRAGDROP_S_CANCEL;
        return ready_ ? DRAGDROP_S_DROP : S_OK;
    }
    HRESULT STDMETHODCALLTYPE GiveFeedback(DWORD) override {
        ready_ = true;
        return DRAGDROP_S_USEDEFAULTCURSORS;
    }

private:
    HWND target_;
    ULONGLONG deadline_ = ::GetTickCount64() + 1500;
    bool ready_ = false;
};

class FileTarget final : public OleObject<IDropTarget> {
public:
    HRESULT STDMETHODCALLTYPE DragEnter(IDataObject* object, DWORD, POINTL, DWORD* effect) override {
        accepted = (*effect & DROPEFFECT_COPY) && object->QueryGetData(&format_) == S_OK;
        *effect = accepted ? DROPEFFECT_COPY : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragOver(DWORD, POINTL, DWORD* effect) override {
        *effect = accepted ? (*effect & DROPEFFECT_COPY) : DROPEFFECT_NONE;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE DragLeave() override {
        accepted = false;
        return S_OK;
    }
    HRESULT STDMETHODCALLTYPE Drop(IDataObject* object, DWORD, POINTL, DWORD* effect) override {
        const bool copy = accepted && (*effect & DROPEFFECT_COPY);
        *effect = DROPEFFECT_NONE;
        STGMEDIUM medium{};
        if (!copy || FAILED(object->GetData(&format_, &medium))) return S_OK;
        auto drop = static_cast<HDROP>(medium.hGlobal);
        const UINT count = ::DragQueryFileW(drop, 0xffffffff, nullptr, 0);
        if (count <= 10000) {
            for (UINT i = 0; i < count; ++i) {
                const auto length = ::DragQueryFileW(drop, i, nullptr, 0);
                if (!length || length > 32767) break;
                std::wstring path(length + 1, L'\0');
                if (::DragQueryFileW(drop, i, path.data(), length + 1) != length) break;
                path.resize(length);
                // Only local, fully qualified filesystem items. No virtual files or network shares.
                if (path.size() < 3 || path[1] != L':' || path[2] != L'\\' ||
                    ::GetDriveTypeW(path.substr(0, 3).c_str()) != DRIVE_FIXED) break;
                files.push_back(toUtf8(path));
            }
        }
        ::ReleaseStgMedium(&medium);
        if (files.size() != count) files.clear();
        if (!files.empty()) *effect = DROPEFFECT_COPY;
        return S_OK;
    }
    bool accepted = false;
    std::vector<std::string> files;

private:
    FORMATETC format_{CF_HDROP, nullptr, DVASPECT_CONTENT, -1, TYMED_HGLOBAL};
};
}  // namespace

std::string WinBackend::fileDropDirectory() const {
    return toUtf8((dataDir() / L"drops").wstring());
}

std::string WinBackend::dropFiles(const seamless::RemoteWindow& w, seamless::Point point,
                                  const std::vector<std::string>& paths) {
    const HWND h = hwndOf(w);
    if (!liveTopLevel(h) || higherIntegrity(h) || paths.empty() || buttons_) return "drop_unavailable";
    RECT rect{};
    POINT pt{point.x, point.y};
    if (!::GetClientRect(h, &rect) || !::PtInRect(&rect, pt) || !::ClientToScreen(h, &pt)) return "bad_position";
    std::vector<std::unique_ptr<ITEMIDLIST, decltype(&::CoTaskMemFree)>> owned;
    std::vector<PCIDLIST_ABSOLUTE> entries;
    for (const auto& path : paths) {
        const auto native = std::filesystem::path(toWide(path)).make_preferred();
        owned.emplace_back(::ILCreateFromPathW(native.c_str()), &::CoTaskMemFree);
        if (!owned.back()) return "file_unavailable";
        entries.push_back(owned.back().get());
    }
    ComPtr<IShellItemArray> items;
    if (FAILED(::SHCreateShellItemArrayFromIDLists(static_cast<UINT>(entries.size()), entries.data(),
                                                   items.GetAddressOf())))
        return "shell_items_unavailable";
    ComPtr<IDataObject> data;
    if (FAILED(items->BindToHandler(nullptr, BHID_DataObject, IID_PPV_ARGS(data.GetAddressOf()))))
        return "data_object_unavailable";
    foreground(h);
    if (::GetAncestor(::WindowFromPoint(pt), GA_ROOT) != h || !::SetCursorPos(pt.x, pt.y))
        return "occluded";
    ComPtr<CopySource> source;
    source.Attach(new CopySource(h));
    DWORD effect = DROPEFFECT_NONE;
    // OLE filters the queue for mouse input. A timer on this thread may never fire.
    // Wake only this drag loop, without synthesizing a system-wide button release.
    std::jthread wake([thread = ::GetCurrentThreadId()](std::stop_token stop) {
        for (unsigned i = 0; i < 60; ++i) {
            ::Sleep(30);
            if (stop.stop_requested()) break;
            GUITHREADINFO gui{};
            gui.cbSize = sizeof(gui);
            POINT cursor{};
            if (::GetGUIThreadInfo(thread, &gui) && gui.hwndCapture &&
                ::GetWindowThreadProcessId(gui.hwndCapture, nullptr) == thread &&
                ::GetCursorPos(&cursor) && ::ScreenToClient(gui.hwndCapture, &cursor)) {
                ::PostMessageW(gui.hwndCapture, WM_LBUTTONUP, 0, MAKELPARAM(cursor.x, cursor.y));
            } else {
                ::PostThreadMessageW(thread, WM_LBUTTONUP, 0, 0);
            }
        }
    });
    const auto result = ::DoDragDrop(data.Get(), source.Get(), DROPEFFECT_COPY, &effect);
    wake.request_stop();
    return result == DRAGDROP_S_DROP && (effect & DROPEFFECT_COPY) ? "" : "drop_refused";
}

std::vector<std::string> WinBackend::catchFileDrag(const seamless::RemoteWindow& w) {
    const auto h = hwndOf(w);
    POINT pt{};
    if (!liveTopLevel(h) || higherIntegrity(h) || !(buttons_ & 2u) || !::GetCursorPos(&pt) ||
        ::GetAncestor(::GetForegroundWindow(), GA_ROOT) != h)
        return {};
    // Accept a real OLE drag only while this controller holds the source's primary button.
    HWND target = ::CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE, L"STATIC",
                                    L"RemoteWM copy", WS_POPUP | WS_VISIBLE | SS_CENTER,
                                    pt.x - 70, pt.y - 15, 140, 30, nullptr, nullptr, ::GetModuleHandleW(nullptr), nullptr);
    if (!target) return {};
    ComPtr<FileTarget> sink;
    sink.Attach(new FileTarget);
    if (SUCCEEDED(::RegisterDragDrop(target, sink.Get()))) {
        ::SetCursorPos(pt.x + 1, pt.y);
        const auto deadline = ::GetTickCount64() + 800;
        bool released = false;
        while (sink->files.empty() && ::GetTickCount64() < deadline) {
            MSG msg{};
            if (::PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                if (msg.message == WM_QUIT) {
                    ::PostQuitMessage(static_cast<int>(msg.wParam));
                    break;
                }
                ::TranslateMessage(&msg);
                ::DispatchMessageW(&msg);
            } else {
                ::MsgWaitForMultipleObjects(0, nullptr, FALSE, 10, QS_ALLINPUT);
            }
            if (sink->accepted && !released) {
                releaseButtons();
                released = true;
            }
        }
        ::RevokeDragDrop(target);
    }
    ::DestroyWindow(target);
    return std::move(sink->files);
}
}  // namespace remotewm::host::win

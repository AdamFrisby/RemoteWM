#pragma once

#include <windows.h>

#include <memory>
#include <optional>

#include "remotewm/host/backend.h"

namespace remotewm::host::win {

// The engine thread owns a single capture session. No WinRT callback calls back into the engine.
class WindowCapture {
public:
    virtual ~WindowCapture() = default;
    virtual std::optional<CapturedWindow> read(HWND window, RECT bounds, POINT origin, int width, int height) = 0;
    virtual void expire() = 0;
    virtual void stop() = 0;
};

std::unique_ptr<WindowCapture> makeWindowCapture();

}  // namespace remotewm::host::win

// The current keyboard layout as a reverse map (portable/keymap.h LayoutMap), built with UCKeyTranslate over the
// 'uchr' data of the current TISInputSource and rebuilt whenever the user switches layouts.
//
// Text Input Sources must be used on the main thread (macOS 14 asserts it); remotewm-host's engine thread IS the main
// thread, so current() is only ever called there.
#pragma once
#include <string>

#include "keymap.h"

namespace remotewm::host::mac {

class KeyboardLayout {
public:
    // The map for the layout selected right now (cheap when unchanged: one TIS property read).
    const LayoutMap& current();
    const std::string& sourceId() const noexcept { return sourceId_; }

private:
    std::string sourceId_;
    LayoutMap map_;
    bool built_ = false;
};

}  // namespace remotewm::host::mac

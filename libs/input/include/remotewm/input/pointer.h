// Pointer routing helpers (design §12.7, §13.1, §13.4).
#pragma once
#include <cstdint>
#include <optional>

#include "remotewm/base/result.h"
#include "remotewm/input/types.h"

namespace remotewm::input {

enum class PointerFocusPolicy : std::uint8_t { ClickToFocus, HoverFocus };  // default click (INP-012)

struct HoverFocusConfig {
    bool enabled = false;
    std::uint64_t dwellNs = 150'000'000;
};

// Dwell-based hover focus (INP-013). Time is injected by the caller.
class HoverFocusPolicy {
public:
    explicit HoverFocusPolicy(HoverFocusConfig config = {}) : config_(config) {}
    void setConfig(HoverFocusConfig c) {
        config_ = c;
        cancel();
    }
    const HoverFocusConfig& config() const { return config_; }

    // Feed every pointer observation. `over`: tile under the pointer; `focused`: current keyboard target;
    // `buttonsDown`: any pointer button held (drag); `captured`: exclusive/relative capture active.
    void onPointer(std::optional<SessionId> over, std::optional<SessionId> focused, bool buttonsDown, bool captured,
                   std::uint64_t nowNs);
    // Returns the session to focus once the dwell elapsed (one-shot).
    std::optional<SessionId> poll(std::uint64_t nowNs);
    // Candidate whose target indicator should be shown before keyboard routing changes.
    std::optional<SessionId> candidate() const { return candidate_; }
    void cancel() { candidate_.reset(); }

private:
    HoverFocusConfig config_;
    std::optional<SessionId> candidate_;
    std::uint64_t since_ = 0;
    bool buttonsDown_ = false;
};

enum class PointerMode : std::uint8_t { Absolute, Relative };

// Absolute vs relative pointer mode with explicit capture (§13.4). Relative mode requires the capability.
class PointerModeState {
public:
    PointerMode mode() const { return mode_; }
    bool captured() const { return captured_; }
    Status enterCapture(bool relative, bool targetSupportsRelative);
    void release() {
        captured_ = false;
        mode_ = PointerMode::Absolute;
    }  // <Leader> Esc path

private:
    PointerMode mode_ = PointerMode::Absolute;
    bool captured_ = false;
};

}  // namespace remotewm::input

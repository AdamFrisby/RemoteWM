#include "rws/input/platform_adapter.h"

namespace rws::input {
namespace {
Status unsupported(const char* what) { return fail(ErrorCode::Unsupported, what); }
}  // namespace

PlatformInputCapabilities NullInputPlatformAdapter::capabilities() const { return {}; }
Status NullInputPlatformAdapter::registerGlobalShortcut(const std::string&, KeyChord) {
    return unsupported("global shortcuts unavailable: no platform adapter");
}
Status NullInputPlatformAdapter::unregisterGlobalShortcut(const std::string&) {
    return unsupported("global shortcuts unavailable: no platform adapter");
}
Status NullInputPlatformAdapter::setSystemShortcutsInhibited(bool) {
    return unsupported("shortcut inhibit unavailable: no platform adapter");
}
Status NullInputPlatformAdapter::setPointerCaptured(bool, bool) {
    return unsupported("pointer capture unavailable: no platform adapter");
}

}  // namespace rws::input

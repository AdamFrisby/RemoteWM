// Scope names and lists (companion.proto Scope), shared by remotewm-companion and remotewm-host.
#include <algorithm>

#include "state.h"

namespace remotewm::companion {

namespace {
const char* const kScopeNames[] = {"",
                                   "health",
                                   "relay.wake",
                                   "notification.read",
                                   "audio.capture",
                                   "file.transfer",
                                   "power",
                                   "process.job",
                                   "session.state",
                                   "vdesktop.enumerate",
                                   "vdesktop.project",
                                   "voutput.manage",
                                   "seamless",
                                   "stream",
                                   "unlock",
                                   "logon"};
}  // namespace

const char* scopeName(int scope) noexcept {
    return scope >= 1 && scope <= kScopeCount ? kScopeNames[scope] : "unknown";
}
int scopeFromName(std::string_view name) noexcept {
    for (int i = 1; i <= kScopeCount; ++i)
        if (name == kScopeNames[i])
            return i;
    return 0;
}
// health, relay.wake, vdesktop.enumerate, vdesktop.project, voutput.manage, seamless, stream, unlock (ADR 0014: the
// lock screen / greeter through the stream; logon is not implemented on Linux).
bool scopeImplemented(int scope) noexcept {
    return scope == 1 || scope == 2 || (scope >= 9 && scope <= 14);
}

Result<std::vector<int>> parseScopeList(std::string_view list) {
    std::vector<int> out;
    auto add = [&](int s) {
        if (std::ranges::find(out, s) == out.end())
            out.push_back(s);
    };
    while (!list.empty()) {
        const auto comma = list.find(',');
        const std::string_view item = list.substr(0, comma);
        list = comma == std::string_view::npos ? std::string_view() : list.substr(comma + 1);
        if (item.empty())
            continue;
        if (item == "projection") {
            for (int s : {9, 10, 11})
                add(s);
        } else if (int s = scopeFromName(item)) {
            add(s);
        } else {
            return fail(ErrorCode::InvalidArgument, "unknown scope: " + std::string(item));
        }
    }
    // ADR 0014: unlock is a stream of the secure desktop, logon builds on unlock.
    auto has = [&](int s) { return std::ranges::find(out, s) != out.end(); };
    if (has(14) && !has(13))
        return fail(ErrorCode::InvalidArgument, "scope unlock needs scope stream");
    if (has(15) && !has(14))
        return fail(ErrorCode::InvalidArgument, "scope logon needs scope unlock");
    return out;
}

}  // namespace remotewm::companion

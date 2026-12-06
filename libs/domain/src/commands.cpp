#include "remotewm/domain/commands.h"

#include <algorithm>
#include <cctype>
#include <charconv>

namespace remotewm::domain {
namespace {
char lower(char c) noexcept {
    return static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
}
bool isBoundary(char c) noexcept {
    return c == ' ' || c == '.' || c == '_' || c == '-' || c == '/';
}

bool validId(std::string_view id) noexcept {
    if (id.empty() || id.size() > 96 || id.front() == '.' || id.back() == '.')
        return false;
    char prev = 'a';
    for (char c : id) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (!ok || (c == '.' && prev == '.'))
            return false;
        prev = c;
    }
    return true;
}

ArgSpec intArg(std::string name, std::int64_t lo, std::int64_t hi, bool required, std::string help) {
    ArgSpec a;
    a.name = std::move(name);
    a.type = ArgType::Integer;
    a.required = required;
    a.min = lo;
    a.max = hi;
    a.help = std::move(help);
    return a;
}
ArgSpec enumArg(std::string name, std::vector<std::string> values, bool required, std::string help) {
    ArgSpec a;
    a.name = std::move(name);
    a.type = ArgType::Enum;
    a.required = required;
    a.enumValues = std::move(values);
    a.help = std::move(help);
    return a;
}
ArgSpec strArg(std::string name, bool required, std::string help) {
    ArgSpec a;
    a.name = std::move(name);
    a.required = required;
    a.help = std::move(help);
    return a;
}

CommandDescriptor make(CommandId id, std::string title, CommandCategory cat, std::string binding = {},
                       std::vector<ArgSpec> args = {}, CommandFlags flags = {}) {
    CommandDescriptor d;
    d.id = std::string(id);
    d.title = std::move(title);
    d.category = cat;
    d.args = std::move(args);
    d.flags = flags;
    d.defaultBinding = std::move(binding);
    return d;
}
}  // namespace

std::string_view toString(CommandCategory c) noexcept {
    switch (c) {
        case CommandCategory::Workspace:
            return "workspace";
        case CommandCategory::Tile:
            return "tile";
        case CommandCategory::Session:
            return "session";
        case CommandCategory::Audio:
            return "audio";
        case CommandCategory::Clipboard:
            return "clipboard";
        case CommandCategory::Security:
            return "security";
        case CommandCategory::Power:
            return "power";
        case CommandCategory::Projection:
            return "projection";
        case CommandCategory::General:
            break;
    }
    return "general";
}

std::optional<int> fuzzyScore(std::string_view query, std::string_view cand) noexcept {
    if (query.empty())
        return 0;
    if (cand.empty())
        return std::nullopt;
    int score = 0;
    std::size_t qi = 0;
    bool prevMatched = false;
    std::size_t firstMatch = std::string_view::npos;
    for (std::size_t ci = 0; ci < cand.size() && qi < query.size(); ++ci) {
        const char q = lower(query[qi]);
        if (q == ' ') {  // spaces in the query only separate words
            ++qi;
            --ci;
            prevMatched = false;
            continue;
        }
        if (lower(cand[ci]) == q) {
            score += 10;
            if (prevMatched)
                score += 15;
            if (ci == 0 || isBoundary(cand[ci - 1]))
                score += 20;
            if (firstMatch == std::string_view::npos)
                firstMatch = ci;
            prevMatched = true;
            ++qi;
        } else {
            if (firstMatch != std::string_view::npos)
                score -= 1;
            prevMatched = false;
        }
    }
    while (qi < query.size() && query[qi] == ' ')
        ++qi;
    if (qi < query.size())
        return std::nullopt;
    if (firstMatch == 0)
        score += 15;
    if (query.size() == cand.size())
        score += 30;  // exact (case-insensitive) match
    // Prefer shorter candidates slightly so "Connect" beats "Connect/reconnect all".
    score -= static_cast<int>(std::min<std::size_t>(cand.size(), 60)) / 6;
    return score;
}

Status CommandRegistry::registerCommand(CommandDescriptor d, CommandHandler handler) {
    if (!validId(d.id))
        return fail(ErrorCode::InvalidArgument, "command id must be dotted lower_snake segments");
    if (d.title.empty())
        return fail(ErrorCode::InvalidArgument, "command '" + d.id + "' needs a title");
    for (const auto& a : d.args) {
        if (a.name.empty())
            return fail(ErrorCode::InvalidArgument, "command '" + d.id + "' has an unnamed argument");
        if (a.type == ArgType::Enum && a.enumValues.empty())
            return fail(ErrorCode::InvalidArgument, "command '" + d.id + "' enum argument has no values");
        if (a.type == ArgType::Integer && a.min > a.max)
            return fail(ErrorCode::InvalidArgument, "command '" + d.id + "' integer range is inverted");
    }
    if (entries_.contains(d.id))
        return fail(ErrorCode::AlreadyExists, "command '" + d.id + "' already registered");
    std::string key = d.id;
    entries_.emplace(std::move(key), Entry{std::move(d), std::move(handler)});
    return {};
}

Status CommandRegistry::setHandler(CommandId id, CommandHandler handler) {
    auto it = entries_.find(id);
    if (it == entries_.end())
        return fail(ErrorCode::NotFound, "unknown command '" + std::string(id) + "'");
    it->second.handler = std::move(handler);
    return {};
}

const CommandDescriptor* CommandRegistry::lookup(CommandId id) const noexcept {
    auto it = entries_.find(id);
    return it == entries_.end() ? nullptr : &it->second.descriptor;
}

Status CommandRegistry::validateArgs(CommandId id, const CommandArgs& args) const {
    const CommandDescriptor* d = lookup(id);
    if (!d)
        return fail(ErrorCode::NotFound, "unknown command '" + std::string(id) + "'");
    for (const auto& [name, value] : args) {
        (void)value;
        const bool known =
            std::any_of(d->args.begin(), d->args.end(), [&](const ArgSpec& a) { return a.name == name; });
        if (!known)
            return fail(ErrorCode::InvalidArgument, d->id + ": unknown argument '" + name + "'");
    }
    for (const auto& spec : d->args) {
        auto it = args.find(spec.name);
        if (it == args.end()) {
            if (spec.required)
                return fail(ErrorCode::InvalidArgument, d->id + ": missing argument '" + spec.name + "'");
            continue;
        }
        const std::string& v = it->second;
        switch (spec.type) {
            case ArgType::String:
                if (v.size() > 1024)
                    return fail(ErrorCode::InvalidArgument, d->id + ": argument '" + spec.name + "' too long");
                break;
            case ArgType::Integer: {
                std::int64_t n = 0;
                auto [p, ec] = std::from_chars(v.data(), v.data() + v.size(), n);
                if (ec != std::errc{} || p != v.data() + v.size() || v.empty())
                    return fail(ErrorCode::InvalidArgument,
                                d->id + ": argument '" + spec.name + "' must be an integer");
                if (!(spec.min == 0 && spec.max == 0) && (n < spec.min || n > spec.max))
                    return fail(ErrorCode::InvalidArgument, d->id + ": argument '" + spec.name + "' must be between " +
                                                                std::to_string(spec.min) + " and " +
                                                                std::to_string(spec.max));
                break;
            }
            case ArgType::Bool:
                if (v != "true" && v != "false")
                    return fail(ErrorCode::InvalidArgument,
                                d->id + ": argument '" + spec.name + "' must be true or false");
                break;
            case ArgType::Enum:
                if (std::find(spec.enumValues.begin(), spec.enumValues.end(), v) == spec.enumValues.end())
                    return fail(ErrorCode::InvalidArgument,
                                d->id + ": argument '" + spec.name + "' has an invalid value");
                break;
        }
    }
    return {};
}

Status CommandRegistry::invoke(CommandId id, const CommandArgs& args, const InvokeOptions& options) const {
    auto it = entries_.find(id);
    if (it == entries_.end())
        return fail(ErrorCode::NotFound, "unknown command '" + std::string(id) + "'");
    if (auto s = validateArgs(id, args); !s)
        return s;
    const Entry& e = it->second;
    if (e.descriptor.flags.requiresConfirm && !options.confirmed)
        return fail(ErrorCode::PermissionDenied, "command '" + e.descriptor.id + "' requires confirmation");
    if (!e.handler)
        return fail(ErrorCode::Unavailable, "command '" + e.descriptor.id + "' has no handler");
    try {
        return e.handler(CommandInvocation{e.descriptor, args, options});
    } catch (...) {
        return fail(ErrorCode::Internal, "command '" + e.descriptor.id + "' handler threw");
    }
}

std::vector<const CommandDescriptor*> CommandRegistry::list(std::optional<CommandCategory> category) const {
    std::vector<const CommandDescriptor*> out;
    for (const auto& [id, e] : entries_) {
        (void)id;
        if (!category || e.descriptor.category == *category)
            out.push_back(&e.descriptor);
    }
    return out;
}

std::vector<CommandMatch> CommandRegistry::search(std::string_view query, std::size_t limit) const {
    std::vector<CommandMatch> out;
    for (const auto& [id, e] : entries_) {
        if (e.descriptor.flags.paletteHidden)
            continue;
        const auto a = fuzzyScore(query, e.descriptor.title);
        const auto b = fuzzyScore(query, id);
        if (!a && !b)
            continue;
        out.push_back({&e.descriptor, std::max(a.value_or(INT32_MIN), b.value_or(INT32_MIN))});
    }
    std::stable_sort(out.begin(), out.end(), [](const CommandMatch& x, const CommandMatch& y) {
        if (x.score != y.score)
            return x.score > y.score;
        return x.descriptor->title < y.descriptor->title;
    });
    if (out.size() > limit)
        out.resize(limit);
    return out;
}

const std::vector<CommandDescriptor>& builtinCommands() {
    using C = CommandCategory;
    namespace c = commands;
    static const std::vector<CommandDescriptor> kAll = [] {
        const std::vector<std::string> dirs{"left", "down", "up", "right"};
        const CommandFlags confirm{.destructive = true, .requiresConfirm = true, .paletteHidden = false};
        const CommandFlags destructive{.destructive = true, .requiresConfirm = false, .paletteHidden = false};
        std::vector<CommandDescriptor> v;
        // Navigation
        v.push_back(make(c::kTileFocusSlot, "Focus endpoint slot", C::Tile, "<Leader> 1..9",
                         {intArg("slot", 1, 9, true, "direct endpoint slot")}));
        v.push_back(make(c::kWorkspaceActivate, "Activate workspace", C::Workspace, "<Leader> Shift+1..9",
                         {intArg("slot", 1, 9, false, "workspace slot"), strArg("name", false, "workspace name")}));
        v.push_back(make(c::kTileFocusDirection, "Focus in direction", C::Tile, "<Leader> H/J/K/L",
                         {enumArg("direction", dirs, true, "direction")}));
        v.push_back(make(c::kTileFocusPrevious, "Focus previous endpoint", C::Tile, "<Leader> Backtick"));
        v.push_back(make(c::kTileFocusCycleRecent, "Cycle recent endpoints", C::Tile, "<Leader> Tab"));
        v.push_back(make(c::kWorkspaceOverview, "Show overview", C::Workspace, "<Leader> Space"));
        v.push_back(make(c::kPaletteShow, "Command palette", C::General, "<Leader> P"));
        v.push_back(make(c::kTileFocusClear, "Clear input focus", C::Tile, "<Leader> 0"));
        v.push_back(make(c::kInputCaptureEscape, "Escape capture / cancel", C::Security, "<Leader> Esc"));
        // Tile control
        v.push_back(make(c::kTileZoomToggle, "Maximise / restore focused tile", C::Tile, "<Leader> Enter"));
        v.push_back(make(c::kTilePeek, "Temporary peek", C::Tile, "<Leader> Z"));
        v.push_back(make(c::kTileMove, "Move tile", C::Tile, "<Leader> M",
                         {enumArg("direction", dirs, false, "direction"), strArg("zone", false, "target zone")}));
        v.push_back(make(c::kTileSwapDirection, "Swap tile with direction", C::Tile, "<Leader> Shift+H/J/K/L",
                         {enumArg("direction", dirs, true, "direction")}));
        v.push_back(make(c::kTileResize, "Resize tile toward direction", C::Tile, "<Leader> Ctrl+H/J/K/L",
                         {enumArg("direction", dirs, true, "direction")}));
        v.push_back(make(c::kTilePipToggle, "Toggle picture-in-picture", C::Tile, "<Leader> I"));
        v.push_back(make(c::kTileFitToggle, "Toggle fit mode", C::Tile, "<Leader> F"));
        v.push_back(make(c::kWorkspaceEditToggle, "Lock / unlock workspace editing", C::Workspace, "<Leader> Shift+L"));
        v.push_back(make(c::kWorkspaceLayoutSave, "Save layout", C::Workspace));  // palette only by design
        // Session control
        v.push_back(make(c::kSessionWake, "Wake focused endpoint", C::Session, "<Leader> W",
                         {strArg("endpoint", false, "endpoint reference")}));
        v.push_back(make(c::kSessionConnect, "Connect endpoint", C::Session, "<Leader> R",
                         {strArg("endpoint", false, "endpoint reference")}));
        v.push_back(make(c::kSessionReconnect, "Reconnect endpoint", C::Session, "",
                         {strArg("endpoint", false, "endpoint reference")}));
        v.push_back(make(c::kSessionDisconnect, "Disconnect transport", C::Session, "<Leader> D",
                         {strArg("endpoint", false, "endpoint reference")}, destructive));
        v.push_back(make(c::kSessionInspect, "Endpoint inspector", C::Session, "<Leader> E"));
        v.push_back(make(c::kSessionOutputToggle, "Suppress / resume output", C::Session, "<Leader> Q"));
        v.push_back(make(c::kSessionPersistenceToggle, "Toggle persistence policy", C::Session));
        v.push_back(make(c::kSessionSpecialKeySend, "Send special key", C::Session, "<Leader> S",
                         {enumArg("key", {"ctrl_alt_del", "print_screen", "super", "alt_tab", "ctrl_alt_backspace"},
                                  false, "special key")}));
        v.push_back(
            make(c::kProjectionInspect, "Publish / inspect virtual desktop projection", C::Projection, "<Leader> G"));
        // Media and data
        v.push_back(make(c::kAudioFollowFocus, "Audio follows focused endpoint", C::Audio, "<Leader> A"));
        v.push_back(make(c::kAudioPinToggle, "Pin / unpin focused audio", C::Audio, "<Leader> Shift+A"));
        v.push_back(make(c::kAudioMuteAll, "Mute all remote audio", C::Audio, "<Leader> U"));
        v.push_back(make(c::kClipboardHistory, "Clipboard history / provenance", C::Clipboard, "<Leader> C"));
        v.push_back(make(c::kClipboardPaste, "Paste into focused endpoint", C::Clipboard, "<Leader> V"));
        v.push_back(make(c::kClipboardClear, "Clear clipboard", C::Clipboard));
        v.push_back(make(c::kFileTransfer, "File transfer", C::Clipboard));
        // Security
        v.push_back(make(c::kSecurityInputRelease, "Release all remote input", C::Security));
        v.push_back(make(c::kSecurityShield, "Shield all remote sessions", C::Security));
        // Power (§14.7): never implicit, always confirmed.
        v.push_back(
            make(c::kEndpointLogout, "Log out remote user", C::Power, "", {strArg("endpoint", false, "")}, confirm));
        v.push_back(make(c::kEndpointLock, "Lock endpoint", C::Power, "", {strArg("endpoint", false, "")}));
        v.push_back(make(c::kEndpointSleep, "Sleep endpoint", C::Power, "", {strArg("endpoint", false, "")}, confirm));
        v.push_back(
            make(c::kEndpointRestart, "Restart endpoint", C::Power, "", {strArg("endpoint", false, "")}, confirm));
        v.push_back(
            make(c::kEndpointShutdown, "Shut down endpoint", C::Power, "", {strArg("endpoint", false, "")}, confirm));
        return v;
    }();
    return kAll;
}

Status registerBuiltinCommands(CommandRegistry& r) {
    for (const auto& d : builtinCommands())
        if (auto s = r.registerCommand(d); !s)
            return s;
    return {};
}

}  // namespace remotewm::domain

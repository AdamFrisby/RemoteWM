// Command registry (design §23.4). The QML UI, keyboard layer, CLI and automation
// API all invoke the same registry; the palette lists and fuzzy-searches it.
// Not thread-safe: owned and used by one thread (core's command dispatcher).
#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::domain {

using CommandId = std::string_view;

namespace commands {
// §23.4 list.
inline constexpr CommandId kWorkspaceActivate = "workspace.activate";
inline constexpr CommandId kWorkspaceOverview = "workspace.overview";
inline constexpr CommandId kWorkspaceEditToggle = "workspace.edit.toggle";
inline constexpr CommandId kTileFocusSlot = "tile.focus.slot";
inline constexpr CommandId kTileFocusDirection = "tile.focus.direction";
inline constexpr CommandId kTileZoomToggle = "tile.zoom.toggle";
inline constexpr CommandId kTileMove = "tile.move";
inline constexpr CommandId kTileResize = "tile.resize";
inline constexpr CommandId kSessionWake = "session.wake";
inline constexpr CommandId kSessionConnect = "session.connect";
inline constexpr CommandId kSessionReconnect = "session.reconnect";
inline constexpr CommandId kSessionDisconnect = "session.disconnect";
inline constexpr CommandId kSessionOutputToggle = "session.output.toggle";
inline constexpr CommandId kSessionSpecialKeySend = "session.special_key.send";
inline constexpr CommandId kAudioFollowFocus = "audio.follow_focus";
inline constexpr CommandId kAudioPinToggle = "audio.pin.toggle";
inline constexpr CommandId kClipboardPaste = "clipboard.paste";
inline constexpr CommandId kClipboardClear = "clipboard.clear";
inline constexpr CommandId kSecurityInputRelease = "security.input.release";
inline constexpr CommandId kSecurityShield = "security.shield";
// Remaining §12.2 default-map commands.
inline constexpr CommandId kWorkspaceLayoutSave = "workspace.layout.save";
inline constexpr CommandId kPaletteShow = "palette.show";
inline constexpr CommandId kTileFocusPrevious = "tile.focus.previous";
inline constexpr CommandId kTileFocusCycleRecent = "tile.focus.cycle_recent";
inline constexpr CommandId kTileFocusClear = "tile.focus.clear";
inline constexpr CommandId kInputCaptureEscape = "input.capture.escape";
inline constexpr CommandId kTilePeek = "tile.peek";
inline constexpr CommandId kTileSwapDirection = "tile.swap.direction";
inline constexpr CommandId kTilePipToggle = "tile.pip.toggle";
inline constexpr CommandId kTileFitToggle = "tile.fit.toggle";
inline constexpr CommandId kSessionInspect = "session.inspect";
inline constexpr CommandId kSessionPersistenceToggle = "session.persistence.toggle";
inline constexpr CommandId kProjectionInspect = "projection.inspect";
inline constexpr CommandId kAudioMuteAll = "audio.mute_all";
inline constexpr CommandId kClipboardHistory = "clipboard.history";
inline constexpr CommandId kFileTransfer = "file.transfer";
// §14.7 power actions: separate, explicit, confirmed commands.
inline constexpr CommandId kEndpointLogout = "endpoint.power.logout";
inline constexpr CommandId kEndpointLock = "endpoint.power.lock";
inline constexpr CommandId kEndpointSleep = "endpoint.power.sleep";
inline constexpr CommandId kEndpointRestart = "endpoint.power.restart";
inline constexpr CommandId kEndpointShutdown = "endpoint.power.shutdown";
}  // namespace commands

enum class CommandCategory { Workspace, Tile, Session, Audio, Clipboard, Security, Power, Projection, General };
std::string_view toString(CommandCategory) noexcept;

enum class ArgType { String, Integer, Bool, Enum };

struct ArgSpec {
    std::string name;
    ArgType type = ArgType::String;
    bool required = false;
    std::int64_t min = 0, max = 0;        // Integer (inclusive; ignored when min == max == 0)
    std::vector<std::string> enumValues;  // Enum
    std::string help;
};

struct CommandFlags {
    bool destructive = false;      // may lose remote state (power, disconnect)
    bool requiresConfirm = false;  // invoke() refuses unless InvokeOptions::confirmed
    bool paletteHidden = false;    // not listed in the palette
};

struct CommandDescriptor {
    std::string id;
    std::string title;
    CommandCategory category = CommandCategory::General;
    std::vector<ArgSpec> args;
    CommandFlags flags;
    std::string defaultBinding;  // §12.2 chord text, "" = palette only
};

using CommandArgs = std::map<std::string, std::string>;

struct InvokeOptions {
    bool confirmed = false;
    std::string source;  // "keyboard", "palette", "cli", "api" — for audit metadata
};

struct CommandInvocation {
    const CommandDescriptor& descriptor;
    const CommandArgs& args;
    const InvokeOptions& options;
};
using CommandHandler = std::function<Status(const CommandInvocation&)>;

// Subsequence fuzzy match, case-insensitive. nullopt = no match; higher is better.
std::optional<int> fuzzyScore(std::string_view query, std::string_view candidate) noexcept;

struct CommandMatch {
    const CommandDescriptor* descriptor = nullptr;
    int score = 0;
};

class CommandRegistry {
public:
    // AlreadyExists on duplicate id, InvalidArgument on a malformed descriptor.
    Status registerCommand(CommandDescriptor descriptor, CommandHandler handler = {});
    // NotFound when the command was never registered.
    Status setHandler(CommandId id, CommandHandler handler);
    const CommandDescriptor* lookup(CommandId id) const noexcept;
    bool contains(CommandId id) const noexcept { return lookup(id) != nullptr; }
    std::size_t size() const noexcept { return entries_.size(); }

    // Validates args against the schema without invoking.
    Status validateArgs(CommandId id, const CommandArgs& args) const;
    // NotFound: unknown id. InvalidArgument: schema violation. PermissionDenied:
    // confirmation required but not given. Unavailable: no handler bound.
    // Otherwise the handler's own status. Handler exceptions are caught -> Internal.
    Status invoke(CommandId id, const CommandArgs& args = {}, const InvokeOptions& options = {}) const;

    // Sorted by id; optionally filtered by category. Includes palette-hidden entries.
    std::vector<const CommandDescriptor*> list(std::optional<CommandCategory> category = std::nullopt) const;
    // Palette search: best of title / id score, descending, ties by title.
    // Empty query returns all palette-visible commands sorted by title.
    std::vector<CommandMatch> search(std::string_view query, std::size_t limit = 20) const;

private:
    struct Entry {
        CommandDescriptor descriptor;
        CommandHandler handler;
    };
    std::map<std::string, Entry, std::less<>> entries_;
};

// Descriptors for every command constant above.
const std::vector<CommandDescriptor>& builtinCommands();
// Registers all builtin descriptors (no handlers).
Status registerBuiltinCommands(CommandRegistry&);

}  // namespace remotewm::domain

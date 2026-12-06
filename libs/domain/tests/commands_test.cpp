#include "remotewm/domain/commands.h"

#include <gtest/gtest.h>

#include <set>
#include <stdexcept>

using namespace remotewm;
using namespace remotewm::domain;

TEST(Commands, BuiltinsCoverDesignList) {
    CommandRegistry r;
    ASSERT_TRUE(registerBuiltinCommands(r));
    // §23.4 verbatim.
    for (const char* id : {"workspace.activate",
                           "workspace.overview",
                           "workspace.edit.toggle",
                           "tile.focus.slot",
                           "tile.focus.direction",
                           "tile.zoom.toggle",
                           "tile.move",
                           "tile.resize",
                           "session.wake",
                           "session.connect",
                           "session.reconnect",
                           "session.disconnect",
                           "session.output.toggle",
                           "session.special_key.send",
                           "audio.follow_focus",
                           "audio.pin.toggle",
                           "clipboard.paste",
                           "clipboard.clear",
                           "security.input.release",
                           "security.shield"})
        EXPECT_TRUE(r.contains(id)) << id;
    EXPECT_EQ(r.size(), builtinCommands().size());
    std::set<std::string> ids, bindings;
    for (const auto& d : builtinCommands()) {
        EXPECT_TRUE(ids.insert(d.id).second) << d.id;
        EXPECT_FALSE(d.title.empty());
        if (!d.defaultBinding.empty()) {
            EXPECT_TRUE(bindings.insert(d.defaultBinding).second) << d.defaultBinding;
        }
    }
    // Save layout has no dangerous single chord (§12.2).
    EXPECT_TRUE(r.lookup(commands::kWorkspaceLayoutSave)->defaultBinding.empty());
    // Power commands are destructive + confirmed (§14.7).
    for (auto id : {commands::kEndpointShutdown, commands::kEndpointRestart, commands::kEndpointSleep,
                    commands::kEndpointLogout}) {
        EXPECT_TRUE(r.lookup(id)->flags.destructive);
        EXPECT_TRUE(r.lookup(id)->flags.requiresConfirm);
    }
    EXPECT_FALSE(registerBuiltinCommands(r));  // duplicates rejected
}

TEST(Commands, RegisterLookupInvoke) {
    CommandRegistry r;
    ASSERT_TRUE(registerBuiltinCommands(r));
    EXPECT_EQ(r.lookup("nope.nope"), nullptr);
    EXPECT_EQ(r.invoke("nope.nope").error().code, ErrorCode::NotFound);
    EXPECT_EQ(r.setHandler("nope.nope", {}).error().code, ErrorCode::NotFound);

    // No handler yet: honest Unavailable, never fake success.
    EXPECT_EQ(r.invoke(commands::kTileFocusSlot, {{"slot", "3"}}).error().code, ErrorCode::Unavailable);

    int calls = 0;
    std::string seen, source;
    ASSERT_TRUE(r.setHandler(commands::kTileFocusSlot, [&](const CommandInvocation& inv) -> Status {
        ++calls;
        seen = inv.args.at("slot");
        source = inv.options.source;
        EXPECT_EQ(inv.descriptor.id, "tile.focus.slot");
        return {};
    }));
    EXPECT_TRUE(r.invoke(commands::kTileFocusSlot, {{"slot", "3"}}, {.confirmed = false, .source = "keyboard"}));
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(seen, "3");
    EXPECT_EQ(source, "keyboard");

    // Schema violations never reach the handler.
    for (const CommandArgs& bad :
         {CommandArgs{}, CommandArgs{{"slot", "0"}}, CommandArgs{{"slot", "10"}}, CommandArgs{{"slot", "x"}},
          CommandArgs{{"slot", "3"}, {"extra", "1"}}, CommandArgs{{"slot", "3 "}}}) {
        auto s = r.invoke(commands::kTileFocusSlot, bad);
        ASSERT_FALSE(s);
        EXPECT_EQ(s.error().code, ErrorCode::InvalidArgument);
    }
    EXPECT_EQ(calls, 1);
    EXPECT_FALSE(r.validateArgs(commands::kTileFocusDirection, {{"direction", "sideways"}}));
    EXPECT_TRUE(r.validateArgs(commands::kTileFocusDirection, {{"direction", "left"}}));

    // Handler errors and exceptions are surfaced as Status.
    ASSERT_TRUE(r.setHandler(commands::kSessionWake, [](const CommandInvocation&) -> Status {
        return fail(ErrorCode::Unsupported, "no wake identity");
    }));
    EXPECT_EQ(r.invoke(commands::kSessionWake).error().code, ErrorCode::Unsupported);
    ASSERT_TRUE(r.setHandler(commands::kSessionConnect,
                             [](const CommandInvocation&) -> Status { throw std::runtime_error("boom"); }));
    EXPECT_EQ(r.invoke(commands::kSessionConnect).error().code, ErrorCode::Internal);
}

TEST(Commands, ConfirmationGate) {
    CommandRegistry r;
    ASSERT_TRUE(registerBuiltinCommands(r));
    int calls = 0;
    ASSERT_TRUE(r.setHandler(commands::kEndpointShutdown, [&](const CommandInvocation&) -> Status {
        ++calls;
        return {};
    }));
    auto s = r.invoke(commands::kEndpointShutdown);
    ASSERT_FALSE(s);
    EXPECT_EQ(s.error().code, ErrorCode::PermissionDenied);
    EXPECT_EQ(calls, 0);
    EXPECT_TRUE(r.invoke(commands::kEndpointShutdown, {}, {.confirmed = true, .source = "palette"}));
    EXPECT_EQ(calls, 1);
}

TEST(Commands, DescriptorValidation) {
    CommandRegistry r;
    CommandDescriptor d;
    d.id = "Bad Id";
    d.title = "x";
    EXPECT_EQ(r.registerCommand(d).error().code, ErrorCode::InvalidArgument);
    for (const char* id : {"", ".a", "a.", "a..b", "A.b"}) {
        d.id = id;
        EXPECT_FALSE(r.registerCommand(d)) << id;
    }
    d.id = "custom.thing";
    d.title = "";
    EXPECT_FALSE(r.registerCommand(d));
    d.title = "Custom thing";
    ArgSpec e;
    e.name = "mode";
    e.type = ArgType::Enum;
    d.args = {e};
    EXPECT_FALSE(r.registerCommand(d));  // enum without values
    d.args.clear();
    EXPECT_TRUE(r.registerCommand(d));
    EXPECT_EQ(r.registerCommand(d).error().code, ErrorCode::AlreadyExists);
    EXPECT_EQ(r.list().size(), 1u);
    EXPECT_EQ(r.list(CommandCategory::Power).size(), 0u);
}

TEST(Commands, FuzzyScoring) {
    EXPECT_FALSE(fuzzyScore("xyz", "Connect endpoint"));
    EXPECT_FALSE(fuzzyScore("connectt", "Connect"));
    EXPECT_EQ(fuzzyScore("", "anything"), 0);
    EXPECT_TRUE(fuzzyScore("CONN", "connect"));  // case-insensitive
    // Prefix beats scattered subsequence; word starts beat mid-word.
    EXPECT_GT(*fuzzyScore("con", "Connect endpoint"), *fuzzyScore("con", "Disconnect transport"));
    EXPECT_GT(*fuzzyScore("ft", "Focus tile"), *fuzzyScore("ft", "shift"));
    EXPECT_GT(*fuzzyScore("wake", "Wake"), *fuzzyScore("wake", "Wake focused endpoint"));
    EXPECT_TRUE(fuzzyScore("mute audio", "Mute all remote audio"));
}

TEST(Commands, PaletteSearch) {
    CommandRegistry r;
    ASSERT_TRUE(registerBuiltinCommands(r));
    auto hits = r.search("wake");
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits[0].descriptor->id, "session.wake");
    hits = r.search("shut");
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits[0].descriptor->id, "endpoint.power.shutdown");
    hits = r.search("session.disc");  // ids are searchable too
    ASSERT_FALSE(hits.empty());
    EXPECT_EQ(hits[0].descriptor->id, "session.disconnect");
    EXPECT_TRUE(r.search("qqqqzzzz").empty());
    EXPECT_EQ(r.search("e", 5).size(), 5u);
    for (std::size_t i = 1; i < hits.size(); ++i)
        EXPECT_GE(hits[i - 1].score, hits[i].score);

    // Empty query lists everything visible; hidden commands never appear.
    CommandDescriptor hidden;
    hidden.id = "debug.hidden";
    hidden.title = "Wake hidden debug";
    hidden.flags.paletteHidden = true;
    ASSERT_TRUE(r.registerCommand(hidden));
    EXPECT_EQ(r.search("", 1000).size(), builtinCommands().size());
    for (const auto& m : r.search("wake", 1000))
        EXPECT_NE(m.descriptor->id, "debug.hidden");
}

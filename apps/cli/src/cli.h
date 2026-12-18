#pragma once
// `remotewm` command line client (design §30.1). All state comes from remotewm-core over the
// local API; the CLI never reads the database or the vault.
#include <QMap>
#include <QString>
#include <QStringList>
#include <functional>
#include <iosfwd>
#include <optional>
#include <string>
#include <vector>

#include "remotewm/base/result.h"

namespace remotewm::cli {

// Stable process exit codes.
enum ExitCode : int {
    kExitOk = 0,
    kExitFailure = 1,         // generic / I/O failure
    kExitUsage = 2,           // bad arguments
    kExitCoreNotRunning = 3,  // cannot reach remotewm-core
    kExitRejected = 4,        // core refused the request / command
    kExitUnsupported = 5,     // capability honestly absent
    kExitTimeout = 6,         // --wait or RPC deadline expired
    kExitNotFound = 7,        // reference matched nothing
    kExitAmbiguous = 8,       // reference matched several objects
};

struct ParsedArgs {
    QStringList positionals;         // group, verb, operands
    QMap<QString, QString> options;  // value options, without leading "--"
    QStringList flags;               // boolean flags, without leading "--"
    bool has(const QString& flag) const { return flags.contains(flag); }
    QString opt(const QString& name, const QString& def = {}) const { return options.value(name, def); }
};

// Splits argv (without argv[0]). Errors are usage errors (InvalidArgument). Any option
// that would carry a secret on the command line (--password, --password=..., --secret,
// --passphrase, -p...) is rejected.
Result<ParsedArgs> parseArgs(const QStringList& args);

struct CommandSpec {
    const char* group;
    const char* verb;  // "" for single-word commands
    int minOperands;
    int maxOperands;  // -1 = unbounded
    const char* usage;
};
const std::vector<CommandSpec>& commandTable();
// Finds the command for the positionals and validates the operand count.
Result<const CommandSpec*> findCommand(const QStringList& positionals);

// Reference resolution (alias, name, slot, UUID or UUID prefix).
struct RefCandidate {
    std::string idBytes;  // 16 raw bytes
    std::string alias;
    std::string name;
    unsigned slot = 0;
};
// Index of the unique match; NotFound when nothing matches, InvalidArgument when ambiguous.
// Precedence: full UUID, alias, name, slot, UUID prefix (>= 4 hex digits).
Result<std::size_t> resolveRef(const std::vector<RefCandidate>& candidates, const std::string& ref,
                               const std::string& what);

struct Io {
    std::ostream* out = nullptr;
    std::ostream* err = nullptr;
    std::istream* in = nullptr;
    QString envSocket;                 // value of REMOTEWM_CORE_SOCKET ("" = unset)
    std::function<bool()> stdinIsTty;  // default: isatty(0)
    // No-echo prompt on the controlling terminal. Default implementation uses /dev/tty.
    std::function<Result<std::string>(const std::string& prompt)> promptSecret;
};
Io defaultIo();
int serveMcp(Io& io);

std::string usageText();
int run(const QStringList& args, Io& io);

}  // namespace remotewm::cli

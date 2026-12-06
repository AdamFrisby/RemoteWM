#pragma once
// Per-user IPC endpoint locations (design 24.1): $XDG_RUNTIME_DIR/remotewm/, dir 0700.
#include <QString>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

namespace remotewm::ipc {

// $REMOTEWM_RUNTIME_DIR, else $XDG_RUNTIME_DIR/remotewm, else /tmp/remotewm-<uid>. Not created.
QString runtimeDir();
// $REMOTEWM_CORE_SOCKET, else <runtimeDir>/core.sock
QString coreSocketPath();
// <runtimeDir>/w-<session uuid>.sock
QString workerSocketPath(const SessionId& sessionId);

// The name QLocalServer / QLocalSocket get for an endpoint path. POSIX: the path itself. Windows (ADR 0016): a pipe
// name; a path-like value (REMOTEWM_CORE_SOCKET, --socket, tests) is used as the name with '\\' turned into '/'
// (backslash is the only character a pipe name cannot contain).
QString localEndpointName(const QString& pathOrName);

// Creates dir (and parents) if needed, forces mode 0700 and verifies it is a real
// directory (not a symlink) owned by the calling user.
Status ensurePrivateDir(const QString& dir);

}  // namespace remotewm::ipc

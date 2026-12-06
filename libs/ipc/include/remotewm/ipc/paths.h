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

// Creates dir (and parents) if needed, forces mode 0700 and verifies it is a real
// directory (not a symlink) owned by the calling user.
Status ensurePrivateDir(const QString& dir);

}  // namespace remotewm::ipc

#pragma once
// Per-user IPC endpoint locations (design 24.1): $XDG_RUNTIME_DIR/rws/, dir 0700.
#include <QString>

#include "rws/base/ids.h"
#include "rws/base/result.h"

namespace rws::ipc {

// $RWS_RUNTIME_DIR, else $XDG_RUNTIME_DIR/rws, else /tmp/rws-<uid>. Not created.
QString runtimeDir();
// $RWS_CORE_SOCKET, else <runtimeDir>/core.sock
QString coreSocketPath();
// <runtimeDir>/w-<session uuid>.sock
QString workerSocketPath(const SessionId& sessionId);

// Creates dir (and parents) if needed, forces mode 0700 and verifies it is a real
// directory (not a symlink) owned by the calling user.
Status ensurePrivateDir(const QString& dir);

}  // namespace rws::ipc

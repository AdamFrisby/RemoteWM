// Worker process launch details that differ per OS (ADR 0002, ADR 0016).
#pragma once
#include <QString>

class QProcess;

namespace remotewm::core {

// <dir>/<name> (POSIX) or <dir>/<name>.exe (Windows).
QString workerExecutablePath(const QString& dir, const char* name);

// Windows: the worker starts inside its own job object (killed with core or its handle, one active process, UI
// limits: no clipboard / global atoms / desktop switching / foreign USER handles), with child-process creation
// disabled, extension points and remote / low-label images refused, and only its stdio handles inherited. The
// worker lowers itself to Low integrity after its IPC handshake (platform::lowerProcessIntegrity). POSIX: no-op
// (OS sandboxing there is AUTH-014).
void prepareWorkerProcess(QProcess* proc);

}  // namespace remotewm::core

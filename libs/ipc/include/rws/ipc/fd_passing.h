#pragma once
// SCM_RIGHTS helpers for the one-shot credential channel and inherited-handle worker
// launch (design 24.2). Operate on raw AF_UNIX socket fds; Qt-free.
#include <utility>

#include "rws/base/result.h"

namespace rws::ipc {

// Connected AF_UNIX SOCK_STREAM pair, both ends O_CLOEXEC.
Result<std::pair<int, int>> makeSocketPair();

// Sends one fd with a single marker byte. The caller keeps ownership of fdToSend.
Status sendFd(int socketFd, int fdToSend);

// Receives exactly one fd (O_CLOEXEC set). timeoutMs < 0 waits forever.
// Any unexpected extra fds are closed and reported as ProtocolError.
Result<int> recvFd(int socketFd, int timeoutMs = -1);

// Clears FD_CLOEXEC so the fd survives exec into a worker process.
Status setInheritable(int fd, bool inheritable);

}  // namespace rws::ipc

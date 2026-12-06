#pragma once
// Low-level SCM_RIGHTS helpers for raw AF_UNIX socket fds (inherited-handle worker launch, design
// 24.2; tests). Qt-free.
//
// NOT for use on a Connection's socket: sendFd() injects a marker byte that is not a frame and
// recvFd() steals stream bytes, either of which desynchronises the framed protocol. To pass
// descriptors alongside protocol messages use Connection::sendWithFds() / takeReceivedFds().
#include <utility>

#include "remotewm/base/result.h"

namespace remotewm::ipc {

// Connected AF_UNIX SOCK_STREAM pair, both ends O_CLOEXEC.
Result<std::pair<int, int>> makeSocketPair();

// Sends one fd with a single marker byte. The caller keeps ownership of fdToSend.
Status sendFd(int socketFd, int fdToSend);

// Receives exactly one fd (O_CLOEXEC set). timeoutMs < 0 waits forever.
// Any unexpected extra fds are closed and reported as ProtocolError.
Result<int> recvFd(int socketFd, int timeoutMs = -1);

// Clears FD_CLOEXEC so the fd survives exec into a worker process.
Status setInheritable(int fd, bool inheritable);

}  // namespace remotewm::ipc

// Minimal portable stream-socket helpers for remotewm-host (POSIX and Winsock).
#pragma once
#include <cstddef>

#include "remotewm/host/backend.h"

namespace remotewm::host::net {

// Winsock start-up on Windows (idempotent, thread-safe); no-op elsewhere. False when sockets are unusable.
bool init();
void closeSocket(SocketHandle s);
bool setNonBlocking(SocketHandle s);
void shutdownWrite(SocketHandle s);

// A connected pair of stream sockets inside this process. POSIX: socketpair(AF_UNIX). Windows: a loopback TCP
// connection made through a listener on 127.0.0.1:<ephemeral> that exists only for this call and accepts
// exactly the connection whose address matches our own connecting socket (anything else that races in is
// dropped), so no other process can end up holding either end.
bool socketPair(SocketHandle out[2]);

enum class IoStatus { Ok, WouldBlock, Closed, Error };
struct Io {
    IoStatus status = IoStatus::Error;
    std::size_t bytes = 0;
};
Io sendSome(SocketHandle s, const void* data, std::size_t size);  // never raises SIGPIPE
Io recvSome(SocketHandle s, void* data, std::size_t size);         // Closed = orderly end of stream

}  // namespace remotewm::host::net

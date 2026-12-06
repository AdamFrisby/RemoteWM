// Windows named-pipe peer identity (ADR 0016): which process is on the other end, whether it runs as the same user,
// and whether it is remote (SMB). Internal to libs/ipc.
#pragma once
#include <windows.h>

#include <cstdint>

#include "remotewm/base/result.h"

namespace remotewm::ipc::win {

struct PipePeer {
    DWORD pid = 0;
    bool sameUser = false;       // the peer process token's user SID equals ours
    bool remote = false;         // a client connected over the network (never accepted)
    std::uint32_t userHash = 0;  // FNV-1a of the peer's user SID string (logs, PeerCredentials::uid)
};

Result<PipePeer> pipePeer(HANDLE pipe);
std::uint32_t currentUserHash();

}  // namespace remotewm::ipc::win

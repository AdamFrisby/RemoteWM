// The seamless agent of a per-user remotewm-host in "attached" mode (ADR 0014): when the RemoteWM Host Service runs,
// the service owns the network listener and relays `open_tunnel{seamless_agent}` to the console user's remotewm-host
// over a named pipe, \\.\pipe\RemoteWMHost.agent.<session id>.
//
//   user side (remotewm-host.exe, attached): AgentPipeServer creates the pipe with a DACL of SYSTEM + this user only
//     (first instance: FILE_FLAG_FIRST_PIPE_INSTANCE, so a pipe somebody else created first is refused), reads the
//     one-line header "RWMAGENT1 <controller name>\n" and hands an in-process socket to the engine.
//   service side: connectAgentPipe() opens the pipe of the active console session and refuses it unless its server
//     process runs in that session AS THAT SESSION'S USER (GetNamedPipeServerSessionId / -ProcessId, token user SID
//     compared with WTSQueryUserToken's): another user or a process of another session cannot pose as the agent.
// Both ends relay the pipe to a socket with relaySocketAndPipe() (overlapped I/O: one thread per direction).
#pragma once
#include "win_util.h"

#include <atomic>
#include <functional>
#include <string>
#include <thread>

#include "remotewm/host/backend.h"

namespace remotewm::host::win {

std::wstring agentPipeName(DWORD sessionId);

// Relays bytes between `s` and the overlapped pipe handle `pipe` on two detached threads until either side ends;
// then closes both. Takes ownership of both handles.
void relaySocketAndPipe(SocketHandle s, HANDLE pipe);

// Service side: the active console session's agent pipe, verified (see above). Writes the header. INVALID_HANDLE_VALUE
// plus `why` when there is no such pipe or it fails verification.
HANDLE connectAgentPipe(const std::string& controllerName, std::string& why);

class AgentPipeServer {
public:
    // `onController(socket, name)`: the engine's end of a new seamless stream (as HostCompanionServer's TunnelSink).
    explicit AgentPipeServer(std::function<bool(SocketHandle, const std::string&)> onController);
    ~AgentPipeServer();
    bool start(std::string& why);
    void stop();

private:
    void loop();
    std::function<bool(SocketHandle, const std::string&)> onController_;
    std::wstring name_;
    HANDLE quit_ = nullptr;
    std::thread thread_;
    std::atomic<bool> stopping_{false};
};

}  // namespace remotewm::host::win

// RemoteWM Host Service (ADR 0014): the optional, per-machine, LocalSystem part of remotewm-host for Windows.
//
//   remotewm-host.exe --install-service [--port N] [--import DIR] [--no-start]   (administrator)
//   remotewm-host.exe --uninstall-service [--purge]                              (administrator)
//   remotewm-host.exe --service          what the service control manager runs (not for people)
//   remotewm-host.exe --stream-helper    what the service starts in the console session (not for people)
//
// The service owns the companion listener from boot (identity + enrolments in %ProgramData%\RemoteWM Host\state),
// serves start_stream through a SYSTEM helper in the active console session that follows the input desktop (lock /
// logon screen, UAC), calls SendSAS for Ctrl+Alt+Del, and relays seamless tunnels to the console user's remotewm-host
// ("attached" mode, agent_pipe.h).
#pragma once
#include "win_util.h"

#include <functional>
#include <string>

namespace remotewm::host::win {

inline constexpr const wchar_t* kServiceName = L"RemoteWMHostService";

// True while the RemoteWM Host Service is running or starting (any user may ask).
bool hostServiceRunning();

int runServiceDispatcher();
int runStreamHelper(HANDLE in, HANDLE out);

struct ServiceInstallOptions {
    int port = 0;            // 0: keep / the imported config's / the default
    std::wstring importDir;  // a per-user data directory (config.json + state\) whose identity and enrolments move over
    bool start = true;
};
using OutFn = std::function<void(const std::string&)>;
int installService(const ServiceInstallOptions& options, const OutFn& out);
int uninstallService(bool purge, const OutFn& out);

}  // namespace remotewm::host::win

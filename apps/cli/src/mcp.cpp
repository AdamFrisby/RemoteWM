// Stdio bridge only. The running shell owns permissions, method dispatch and the single-reader frame rings.
#include <iostream>

#include "cli.h"
#include "remotewm/ipc/client.h"
#include "remotewm/ipc/paths.h"

namespace remotewm::cli {

int serveMcp(Io& io) {
    ipc::Client agent((io.envSocket.isEmpty() ? ipc::coreSocketPath() : io.envSocket) + ".agents");
    agent.setAutoReconnect(false);
    if (!agent.connectBlocking(2500)) {
        *io.err << "Start remotewm-shell with --agent-endpoint <uuid> before connecting the MCP client.\n";
        return kExitCoreNotRunning;
    }
    // Bound memory even for an unterminated line. Each request has exactly one local response, including
    // an internal acknowledgement for notifications. Only complete JSON-RPC responses go to stdout.
    QByteArray line;
    char ch;
    while (io.in->get(ch)) {
        if (ch != '\n') {
            if (line.size() >= 65536) {
                *io.err << "MCP request exceeds 64 KiB\n";
                return kExitUsage;
            }
            line.append(ch);
            continue;
        }
        if (line.trimmed().isEmpty()) {
            line.clear();
            continue;
        }
        auto* connection = agent.connection();
        if (!connection || !connection->sendPayload(line))
            return kExitCoreNotRunning;
        line.clear();
        auto response = connection->waitForMessage(15000);
        if (!response) {
            *io.err << "Agent connection lost. Check the target before retrying an action.\n";
            return kExitFailure;
        }
        if (*response != "-") {
            io.out->write(response->constData(), response->size());
            *io.out << '\n' << std::flush;
            if (!*io.out)
                return kExitFailure;
        }
    }
    return kExitOk;
}

}  // namespace remotewm::cli

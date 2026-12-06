// Real Linux provider for DedicatedVirtualOutput: each output is an `Xvnc` process (TigerVNC,
// GPL — executed as a separate program, never linked) listening for RFB on 127.0.0.1 only,
// protected by a random one-time VNC password (0600 file) and an MIT-MAGIC-COOKIE X authority.
// The controller's normal VNC worker attaches through an authenticated tunnel (VDESK-010).
#pragma once
#include <chrono>
#include <string>
#include <vector>

#include "remotewm/projection/provider.h"

namespace remotewm::projection {

struct XvncOutputSpec {
    std::string name;                         // user-visible; also the companion marker "xvnc:<name>"
    std::vector<std::string> sessionCommand;  // optional argv launched with DISPLAY/XAUTHORITY set
};

struct XvncProviderConfig {
    EndpointId endpoint;
    std::string xvncPath = "Xvnc";
    std::string vncpasswdPath = "vncpasswd";  // used as `vncpasswd -f` to obfuscate the password
    std::string vncconfigPath = "vncconfig";  // optional: disconnects viewers on detach
    std::string runtimeDir;                   // 0700 dir for secrets; empty: $XDG_RUNTIME_DIR or /tmp
    std::vector<XvncOutputSpec> outputs;
    std::uint32_t maxOutputs = 4;
    std::chrono::milliseconds startupTimeout{10000};
    std::chrono::milliseconds stopTimeout{3000};
};

class XvncVirtualOutputProvider : public IVirtualDesktopProvider {
public:
    explicit XvncVirtualOutputProvider(XvncProviderConfig config);
    // Destroying the provider (companion shutdown) terminates every process it spawned.
    ~XvncVirtualOutputProvider() override;
    XvncVirtualOutputProvider(const XvncVirtualOutputProvider&) = delete;
    XvncVirtualOutputProvider& operator=(const XvncVirtualOutputProvider&) = delete;

    Result<std::vector<VirtualDesktopDescriptor>> enumerate() override;
    // Spawns the output if it is not running, otherwise re-attaches to the running one with
    // a freshly rotated one-time password.
    Result<ProjectionHandle> startProjection(const ProjectionRequest&) override;
    // Default: detach only — rotate the password to an undisclosed value and disconnect
    // viewers; Xvnc and the session command keep running. destroyVirtualOutput=true
    // terminates the session command and Xvnc; it also works after a detach, for the projection
    // that was attached last.
    Status stopProjection(ProjectionId, const StopOptions& = {}) override;
    Status activateForActiveOnly(VirtualDesktopId) override;   // Unsupported: not an active-only provider
    ProjectionCapabilities capabilities() const override;

    // Introspection (tests/diagnostics).
    struct OutputStatus {
        std::string name;
        bool running = false, attached = false;
        int xvncPid = -1, sessionPid = -1;
        std::string display;
        std::uint16_t rfbPort = 0;
        PixelSize size;
    };
    std::vector<OutputStatus> status() const;

private:
    struct Output;
    Output* findBySource(VirtualDesktopId);
    Status spawn(Output&, PixelSize);
    Status writePassword(Output&, std::string& passwordOut);
    void destroy(Output&);
    Status ensureRuntimeDir();

    XvncProviderConfig config_;
    std::string dir_;
    bool ownsDir_ = false;
    std::vector<Output*> outputs_;
};

}  // namespace remotewm::projection

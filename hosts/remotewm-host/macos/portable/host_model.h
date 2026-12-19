// Portable (Linux-testable) pieces of the macOS remotewm-host program: statistics arithmetic, the permission model and
// the command line (the same verbs as remotewm-host.exe on Windows, see ../README.md and ../../README.md).
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace remotewm::host::mac {

// ---- statistics -------------------------------------------------------------------------------------------------
// host_statistics64(HOST_VM_INFO64) page counts (mach/vm_statistics.h vm_statistics64) the computation uses.
struct VmPages {
    std::uint64_t free = 0, active = 0, inactive = 0, wired = 0, speculative = 0, purgeable = 0, internal = 0,
                  external = 0, compressor = 0;
};
// "Available" like Activity Monitor's "Memory Used" complement: total - (app memory + wired + compressed), where
// app memory = internal - purgeable pages. Clamped to [0, total].
std::uint64_t memAvailable(const VmPages& vm, std::uint64_t pageSize, std::uint64_t memTotal);
// host_statistics(HOST_CPU_LOAD_INFO) ticks (CPU_STATE_USER, SYSTEM, IDLE, NICE) -> busy / total.
struct CpuTicks {
    std::uint64_t busy = 0, total = 0;
};
CpuTicks cpuTicks(std::uint32_t user, std::uint32_t system, std::uint32_t idle, std::uint32_t nice);

// ---- permissions ------------------------------------------------------------------------------------------------
// macOS privacy permissions (TCC) remotewm-host needs. Without them it still runs and tells controllers why.
struct Permissions {
    bool screenRecording = false;  // CGPreflightScreenCaptureAccess(): window pixels and titles
    bool accessibility = false;    // AXIsProcessTrusted(): window actions, AX metadata, CGEventPost input
    bool operator==(const Permissions&) const = default;
};
// The running engine negotiates capabilities once. A new grant can require a
// restart, but a revoked permission must stop work in the current process.
enum class GrantState { Missing, Pending, Restart, Granted };
constexpr GrantState grantState(bool now, bool startup, bool requested) {
    if (!now) return requested ? GrantState::Pending : GrantState::Missing;
    return startup ? GrantState::Granted : GrantState::Restart;
}
constexpr bool ready(Permissions now, Permissions startup) {
    return now.screenRecording && now.accessibility && startup.screenRecording && startup.accessibility;
}
constexpr Permissions usablePermissions(Permissions now, Permissions startup, bool captureDenied) {
    return {now.screenRecording && startup.screenRecording && !captureDenied, now.accessibility && startup.accessibility};
}
// hello_ack "reason" texts (BackendCapabilities::captureUnavailable / inputUnavailable).
std::string captureUnavailableReason(const Permissions& p);
std::string inputUnavailableReason(const Permissions& p);
// The error token window requests answer while Accessibility is not granted.
inline constexpr const char* kAccessibilityRequired = "accessibility_required";
// One line for --status and the log.
std::string describe(const Permissions& p);

// ---- command line -----------------------------------------------------------------------------------------------
struct CommandLine {
    std::string command;   // "" = run; "--install", "--uninstall", "--enrol", "--list-controllers", "--revoke",
                           // "--fingerprint", "--status", "--permissions", "--version", "--help",
                           // internal: "--register-login-item", "--unregister-login-item"
    std::string scopes = "health,seamless";
    long ttl = 600;
    int port = 0;
    bool start = true;     // --no-start clears it
    bool purge = false;
    std::string positional;  // --revoke FINGERPRINT
    std::string outFile;     // --out FILE
    std::string error;       // non-empty: usage error
};
// argv without the program name. macOS adds "-psn_0_12345" when Finder launched old-style apps: ignored.
CommandLine parseCommandLine(const std::vector<std::string>& args);

}  // namespace remotewm::host::mac

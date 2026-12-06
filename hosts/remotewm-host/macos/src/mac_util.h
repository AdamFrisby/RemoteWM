// Small macOS helpers shared by the remotewm-host backend and program (Objective-C++ only).
#pragma once
#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>

#include "host_model.h"
#include "remotewm/host/image.h"

namespace remotewm::host::mac {

std::string toStd(NSString* s);
NSString* toNs(const std::string& s);

// ~/Library/Application Support/RemoteWM Host  (config.json, state/: identity key, enrolled controllers, audit.log)
std::filesystem::path dataDir();
// ~/Library/Logs/RemoteWM Host  (remotewm-host.log, rotated at 5 MiB)
std::filesystem::path logDir();
// ~/Applications/RemoteWM Host.app  (the per-user installed copy)
std::filesystem::path installedApp();
// ~/Library/LaunchAgents/<bundle id>.plist  (login item fallback when SMAppService refuses an unsigned build)
std::filesystem::path launchAgentPlist();
// The running bundle (".../remotewm-host.app") or "" when the executable does not run from a bundle.
std::filesystem::path selfBundle();
std::filesystem::path selfExecutable();
// The user-visible computer name (System Settings > General > Sharing), e.g. "Adam's MacBook Pro".
std::string computerName();
const char* bundleId();  // REMOTEWM_MAC_BUNDLE_ID (compile-time; the running bundle's id may differ in development)

// Renders `cg` at width x height into B,G,R,A rows top-down. premultiplied=false un-premultiplies.
std::optional<Image> renderCgImage(CGImageRef cg, std::int32_t width, std::int32_t height, bool premultiplied);
// Renders an NSImage into a square of at most `extent` pixels (aspect kept), non-premultiplied B,G,R,A.
std::optional<Image> renderNsImage(NSImage* image, std::int32_t extent);

// TCC state (cheap, no prompts). https://developer.apple.com/documentation/coregraphics/3656523-cgpreflightscreencaptureaccess
// and https://developer.apple.com/documentation/applicationservices/1460720-axisprocesstrusted
Permissions currentPermissions();
// Ask the system to prompt (each shows its dialog at most once per app identity; afterwards only Settings helps).
void requestScreenRecording();
void requestAccessibility();
// Opens System Settings at Privacy & Security > Screen Recording / Accessibility.
void openPrivacyPane(bool screenRecording);

std::uint64_t monotonicMs();

}  // namespace remotewm::host::mac

#import "mac_util.h"

#import <ApplicationServices/ApplicationServices.h>
#import <SystemConfiguration/SystemConfiguration.h>

#include <mach/mach_time.h>

#include <algorithm>
#include <cmath>
#include <cstring>

#ifndef REMOTEWM_MAC_BUNDLE_ID
#define REMOTEWM_MAC_BUNDLE_ID "org.remotewm.remotewm-host"
#endif

namespace fs = std::filesystem;

namespace remotewm::host::mac {

std::string toStd(NSString* s) {
    if (!s) return {};
    const char* u = s.UTF8String;
    return u ? std::string(u) : std::string();
}

NSString* toNs(const std::string& s) {
    NSString* r = [[NSString alloc] initWithBytes:s.data() length:s.size() encoding:NSUTF8StringEncoding];
    return r ? r : @"";
}

namespace {
fs::path home() {
    // NSHomeDirectory() is the real home for a non-sandboxed app (remotewm-host is not sandboxed: AX and CGEventPost
    // do not work from the App Sandbox).
    return fs::path(toStd(NSHomeDirectory()));
}
}  // namespace

fs::path dataDir() { return home() / "Library" / "Application Support" / "RemoteWM Host"; }
fs::path logDir() { return home() / "Library" / "Logs" / "RemoteWM Host"; }
fs::path installedApp() { return home() / "Applications" / "RemoteWM Host.app"; }
fs::path launchAgentPlist() { return home() / "Library" / "LaunchAgents" / (std::string(REMOTEWM_MAC_BUNDLE_ID) + ".plist"); }

fs::path selfBundle() {
    NSString* p = NSBundle.mainBundle.bundlePath;
    if (!p || ![p.pathExtension.lowercaseString isEqualToString:@"app"]) return {};
    return fs::path(toStd(p));
}

fs::path selfExecutable() {
    NSString* p = NSBundle.mainBundle.executablePath;
    if (p) return fs::path(toStd(p));
    return fs::path(toStd(NSProcessInfo.processInfo.arguments.firstObject));
}

std::string computerName() {
    // https://developer.apple.com/documentation/systemconfiguration/1517174-scdynamicstorecopycomputername
    CFStringRef name = SCDynamicStoreCopyComputerName(nullptr, nullptr);
    if (!name) return "Mac";
    std::string out = toStd((__bridge NSString*)name);
    CFRelease(name);
    return out.empty() ? std::string("Mac") : out;
}

const char* bundleId() { return REMOTEWM_MAC_BUNDLE_ID; }

std::optional<Image> renderCgImage(CGImageRef cg, std::int32_t w, std::int32_t h, bool premultiplied) {
    if (!cg || w <= 0 || h <= 0 || w > 8192 || h > 8192) return std::nullopt;
    Image img;
    img.width = w;
    img.height = h;
    img.bgra.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 4, 0);
    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    // kCGImageAlphaPremultipliedFirst + 32-bit little endian = B,G,R,A bytes in memory (the only alpha layout
    // CGBitmapContext supports for 8-bit RGB besides RGBA-premultiplied).
    CGContextRef ctx = CGBitmapContextCreate(img.bgra.data(), static_cast<size_t>(w), static_cast<size_t>(h), 8,
                                             static_cast<size_t>(w) * 4, cs,
                                             static_cast<uint32_t>(kCGImageAlphaPremultipliedFirst) | kCGBitmapByteOrder32Little);
    CGColorSpaceRelease(cs);
    if (!ctx) return std::nullopt;
    CGContextSetInterpolationQuality(ctx, kCGInterpolationHigh);
    // CG contexts are y-up; CGContextDrawImage draws the image upright into the bitmap whose first row is the top.
    CGContextDrawImage(ctx, CGRectMake(0, 0, w, h), cg);
    CGContextRelease(ctx);
    if (!premultiplied) {
        for (std::size_t i = 0; i + 3 < img.bgra.size(); i += 4) {
            const unsigned a = img.bgra[i + 3];
            if (a == 0 || a == 255) continue;
            for (int c = 0; c < 3; ++c) img.bgra[i + c] = static_cast<std::uint8_t>(std::min(255u, (img.bgra[i + c] * 255u + a / 2) / a));
        }
    }
    return img;
}

std::optional<Image> renderNsImage(NSImage* image, std::int32_t extent) {
    if (!image || extent <= 0) return std::nullopt;
    NSSize sz = image.size;
    if (sz.width <= 0 || sz.height <= 0) return std::nullopt;
    const double k = static_cast<double>(extent) / std::max(sz.width, sz.height);
    const auto w = static_cast<std::int32_t>(std::max(1.0, std::round(sz.width * k)));
    const auto h = static_cast<std::int32_t>(std::max(1.0, std::round(sz.height * k)));
    // Ask for the representation best suited to the pixel size we draw at.
    NSRect proposed = NSMakeRect(0, 0, w, h);
    CGImageRef cg = [image CGImageForProposedRect:&proposed context:nil hints:nil];
    return renderCgImage(cg, w, h, false);
}

Permissions currentPermissions() {
    Permissions p;
    p.screenRecording = CGPreflightScreenCaptureAccess();  // macOS 10.15+
    p.accessibility = AXIsProcessTrusted();
    return p;
}

void requestScreenRecording() { (void)CGRequestScreenCaptureAccess(); }

void requestAccessibility() {
    // https://developer.apple.com/documentation/applicationservices/1459186-axisprocesstrustedwithoptions
    NSDictionary* opts = @{(__bridge NSString*)kAXTrustedCheckOptionPrompt : @YES};
    (void)AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)opts);
}

void openPrivacyPane(bool screenRecording) {
    // Use the Privacy & Security extension. Pane names are also shown in the UI.
    NSString* url = screenRecording ? @"x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_ScreenCapture"
                                    : @"x-apple.systempreferences:com.apple.settings.PrivacySecurity.extension?Privacy_Accessibility";
    [NSWorkspace.sharedWorkspace openURL:[NSURL URLWithString:url]];
}

std::uint64_t monotonicMs() {
    static mach_timebase_info_data_t tb = [] {
        mach_timebase_info_data_t t{};
        mach_timebase_info(&t);
        return t;
    }();
    const std::uint64_t ns = mach_continuous_time() * tb.numer / tb.denom;
    return ns / 1000000u;
}

}  // namespace remotewm::host::mac

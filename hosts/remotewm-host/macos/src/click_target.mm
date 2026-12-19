#import "click_target.h"
#import <AppKit/AppKit.h>

#include <cmath>

namespace remotewm::host::mac {
namespace {
id attribute(AXUIElementRef el, CFStringRef key) {
    CFTypeRef value = nullptr;
    if (AXUIElementCopyAttributeValue(el, key, &value) != kAXErrorSuccess) return nil;
    return CFBridgingRelease(value);
}
}  // namespace

AxHit clickHit(AXUIElementRef target, pid_t pid, RectD expected, PointD point) {
    if (!target || !AXIsProcessTrusted()) return AxHit::Unverified;
    id system = CFBridgingRelease(AXUIElementCreateSystemWide());
    if (!system) return AxHit::Unverified;
    AXUIElementRef raw = nullptr;
    if (AXUIElementCopyElementAtPosition((__bridge AXUIElementRef)system, static_cast<float>(point.x),
                                         static_cast<float>(point.y), &raw) != kAXErrorSuccess || !raw)
        return AxHit::Unverified;
    __attribute__((objc_precise_lifetime)) id element = CFBridgingRelease(raw);
    AXUIElementRef el = (__bridge AXUIElementRef)element;
    pid_t owner = 0;
    if (AXUIElementGetPid(el, &owner) != kAXErrorSuccess || owner != pid) return AxHit::Unverified;
    if (!CFEqual(el, target)) {
        // AXWindow alone can identify a sheet's parent. Require the nearest top-level
        // element to agree too, so a sheet cannot authorize a click on its parent.
        id window = attribute(el, kAXWindowAttribute);
        id top = attribute(el, kAXTopLevelUIElementAttribute);
        if (!window || !top || !CFEqual((__bridge CFTypeRef)window, target) || !CFEqual((__bridge CFTypeRef)top, target))
            return AxHit::Unverified;
    }
    id position = attribute(target, kAXPositionAttribute);
    id size = attribute(target, kAXSizeAttribute);
    CGPoint p{};
    CGSize s{};
    if (!position || !size || CFGetTypeID((__bridge CFTypeRef)position) != AXValueGetTypeID() ||
        CFGetTypeID((__bridge CFTypeRef)size) != AXValueGetTypeID() ||
        !AXValueGetValue((__bridge AXValueRef)position, kAXValueTypeCGPoint, &p) ||
        !AXValueGetValue((__bridge AXValueRef)size, kAXValueTypeCGSize, &s))
        return AxHit::Unverified;
    return std::abs(p.x - expected.x) <= 1 && std::abs(p.y - expected.y) <= 1 &&
           std::abs(s.width - expected.w) <= 1 && std::abs(s.height - expected.h) <= 1 ? AxHit::Exact : AxHit::Unverified;
}

bool isShellOverlay(const CgWindow& w) {
    if (w.pid == NSProcessInfo.processInfo.processIdentifier && w.layer == kLevelStatus) {
        NSWindow* own = [NSApp windowWithWindowNumber:w.number];
        return own && own.ignoresMouseEvents;
    }
    if (w.layer != kLevelDock && w.layer != 23) return false;
    NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:w.pid];
    NSString* expected = w.layer == kLevelDock ? @"com.apple.dock" : @"com.apple.notificationcenterui";
    if (![app.bundleIdentifier isEqualToString:expected] || ![app.bundleURL.path hasPrefix:@"/System/Library/"]) return false;
    CGDirectDisplayID displays[32];
    uint32_t count = 0;
    if (CGGetActiveDisplayList(32, displays, &count) != kCGErrorSuccess) return false;
    for (uint32_t i = 0; i < count; ++i) {
        const CGRect frame = CGDisplayBounds(displays[i]);
        if (w.bounds == RectD{frame.origin.x, frame.origin.y, frame.size.width, frame.size.height}) return true;
    }
    return false;
}
}  // namespace remotewm::host::mac

#import "mac_backend.h"
#import "click_target.h"

#import <AppKit/AppKit.h>
#import <ApplicationServices/ApplicationServices.h>

#include <fcntl.h>
#include <mach/mach.h>
#include <mach/mach_host.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

#include "mac_util.h"
#include "sck_audio.h"
#include "audio_preference.h"
#include "remotewm/seamless/desktop_channel.h"
#include "remotewm/base/log.h"
#include "status_ui.h"

using namespace remotewm::seamless;

namespace remotewm::host::mac {

// <MacTypes.h> declares global ::Rect, ::Point and ::Size: these win inside the namespace.
using seamless::Point;
using seamless::Rect;
using seamless::Size;

namespace {

constexpr const char* kLog = "host.mac";
constexpr short kWakeSubtype = 0x5257;  // application-defined NSEvent that ends a wait()
constexpr std::uint64_t kWindowPollMs = 500, kPermissionPollMs = 2000, kAxRefreshMs = 2000;

// CoreFoundation ownership as a shared_ptr (CFRelease on the last reference).
using CfPtr = std::shared_ptr<const void>;
CfPtr adopt(CFTypeRef r) { return r ? CfPtr(r, [](const void* p) { CFRelease(p); }) : CfPtr(); }
CfPtr retainCf(CFTypeRef r) { return r ? adopt(CFRetain(r)) : CfPtr(); }
AXUIElementRef ax(const CfPtr& p) { return static_cast<AXUIElementRef>(const_cast<void*>(p.get())); }

// ---- Accessibility value helpers (ApplicationServices/HIServices AXUIElement.h, AXValue.h) ----
CFTypeRef copyAttr(AXUIElementRef el, CFStringRef attr) {
    CFTypeRef v = nullptr;
    if (!el || AXUIElementCopyAttributeValue(el, attr, &v) != kAXErrorSuccess) return nullptr;
    return v;
}
bool cfBool(CFTypeRef v, bool def = false) {
    if (v && CFGetTypeID(v) == CFBooleanGetTypeID()) return CFBooleanGetValue(static_cast<CFBooleanRef>(v));
    return def;
}
std::string cfString(CFTypeRef v) {
    if (v && CFGetTypeID(v) == CFStringGetTypeID()) return toStd((__bridge NSString*)v);
    return {};
}
bool axPoint(CFTypeRef v, CGPoint& p) {
    return v && CFGetTypeID(v) == AXValueGetTypeID() && AXValueGetType(static_cast<AXValueRef>(v)) == kAXValueTypeCGPoint &&
           AXValueGetValue(static_cast<AXValueRef>(v), kAXValueTypeCGPoint, &p);
}
bool axSize(CFTypeRef v, CGSize& s) {
    return v && CFGetTypeID(v) == AXValueGetTypeID() && AXValueGetType(static_cast<AXValueRef>(v)) == kAXValueTypeCGSize &&
           AXValueGetValue(static_cast<AXValueRef>(v), kAXValueTypeCGSize, &s);
}
AXError setBool(AXUIElementRef el, CFStringRef attr, bool on) {
    return AXUIElementSetAttributeValue(el, attr, on ? kCFBooleanTrue : kCFBooleanFalse);
}

// "AXFullScreen" has no constant in the public headers but is the attribute System Events and AppKit expose for
// windows with a full-screen button.
const CFStringRef kAxFullScreen = CFSTR("AXFullScreen");

std::vector<CgWindow> listWindows(CGWindowListOption opt) {
    std::vector<CgWindow> out;
    // https://developer.apple.com/documentation/coregraphics/1455137-cgwindowlistcopywindowinfo (front to back)
    NSArray* arr = CFBridgingRelease(CGWindowListCopyWindowInfo(opt, kCGNullWindowID));
    for (id obj in arr) {
        if (![obj isKindOfClass:NSDictionary.class]) continue;
        NSDictionary* d = obj;
        CgWindow w;
        w.number = [d[(__bridge NSString*)kCGWindowNumber] unsignedIntValue];
        w.pid = [d[(__bridge NSString*)kCGWindowOwnerPID] intValue];
        w.layer = [d[(__bridge NSString*)kCGWindowLayer] intValue];
        id bd = d[(__bridge NSString*)kCGWindowBounds];
        CGRect r;
        if ([bd isKindOfClass:NSDictionary.class] && CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bd, &r))
            w.bounds = RectD{r.origin.x, r.origin.y, r.size.width, r.size.height};
        NSNumber* a = d[(__bridge NSString*)kCGWindowAlpha];
        w.alpha = [a isKindOfClass:NSNumber.class] ? a.doubleValue : 1.0;
        w.onscreen = [d[(__bridge NSString*)kCGWindowIsOnscreen] boolValue];
        id owner = d[(__bridge NSString*)kCGWindowOwnerName], name = d[(__bridge NSString*)kCGWindowName];
        if ([owner isKindOfClass:NSString.class]) w.owner = toStd(owner);
        if ([name isKindOfClass:NSString.class]) w.name = toStd(name);
        if (w.number != 0) out.push_back(std::move(w));
        if (out.size() >= 4096) break;
    }
    return out;
}

pid_t frontmostPid() { return NSWorkspace.sharedWorkspace.frontmostApplication.processIdentifier; }

}  // namespace

// ---- implementation state -----------------------------------------------------------------------------------------

struct MacBackend::Impl {
    MacBackend* self = nullptr;
    pid_t ownPid = ::getpid();
    Permissions perm, lastObserved;
    std::unique_ptr<StatusUi> ui;
    MacAppCatalogue catalogue;
    SckCapture capture;
    SckAudio audio;
    bool audioAllowed = false;  // saved preference, independent of any live stream
    KeyboardLayout layout;
    KeyPlanner planner;
    ClickTracker clicks;
    std::uint32_t buttons = 0;  // protocol button bits held
    CGEventSourceRef source = nullptr;
    DesktopMapper mapper;
    Rect work;
    bool displaysDirty = true;
    std::uint64_t lastFrontCheck = 0;

    // event loop
    int kq = -1;
    CFFileDescriptorRef kqCf = nullptr;
    CFRunLoopSourceRef wakeSrc = nullptr;
    CFRunLoopRef mainLoop = nullptr;
    std::atomic<bool> wakeRequested{false};
    bool wakePosted = false;
    std::uint64_t wakePostedAt = 0;
    std::map<int, bool> registered;  // fd -> write filter registered
    std::vector<id> workspaceTokens;
    std::uint64_t lastWindowPoll = 0, lastPermPoll = 0;
    std::uint32_t windowSignature = 0;

    // per process
    struct Proc {
        std::string bundleId, name;
        std::uint64_t seenAt = 0;
    };
    std::map<pid_t, Proc> procs;
    struct AxWin {
        CfPtr el;
        AxWindowInfo info;
        std::string subrole;
        bool modal = false, fullscreen = false;
    };
    struct AppAx {
        CfPtr app, observer;
        std::vector<AxWin> windows;
        CfPtr focused;
        std::uint64_t refreshedAt = 0, seenAt = 0;
        std::uint32_t cgSignature = 0;
        bool framesComplete = false;
        bool dirty = true;
        bool observerFailed = false;
        std::uint64_t observerRetryAt = 0;
    };
    std::map<pid_t, AppAx> apps;
    // per window (last snapshot)
    struct WinRec {
        pid_t pid = 0;
        CfPtr el;                  // AX element (null: no AX counterpart / no Accessibility)
        RectD bounds;              // global points
        bool minimised = false, fullscreen = false, fills = false, popup = false, observed = false;
        bool sizeSettableKnown = false, sizeSettable = true;
        std::uint64_t seenAt = 0;
    };
    std::map<std::uint32_t, WinRec> wins;

    // ---- loop plumbing ----
    void postWakeEvent() {
        // One wake event in the queue is enough. If one was ever swallowed (a nested event loop dequeuing
        // application-defined events), the flag expires so waits never degrade to pure timeouts.
        const std::uint64_t now = monotonicMs();
        if (wakePosted && now < wakePostedAt + 500) return;
        wakePosted = true;
        wakePostedAt = now;
        NSEvent* ev = [NSEvent otherEventWithType:NSEventTypeApplicationDefined location:NSZeroPoint modifierFlags:0 timestamp:0
                                     windowNumber:0 context:nil subtype:kWakeSubtype data1:0 data2:0];
        [NSApp postEvent:ev atStart:NO];
    }

    void pump(NSDate* until) {
        @autoreleasepool {
            NSDate* limit = until;
            for (int i = 0; i < 256; ++i) {  // bounded; never dequeue an event we will not dispatch
                NSEvent* ev = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:limit inMode:NSDefaultRunLoopMode dequeue:YES];
                if (!ev) break;
                if (ev.type == NSEventTypeApplicationDefined && ev.subtype == kWakeSubtype) wakePosted = false;
                else [NSApp sendEvent:ev];
                limit = NSDate.distantPast;
            }
        }
    }

    void pumpBriefly(int ms) {
        const std::uint64_t until = monotonicMs() + static_cast<std::uint64_t>(ms);
        while (monotonicMs() < until) pump([NSDate dateWithTimeIntervalSinceNow:0.01]);
    }

    void markChanged() {
        self->changed_ = true;
        postWakeEvent();
    }

    // ---- displays ----
    void refreshDisplays() {
        CGDirectDisplayID ids[32];
        uint32_t n = 0;
        std::vector<RectD> rects;
        if (CGGetActiveDisplayList(32, ids, &n) == kCGErrorSuccess)
            for (uint32_t i = 0; i < n; ++i) {
                const CGRect b = CGDisplayBounds(ids[i]);
                rects.push_back(RectD{b.origin.x, b.origin.y, b.size.width, b.size.height});
            }
        double scale = 1.0;
        for (NSScreen* s in NSScreen.screens) scale = std::max(scale, static_cast<double>(s.backingScaleFactor));
        if (const char* env = std::getenv("REMOTEWM_HOST_MAC_SCALE")) scale = std::atof(env);
        mapper = DesktopMapper(rects, scale);
        // Work area: the primary display's visible frame (no menu bar, no Dock). Cocoa screen coordinates are y-up
        // with the origin at the primary display's bottom-left; CG global coordinates are y-down from its top-left.
        NSScreen* primary = NSScreen.screens.firstObject;
        if (primary) {
            const NSRect f = primary.frame, vf = primary.visibleFrame;
            const RectD g{vf.origin.x, f.size.height - (vf.origin.y + vf.size.height), vf.size.width, vf.size.height};
            work = mapper.toDesktop(g);
        }
        displaysDirty = false;
    }

    // ---- processes / AX ----
    Proc& proc(pid_t pid, std::uint64_t now) {
        auto it = procs.find(pid);
        if (it != procs.end()) {
            it->second.seenAt = now;
            return it->second;
        }
        Proc p;
        p.seenAt = now;
        NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:pid];
        p.bundleId = toStd(app.bundleIdentifier);
        p.name = toStd(app.localizedName);
        return procs.emplace(pid, std::move(p)).first->second;
    }

    static void axCallback(AXObserverRef, AXUIElementRef element, CFStringRef, void* refcon) {
        auto* d = static_cast<Impl*>(refcon);
        pid_t pid = 0;
        if (element && AXUIElementGetPid(element, &pid) == kAXErrorSuccess) {
            auto it = d->apps.find(pid);
            if (it != d->apps.end()) it->second.dirty = true;
        }
        d->markChanged();
    }

    void ensureObserver(pid_t pid, AppAx& a, std::uint64_t now) {
        if (a.observer || (a.observerFailed && now < a.observerRetryAt)) return;
        AXObserverRef obs = nullptr;
        // https://developer.apple.com/documentation/applicationservices/1460133-axobservercreate
        if (AXObserverCreate(pid, &Impl::axCallback, &obs) != kAXErrorSuccess || !obs) {
            a.observerFailed = true;
            a.observerRetryAt = now + 10000;
            return;
        }
        a.observer = adopt(obs);
        // Application-level notifications cover all of the app's windows (created / moved / resized / minimised).
        const CFStringRef notes[] = {kAXWindowCreatedNotification,     kAXFocusedWindowChangedNotification, kAXMainWindowChangedNotification,
                                     kAXWindowMovedNotification,       kAXWindowResizedNotification,        kAXWindowMiniaturizedNotification,
                                     kAXWindowDeminiaturizedNotification, kAXApplicationHiddenNotification, kAXApplicationShownNotification};
        for (CFStringRef n : notes) AXObserverAddNotification(obs, ax(a.app), n, this);
        CFRunLoopAddSource(CFRunLoopGetMain(), AXObserverGetRunLoopSource(obs), kCFRunLoopDefaultMode);
    }

    void dropObserver(AppAx& a) {
        if (a.observer)
            CFRunLoopRemoveSource(CFRunLoopGetMain(),
                                  AXObserverGetRunLoopSource(static_cast<AXObserverRef>(const_cast<void*>(a.observer.get()))),
                                  kCFRunLoopDefaultMode);
        a.observer.reset();
    }

    void observeWindow(WinRec& r, pid_t pid) {
        if (r.observed || !r.el) return;
        auto it = apps.find(pid);
        if (it == apps.end() || !it->second.observer) return;
        auto obs = static_cast<AXObserverRef>(const_cast<void*>(it->second.observer.get()));
        AXObserverAddNotification(obs, ax(r.el), kAXUIElementDestroyedNotification, this);
        AXObserverAddNotification(obs, ax(r.el), kAXTitleChangedNotification, this);
        r.observed = true;
    }

    void refreshAx(pid_t pid, AppAx& a, std::uint64_t now) {
        a.framesComplete = false;
        a.windows.clear();
        a.focused.reset();
        a.refreshedAt = now;
        a.dirty = false;
        CFTypeRef list = copyAttr(ax(a.app), kAXWindowsAttribute);
        CfPtr hold = adopt(list);
        a.focused = adopt(copyAttr(ax(a.app), kAXFocusedWindowAttribute));
        if (!list || CFGetTypeID(list) != CFArrayGetTypeID()) return;
        auto arr = static_cast<CFArrayRef>(list);
        // One IPC per window for everything we need.
        // https://developer.apple.com/documentation/applicationservices/1462008-axuielementcopymultipleattribute
        NSArray* attrs = @[ (__bridge NSString*)kAXPositionAttribute, (__bridge NSString*)kAXSizeAttribute,
                            (__bridge NSString*)kAXTitleAttribute, (__bridge NSString*)kAXMinimizedAttribute,
                            (__bridge NSString*)kAXSubroleAttribute, (__bridge NSString*)kAXModalAttribute,
                            (__bridge NSString*)kAxFullScreen ];
        bool validFrames = true;
        const CFIndex n = std::min<CFIndex>(CFArrayGetCount(arr), 256);
        for (CFIndex i = 0; i < n; ++i) {
            auto el = static_cast<AXUIElementRef>(const_cast<void*>(CFArrayGetValueAtIndex(arr, i)));
            CFArrayRef values = nullptr;
            if (AXUIElementCopyMultipleAttributeValues(el, (__bridge CFArrayRef)attrs, 0, &values) != kAXErrorSuccess || !values) continue;
            CfPtr holdValues = adopt(values);
            if (CFArrayGetCount(values) < 7) continue;
            AxWin w;
            w.el = retainCf(el);
            CGPoint p{};
            CGSize s{};
            if (!axPoint(CFArrayGetValueAtIndex(values, 0), p) || !axSize(CFArrayGetValueAtIndex(values, 1), s)) continue;
            if (!std::isfinite(p.x) || !std::isfinite(p.y) || !std::isfinite(s.width) || !std::isfinite(s.height) ||
                s.width <= 0 || s.height <= 0) validFrames = false;
            w.info.frame = RectD{p.x, p.y, s.width, s.height};
            w.info.title = cfString(CFArrayGetValueAtIndex(values, 2));
            w.info.minimised = cfBool(CFArrayGetValueAtIndex(values, 3));
            w.subrole = cfString(CFArrayGetValueAtIndex(values, 4));
            w.modal = cfBool(CFArrayGetValueAtIndex(values, 5));
            w.fullscreen = cfBool(CFArrayGetValueAtIndex(values, 6));
            w.info.standard = !w.modal && w.subrole == toStd((__bridge NSString*)kAXStandardWindowSubrole);
            a.windows.push_back(std::move(w));
        }
        // Failed reads and the 256-window cap must both disable auxiliary filtering.
        a.framesComplete = validFrames && a.windows.size() == static_cast<std::size_t>(CFArrayGetCount(arr));
        (void)pid;
    }

    // ---- window requests ----
    WinRec* rec(const RemoteWindow& w, std::string& err, bool needAx = true) {
        if (needAx && (!perm.accessibility || !AXIsProcessTrusted())) {
            err = kAccessibilityRequired;
            return nullptr;
        }
        auto it = wins.find(static_cast<std::uint32_t>(w.id));
        if (it == wins.end()) {
            err = "not_found";
            return nullptr;
        }
        if (needAx && !it->second.el) {
            err = "unsupported";
            return nullptr;
        }
        return &it->second;
    }

    bool activate(pid_t pid) {
        if (frontmostPid() == pid) return true;
        CfPtr app = adopt(AXUIElementCreateApplication(pid));
        setBool(ax(app), kAXFrontmostAttribute, true);
        for (int i = 0; i < 20 && frontmostPid() != pid; ++i) pumpBriefly(10);
        if (frontmostPid() == pid) return true;
        // NSRunningApplication activation (macOS 14 "cooperative activation" may refuse it for a background app;
        // the AX route above normally works for a process trusted for Accessibility).
        [[NSRunningApplication runningApplicationWithProcessIdentifier:pid] activateWithOptions:NSApplicationActivateAllWindows];
        for (int i = 0; i < 30 && frontmostPid() != pid; ++i) pumpBriefly(10);
        return frontmostPid() == pid;
    }

    // ---- input ----
    void postKey(const KeyEvent& e) {
        if (e.kind == KeyEvent::Kind::Key) {
            CGEventRef ev = CGEventCreateKeyboardEvent(source, static_cast<CGKeyCode>(e.vk), e.down);
            if (!ev) return;
            CGEventSetFlags(ev, static_cast<CGEventFlags>(e.flags));
            CGEventPost(kCGHIDEventTap, ev);
            CFRelease(ev);
            return;
        }
        // Text the layout cannot type: a key event pair carrying the string.
        // https://developer.apple.com/documentation/coregraphics/1456028-cgeventkeyboardsetunicodestring
        for (std::size_t off = 0, n = 0; off < e.text.size(); off += n) {
            n = std::min<std::size_t>(20, e.text.size() - off);
            if (n > 1 && off + n < e.text.size() && e.text[off + n - 1] >= 0xD800 && e.text[off + n - 1] <= 0xDBFF) --n;  // keep pairs
            for (bool down : {true, false}) {
                CGEventRef ev = CGEventCreateKeyboardEvent(source, 0, down);
                if (!ev) return;
                CGEventSetFlags(ev, 0);
                CGEventKeyboardSetUnicodeString(ev, static_cast<UniCharCount>(n), reinterpret_cast<const UniChar*>(e.text.data() + off));
                CGEventPost(kCGHIDEventTap, ev);
                CFRelease(ev);
            }
        }
    }

    void postMouse(MouseType type, std::uint32_t button, CGPoint at, std::int64_t clickState) {
        CGEventRef ev = CGEventCreateMouseEvent(source, static_cast<CGEventType>(type), at, static_cast<CGMouseButton>(button));
        if (!ev) return;
        if (clickState > 0) CGEventSetIntegerValueField(ev, kCGMouseEventClickState, clickState);
        CGEventSetFlags(ev, static_cast<CGEventFlags>(planner.heldFlags()));
        CGEventPost(kCGHIDEventTap, ev);
        CFRelease(ev);
    }
};

// ---- static trampolines -------------------------------------------------------------------------------------------

namespace {
// A readable controller socket only ends the wait: it is not a window-list change.
void kqCallback(CFFileDescriptorRef, CFOptionFlags, void* info) { static_cast<MacBackend*>(info)->onWakeSource(); }
void wakePerform(void* info) { static_cast<MacBackend*>(info)->onWakeSource(); }
void displayCallback(CGDirectDisplayID, CGDisplayChangeSummaryFlags flags, void* info) {
    if (flags & kCGDisplayBeginConfigurationFlag) return;
    static_cast<MacBackend*>(info)->onDisplaysChanged();
}
}  // namespace

// ---- lifecycle ----------------------------------------------------------------------------------------------------

MacBackend::MacBackend() : d_(std::make_unique<Impl>()) { d_->self = this; }

MacBackend::~MacBackend() {
    Impl& d = *d_;
    d.audio.stop();
    d.capture.stopAll();
    CGDisplayRemoveReconfigurationCallback(displayCallback, this);
    for (id t : d.workspaceTokens) [NSWorkspace.sharedWorkspace.notificationCenter removeObserver:t];
    for (auto& [_, a] : d.apps) d.dropObserver(a);
    if (d.wakeSrc) {
        CFRunLoopSourceInvalidate(d.wakeSrc);
        CFRelease(d.wakeSrc);
    }
    if (d.kqCf) {
        CFFileDescriptorInvalidate(d.kqCf);
        CFRelease(d.kqCf);
    }
    if (d.kq >= 0) ::close(d.kq);
    if (d.source) CFRelease(d.source);
    if (d.mainLoop) CFRelease(d.mainLoop);
}

bool MacBackend::init(std::string& error) {
    Impl& d = *d_;
    d.lastObserved = d.perm = permAtStart_ = currentPermissions();
    log::info(kLog, "permissions", {{"screen_recording", d.perm.screenRecording}, {"accessibility", d.perm.accessibility}});
    // A private event source: our synthetic events do not merge with the local user's modifier state, and local
    // hardware events are not suppressed after each injected event (the default is 0.25 s).
    // https://developer.apple.com/documentation/coregraphics/1408776-cgeventsourcesetlocaleventssuppr
    // REMOTEWM_HOST_MAC_EVENT_SOURCE=hid switches to the HID system state source (VERIFY.md, if modifiers misbehave).
    const char* es = std::getenv("REMOTEWM_HOST_MAC_EVENT_SOURCE");
    d.source = CGEventSourceCreate(es && std::strcmp(es, "hid") == 0 ? kCGEventSourceStateHIDSystemState : kCGEventSourceStatePrivate);
    if (d.source) CGEventSourceSetLocalEventsSuppressionInterval(d.source, 0.0);
    AXUIElementSetMessagingTimeout(ax(adopt(AXUIElementCreateSystemWide())), 0.3f);  // a hung app cannot stall us long

    d.mainLoop = static_cast<CFRunLoopRef>(const_cast<void*>(CFRetain(CFRunLoopGetMain())));
    d.kq = ::kqueue();
    if (d.kq < 0) {
        error = "kqueue failed";
        return false;
    }
    ::fcntl(d.kq, F_SETFD, FD_CLOEXEC);
    CFFileDescriptorContext fctx{0, this, nullptr, nullptr, nullptr};
    d.kqCf = CFFileDescriptorCreate(kCFAllocatorDefault, d.kq, false, kqCallback, &fctx);
    if (!d.kqCf) {
        error = "CFFileDescriptorCreate failed";
        return false;
    }
    CFRunLoopSourceRef ks = CFFileDescriptorCreateRunLoopSource(kCFAllocatorDefault, d.kqCf, 0);
    CFRunLoopAddSource(d.mainLoop, ks, kCFRunLoopCommonModes);
    CFRelease(ks);
    CFRunLoopSourceContext sctx{};
    sctx.info = this;
    sctx.perform = wakePerform;
    d.wakeSrc = CFRunLoopSourceCreate(kCFAllocatorDefault, 0, &sctx);
    CFRunLoopAddSource(d.mainLoop, d.wakeSrc, kCFRunLoopCommonModes);

    // Application launch / quit / activation / hide and Space switches change the window list.
    NSNotificationCenter* nc = NSWorkspace.sharedWorkspace.notificationCenter;
    for (NSNotificationName n in @[ NSWorkspaceDidLaunchApplicationNotification, NSWorkspaceDidTerminateApplicationNotification,
                                   NSWorkspaceDidActivateApplicationNotification, NSWorkspaceDidHideApplicationNotification,
                                   NSWorkspaceDidUnhideApplicationNotification, NSWorkspaceActiveSpaceDidChangeNotification ]) {
        Impl* dp = d_.get();
        id token = [nc addObserverForName:n object:nil queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification* note) {
                     NSRunningApplication* app = note.userInfo[NSWorkspaceApplicationKey];
                     if (app && [note.name isEqualToString:NSWorkspaceDidTerminateApplicationNotification]) {
                         auto it = dp->apps.find(app.processIdentifier);
                         if (it != dp->apps.end()) {
                             dp->dropObserver(it->second);
                             dp->apps.erase(it);
                         }
                         dp->procs.erase(app.processIdentifier);
                     }
                     dp->markChanged();
                   }];
        d.workspaceTokens.push_back(token);
    }
    CGDisplayRegisterReconfigurationCallback(displayCallback, this);
    d.refreshDisplays();
    d.catalogue.refresh();

    StatusUi::Callbacks cb;
    cb.quit = [this] { requestQuit(); };
    d.audioAllowed = allowsApplicationAudio([NSUserDefaults.standardUserDefaults objectForKey:kAppAudioPreference]);
    log::info(kLog, "application_audio", {{"allowed", d.audioAllowed}, {"available", sharingPermissions() != 0}});
    cb.audioAllowed = [this] { return d_->audioAllowed; };
    cb.setAudioAllowed = [this](bool allowed) {
        if (!allowed) d_->audio.stop();
        d_->audioAllowed = allowed;
        [NSUserDefaults.standardUserDefaults setBool:allowed forKey:kAppAudioPreference];
    };
    cb.refresh = [this] { d_->lastPermPoll = 0; };
    cb.restart = [this] { requestRestart(); };
    cb.enrolText = [this] { return enrolHandler_ ? enrolHandler_() : std::string(); };
    cb.logFolder = [] { return logDir().string(); };
    d.ui = std::make_unique<StatusUi>(std::move(cb));
    d.ui->create(permAtStart_);
    if (!d.perm.screenRecording || !d.perm.accessibility) d.ui->showPermissions();
    return true;
}

void MacBackend::requestQuit() {
    quit_ = true;
    wake();
}

void MacBackend::requestRestart() {
    log::info(kLog, "restart.requested");
    restart_ = true;
    requestQuit();
}

void MacBackend::showPermissionsWindow() {
    if (d_->ui) d_->ui->showPermissions();
}

std::string MacBackend::agentName() const { return "remotewm-host/0.1 (macos)"; }

BackendCapabilities MacBackend::capabilities() const {
    const Permissions& p = permAtStart_;
    BackendCapabilities c;
    // Window requests exist; without Accessibility each answers "accessibility_required" (more useful to a
    // controller than a missing capability).
    c.focus = c.raise = c.close = c.minimise = c.moveResize = true;
    c.nativeMaximise = false;  // emulated by the engine (zoom is app-defined on macOS)
    c.fullscreen = true;
    c.occlusion = true;
    c.capture = p.screenRecording;
    c.captureUnavailable = captureUnavailableReason(p);
    c.cursor = p.screenRecording;
    c.input = p.accessibility;
    c.inputUnavailable = inputUnavailableReason(p);
    c.icons = c.apps = c.stats = true;
    // Advertise protocol support separately from the local preference.
    c.desktopChannel = c.processPlayback = c.processPlaybackOnly = p.screenRecording && p.accessibility;
    return c;
}

std::uint8_t MacBackend::sharingPermissions() const {
    return d_->audioAllowed && ready(d_->perm, permAtStart_) && !d_->capture.permissionDenied()
               ? DesktopPacket::sound : 0;
}

std::string MacBackend::pollPlayback(bool) {
    d_->audio.stop();  // never share the desktop mix
    return {};
}

std::string MacBackend::pollProcessPlayback(const RemoteWindow& w, bool& failed) {
    const auto id = static_cast<std::uint32_t>(w.id);
    const auto it = d_->wins.find(id);
    failed = !sharingPermissions() || !w.pid || id != w.id || it == d_->wins.end() ||
             it->second.pid == d_->ownPid || it->second.pid != static_cast<pid_t>(w.pid) || it->second.popup;
    if (failed) { d_->audio.stop(); return {}; }
    return d_->audio.poll(id, w.pid, failed);
}

// ---- event loop ---------------------------------------------------------------------------------------------------

void MacBackend::onPlatformEvent() { d_->markChanged(); }

void MacBackend::onWakeSource() { d_->postWakeEvent(); }

void MacBackend::onDisplaysChanged() {
    d_->displaysDirty = true;
    d_->markChanged();
}

void MacBackend::wake() {
    d_->wakeRequested = true;
    if (!d_->wakeSrc || !d_->mainLoop) return;  // before init(): the first wait() polls anyway
    CFRunLoopSourceSignal(d_->wakeSrc);
    CFRunLoopWakeUp(d_->mainLoop);
}

void MacBackend::wait(std::span<const WaitSocket> sockets, int timeoutMs) {
    Impl& d = *d_;
    // 1. Keep the kqueue's filters in line with the sockets the engine cares about (level-triggered).
    std::vector<struct kevent> changes;
    std::map<int, bool> want;
    for (const auto& s : sockets)
        if (s.socket >= 0) want[static_cast<int>(s.socket)] = want[static_cast<int>(s.socket)] || s.write;
    for (const auto& [fd, wr] : want) {
        struct kevent k;
        auto old = d.registered.find(fd);
        // Always (idempotent): a closed fd's filter vanished with it, and its number may be reused by a new socket.
        EV_SET(&k, fd, EVFILT_READ, EV_ADD | EV_ENABLE | EV_RECEIPT, 0, 0, nullptr);
        changes.push_back(k);
        const bool hadWrite = old != d.registered.end() && old->second;
        if (wr || hadWrite) {
            EV_SET(&k, fd, EVFILT_WRITE, (wr ? EV_ADD | EV_ENABLE : EV_DELETE) | EV_RECEIPT, 0, 0, nullptr);
            changes.push_back(k);
        }
    }
    for (const auto& [fd, wr] : d.registered)
        if (!want.contains(fd)) {  // closed sockets are removed by the kernel already; receipts swallow ENOENT
            struct kevent k;
            EV_SET(&k, fd, EVFILT_READ, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
            changes.push_back(k);
            if (wr) {
                EV_SET(&k, fd, EVFILT_WRITE, EV_DELETE | EV_RECEIPT, 0, 0, nullptr);
                changes.push_back(k);
            }
        }
    if (!changes.empty()) {
        std::vector<struct kevent> receipts(changes.size());
        const timespec zero{0, 0};
        (void)::kevent(d.kq, changes.data(), static_cast<int>(changes.size()), receipts.data(), static_cast<int>(receipts.size()), &zero);
    }
    d.registered = std::move(want);
    // 2. Anything ready already? (Does not consume level-triggered readiness.)
    struct kevent ready[16];
    const timespec zero{0, 0};
    const bool readyNow = ::kevent(d.kq, nullptr, 0, ready, 16, &zero) > 0;
    // 3. Pump AppKit / run-loop events until something happens or the timeout passes.
    const bool poll = readyNow || timeoutMs <= 0 || d.wakeRequested.exchange(false);
    if (!poll) CFFileDescriptorEnableCallBacks(d.kqCf, kCFFileDescriptorReadCallBack);
    d.pump(poll ? NSDate.distantPast : [NSDate dateWithTimeIntervalSinceNow:static_cast<double>(timeoutMs) / 1000.0]);
    d.wakeRequested = false;

    // 4. Periodic chores.
    const std::uint64_t now = monotonicMs();
    if (now >= d.lastWindowPoll + kWindowPollMs) {
        d.lastWindowPoll = now;
        // Safety net for changes no notification reported (other Spaces, apps without AX support).
        std::string sig = std::to_string(frontmostPid());
        for (const CgWindow& w : listWindows(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements))
            sig += "|" + std::to_string(w.number) + ":" + std::to_string(static_cast<long>(w.bounds.x)) + "," +
                   std::to_string(static_cast<long>(w.bounds.y)) + "," + std::to_string(static_cast<long>(w.bounds.w)) + "," +
                   std::to_string(static_cast<long>(w.bounds.h));
        const std::uint32_t h = fnv1a(sig);
        if (h != d.windowSignature) {
            d.windowSignature = h;
            changed_ = true;
            d.capture.windowsChanged();
        }
        d.capture.collect(now);
    }
    if (now >= d.lastPermPoll + kPermissionPollMs) {
        d.lastPermPoll = now;
        Permissions p = currentPermissions();
        const bool denied = d.capture.permissionDenied();
        if (denied) p.screenRecording = false;
        const Permissions usable = usablePermissions(p, permAtStart_, denied);
        if (!usable.screenRecording || !usable.accessibility) d.audio.stop();
        if (d.perm.screenRecording && !usable.screenRecording) d.capture.stopAll();
        if (d.perm.accessibility && !usable.accessibility) {
            releaseKeys();
            releaseButtons();
        }
        if (d.perm != usable) changed_ = true;
        d.perm = usable;
        if (p != d.lastObserved) {
            log::info(kLog, "permissions.changed", {{"screen_recording", p.screenRecording}, {"accessibility", p.accessibility}});
            d.lastObserved = p;
        }
        if (d.ui) d.ui->permissionsChanged(p, permAtStart_);
        d.catalogue.refresh();
    }
}

// ---- window model -------------------------------------------------------------------------------------------------

Rect MacBackend::workArea() {
    if (d_->displaysDirty) d_->refreshDisplays();
    return d_->work;
}

DesktopSnapshot MacBackend::snapshot() {
    Impl& d = *d_;
    @autoreleasepool {
        d.refreshDisplays();
        const std::uint64_t now = monotonicMs();
        DesktopSnapshot s;
        s.desktopWidth = d.mapper.desktopSize().w;
        s.desktopHeight = d.mapper.desktopSize().h;
        const std::vector<CgWindow> all = listWindows(kCGWindowListOptionAll | kCGWindowListExcludeDesktopElements);
        const pid_t front = frontmostPid();
        const bool axOk = d.perm.accessibility;

        // Candidates per process (front-to-back order kept).
        std::map<pid_t, std::vector<std::size_t>> byPid;
        for (std::size_t i = 0; i < all.size(); ++i) {
            const CgWindow& w = all[i];
            if (w.pid == d.ownPid || w.pid <= 0 || systemOwner(w.owner) || w.layer < 0 || w.layer >= kLevelScreenSaver) continue;
            byPid[w.pid].push_back(i);
        }
        // AX per process: refreshed when its observer said so, its CG windows changed, or every 2 s.
        std::map<std::size_t, std::pair<pid_t, std::size_t>> axOf;  // CG index -> (pid, AX window index)
        std::vector<bool> auxiliary(all.size());
        if (axOk) {
            for (auto& [pid, idx] : byPid) {
                auto& a = d.apps[pid];
                a.seenAt = now;
                if (!a.app) a.app = adopt(AXUIElementCreateApplication(pid));
                d.ensureObserver(pid, a, now);
                std::string sig;
                for (std::size_t i : idx)
                    sig += std::to_string(all[i].number) + ":" + std::to_string(static_cast<long>(all[i].bounds.x)) + "," +
                           std::to_string(static_cast<long>(all[i].bounds.y)) + "," + std::to_string(static_cast<long>(all[i].bounds.w)) +
                           "," + std::to_string(static_cast<long>(all[i].bounds.h)) + (all[i].onscreen ? "+" : "-") + ";";
                const std::uint32_t cgSig = fnv1a(sig);
                if (a.dirty || cgSig != a.cgSignature || now >= a.refreshedAt + kAxRefreshMs) {
                    a.cgSignature = cgSig;
                    d.refreshAx(pid, a, now);
                }
                std::vector<CgWindow> cgs;
                for (std::size_t i : idx) cgs.push_back(all[i]);
                std::vector<AxWindowInfo> infos;
                for (const auto& w : a.windows) infos.push_back(w.info);
                const auto match = matchAxToCg(infos, cgs);
                for (auto k : auxiliaryWindows(cgs, infos, match, a.framesComplete)) auxiliary[idx[k]] = true;
                for (std::size_t k = 0; k < match.size(); ++k)
                    if (match[k]) axOf[idx[*match[k]]] = {pid, k};
            }
            std::erase_if(d.apps, [&](auto& kv) {
                if (kv.second.seenAt + 30000 >= now) return false;
                d.dropObserver(kv.second);
                return true;
            });
        }

        // Managed windows first (so popups know whether their owner has one), then popups.
        struct Out {
            RemoteWindow w;
            bool minimised;
        };
        std::vector<Out> topFirst;
        std::set<pid_t> managedPids;
        std::map<pid_t, RemoteWindowId> frontManaged;  // per process: its front-most visible managed window
        std::vector<Classification> cls(all.size());
        for (int pass = 0; pass < 2; ++pass) {
            for (std::size_t i = 0; i < all.size(); ++i) {
                const CgWindow& cg = all[i];
                if (auxiliary[i] || !byPid.contains(cg.pid)) continue;
                auto am = axOf.find(i);
                const Impl::AxWin* axw = am != axOf.end() ? &d.apps[am->second.first].windows[am->second.second] : nullptr;
                std::optional<bool> matched;
                if (axOk) matched = axw != nullptr;
                if (pass == 0) {
                    cls[i] = classify(cg, d.ownPid, true, matched);
                    if (cls[i].cls != WindowClass::Managed) continue;
                } else {
                    if (cls[i].cls == WindowClass::Managed) continue;
                    cls[i] = classify(cg, d.ownPid, managedPids.contains(cg.pid), matched);
                    if (cls[i].cls != WindowClass::Popup) continue;
                }
                const bool minimised = axw && axw->info.minimised;
                if (!cg.onscreen && !minimised) continue;  // other Spaces, hidden apps: not on this desktop now
                if (pass == 1 && !cg.onscreen) continue;
                RemoteWindow w;
                w.id = cg.number;
                Impl::Proc& pr = d.proc(cg.pid, now);
                w.title = axw && !axw->info.title.empty() ? axw->info.title : cg.name;
                w.pid = static_cast<std::uint32_t>(cg.pid);
                w.appId = w.wmClass = !pr.bundleId.empty() ? pr.bundleId : cg.owner;
                w.wmInstance = cg.owner;
                w.rect = d.mapper.toDesktop(cg.bounds);
                w.frame = FrameExtents{};
                w.state = WindowState{};
                w.state.mapped = true;
                w.state.minimised = minimised;
                w.state.overrideRedirect = pass == 1;
                w.type = cls[i].type;
                Impl::WinRec& r = d.wins[cg.number];
                r.pid = cg.pid;
                r.el = axw ? axw->el : CfPtr();
                r.bounds = cg.bounds;
                r.minimised = minimised;
                r.popup = pass == 1;
                r.seenAt = now;
                if (pass == 0) {
                    managedPids.insert(cg.pid);
                    if (axw) {
                        if (axw->subrole == toStd((__bridge NSString*)kAXDialogSubrole) ||
                            axw->subrole == toStd((__bridge NSString*)kAXSystemDialogSubrole))
                            w.type = WindowType::Dialog;
                        else if (axw->subrole == toStd((__bridge NSString*)kAXFloatingWindowSubrole) ||
                                 axw->subrole == toStd((__bridge NSString*)kAXSystemFloatingWindowSubrole))
                            w.type = WindowType::Utility;
                        w.state.modal = axw->modal;
                        w.state.fullscreen = axw->fullscreen;
                        auto& app = d.apps[cg.pid];
                        w.state.focused = cg.pid == front && app.focused && CFEqual(app.focused.get(), axw->el.get());
                        d.observeWindow(r, cg.pid);
                        if (!r.sizeSettableKnown) {
                            Boolean settable = true;
                            if (AXUIElementIsAttributeSettable(ax(axw->el), kAXSizeAttribute, &settable) == kAXErrorSuccess)
                                r.sizeSettable = settable;
                            r.sizeSettableKnown = true;
                        }
                        if (!r.sizeSettable && !minimised) w.hints.min = w.hints.max = Size{w.rect.w, w.rect.h};
                    } else if (!axOk) {
                        w.state.focused = cg.pid == front && cg.onscreen && !frontManaged.contains(cg.pid);
                    }
                    r.fullscreen = w.state.fullscreen;
                    r.fills = !minimised && fillsWorkArea(w.rect, d.work, static_cast<std::int32_t>(std::ceil(2 * d.mapper.scale())));
                    w.state.maximised = r.fills;
                    if (cg.onscreen && !frontManaged.contains(cg.pid)) frontManaged[cg.pid] = w.id;
                    const std::string appKey = !pr.bundleId.empty() ? pr.bundleId : cg.owner;
                    w.iconSerial = fnv1a(appKey);
                    w.desktopFile = d.catalogue.idForBundleId(pr.bundleId);
                } else {
                    if (auto f = frontManaged.find(cg.pid); f != frontManaged.end()) w.parent = w.transientFor = f->second;
                }
                topFirst.push_back(Out{std::move(w), minimised});
            }
        }
        // Restore front-to-back order (managed and popups were collected in two passes).
        std::map<RemoteWindowId, std::size_t> order;
        for (std::size_t i = 0; i < all.size(); ++i) order.emplace(all[i].number, i);
        std::stable_sort(topFirst.begin(), topFirst.end(), [&](const Out& a, const Out& b) { return order[a.w.id] < order[b.w.id]; });
        // Bottom-to-top: minimised windows at the very bottom, then the visible ones back to front.
        for (const Out& o : topFirst)
            if (o.minimised) s.windows.push_back(o.w);
        for (auto it = topFirst.rbegin(); it != topFirst.rend(); ++it)
            if (!it->minimised) s.windows.push_back(it->w);
        for (auto& w : s.windows) {
            w.rect.w = std::clamp(w.rect.w, 0, 32767);
            w.rect.h = std::clamp(w.rect.h, 0, 32767);
        }
        if (s.windows.size() > Limits{}.maxWindows) s.windows.erase(s.windows.begin(), s.windows.end() - static_cast<std::ptrdiff_t>(Limits{}.maxWindows));
        std::erase_if(d.wins, [&](const auto& kv) { return kv.second.seenAt != now && kv.second.seenAt + 60000 < now; });
        std::erase_if(d.procs, [&](const auto& kv) { return kv.second.seenAt + 60000 < now; });
        return s;
    }
}

// ---- window requests ----------------------------------------------------------------------------------------------

std::string MacBackend::focus(const RemoteWindow& w) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    if (r->minimised) setBool(ax(r->el), kAXMinimizedAttribute, false);
    if (!d_->activate(r->pid)) return "focus_failed";
    setBool(ax(r->el), kAXMainAttribute, true);
    AXUIElementPerformAction(ax(r->el), kAXRaiseAction);
    changed_ = true;
    return {};
}

std::string MacBackend::raise(const RemoteWindow& w) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    return AXUIElementPerformAction(ax(r->el), kAXRaiseAction) == kAXErrorSuccess ? "" : "unsupported";
}

std::string MacBackend::close(const RemoteWindow& w) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    // Polite close: the window's own close button, exactly what a click on the red traffic light does.
    CfPtr button = adopt(copyAttr(ax(r->el), kAXCloseButtonAttribute));
    if (!button) return "unsupported";
    return AXUIElementPerformAction(ax(button), kAXPressAction) == kAXErrorSuccess ? "" : "unsupported";
}

std::string MacBackend::minimise(const RemoteWindow& w) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    return setBool(ax(r->el), kAXMinimizedAttribute, true) == kAXErrorSuccess ? "" : "unsupported";
}

std::string MacBackend::maximise(const RemoteWindow&) { return "unsupported"; }  // nativeMaximise = false

std::string MacBackend::restore(const RemoteWindow& w) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    if (r->minimised) return setBool(ax(r->el), kAXMinimizedAttribute, false) == kAXErrorSuccess ? "" : "unsupported";
    if (r->fullscreen) return setBool(ax(r->el), kAxFullScreen, false) == kAXErrorSuccess ? "" : "unsupported";
    if (r->fills) {  // zoomed by the user: the zoom button toggles back to the previous frame
        CfPtr zoom = adopt(copyAttr(ax(r->el), kAXZoomButtonAttribute));
        if (zoom && AXUIElementPerformAction(ax(zoom), kAXPressAction) == kAXErrorSuccess) return {};
        return "unsupported";
    }
    return {};
}

std::string MacBackend::setFullscreen(const RemoteWindow& w, bool on) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    Boolean settable = false;
    if (AXUIElementIsAttributeSettable(ax(r->el), kAxFullScreen, &settable) != kAXErrorSuccess || !settable) return "unsupported";
    return setBool(ax(r->el), kAxFullScreen, on) == kAXErrorSuccess ? "" : "unsupported";
}

std::string MacBackend::setClientRect(const RemoteWindow& w, Size size, std::optional<Point> position) {
    std::string err;
    Impl::WinRec* r = d_->rec(w, err);
    if (!r) return err;
    if (r->minimised) setBool(ax(r->el), kAXMinimizedAttribute, false);
    if (r->fullscreen) {
        setBool(ax(r->el), kAxFullScreen, false);  // the exit animation takes ~1 s; the size applies after it
        d_->pumpBriefly(50);
    }
    const double k = d_->mapper.scale();
    CGSize sz = CGSizeMake(size.w / k, size.h / k);
    AXValueRef sv = AXValueCreate(kAXValueTypeCGSize, &sz);
    CfPtr holdSize = adopt(sv);
    AXError e = AXUIElementSetAttributeValue(ax(r->el), kAXSizeAttribute, sv);
    if (position) {
        const PointD g = d_->mapper.toGlobal(*position);
        CGPoint pt = CGPointMake(g.x, g.y);
        AXValueRef pv = AXValueCreate(kAXValueTypeCGPoint, &pt);
        CfPtr holdPos = adopt(pv);
        AXUIElementSetAttributeValue(ax(r->el), kAXPositionAttribute, pv);
        // Again: macOS clamps a size to the display the window is on before the move.
        e = AXUIElementSetAttributeValue(ax(r->el), kAXSizeAttribute, sv);
    }
    changed_ = true;
    return e == kAXErrorSuccess ? "" : e == kAXErrorAttributeUnsupported ? "unsupported" : "";
}

// ---- icons, apps, stats -------------------------------------------------------------------------------------------

std::optional<WindowIcon> MacBackend::windowIcon(const RemoteWindow& w) {
    @autoreleasepool {
        NSRunningApplication* app = [NSRunningApplication runningApplicationWithProcessIdentifier:static_cast<pid_t>(w.pid)];
        auto img = renderNsImage(app.icon, 48);
        if (!img || img->empty()) return std::nullopt;
        WindowIcon icon;
        icon.serial = w.iconSerial;
        icon.width = img->width;
        icon.height = img->height;
        icon.argb = std::move(img->bgra);
        return icon;
    }
}

// Only the very first list_apps after start-up can wait for the background scan (this thread also runs AppKit).
std::vector<AppEntry> MacBackend::appCatalogue() { return d_->catalogue.entries(5000); }

std::string MacBackend::launch(std::string_view appId) {
    const std::string err = d_->catalogue.launch(appId);
    if (err.empty()) changed_ = true;
    return err;
}

CpuTimes MacBackend::cpuTimes() {
    static const mach_port_t host = mach_host_self();
    host_cpu_load_info_data_t info{};
    mach_msg_type_number_t count = HOST_CPU_LOAD_INFO_COUNT;
    // https://developer.apple.com/documentation/kernel/1502546-host_statistics
    if (host_statistics(host, HOST_CPU_LOAD_INFO, reinterpret_cast<host_info_t>(&info), &count) != KERN_SUCCESS) return {};
    const CpuTicks t = cpuTicks(info.cpu_ticks[CPU_STATE_USER], info.cpu_ticks[CPU_STATE_SYSTEM], info.cpu_ticks[CPU_STATE_IDLE],
                                info.cpu_ticks[CPU_STATE_NICE]);
    return CpuTimes{t.busy, t.total, true};
}

HostStats MacBackend::hostStats() {
    static const mach_port_t host = mach_host_self();
    HostStats s;
    s.cpus = static_cast<std::uint32_t>(NSProcessInfo.processInfo.activeProcessorCount);
    std::uint64_t memsize = 0;
    std::size_t len = sizeof memsize;
    if (::sysctlbyname("hw.memsize", &memsize, &len, nullptr, 0) == 0) s.memTotal = memsize;
    vm_statistics64_data_t vm{};
    mach_msg_type_number_t count = HOST_VM_INFO64_COUNT;
    vm_size_t page = 0;
    if (host_page_size(host, &page) == KERN_SUCCESS &&
        host_statistics64(host, HOST_VM_INFO64, reinterpret_cast<host_info64_t>(&vm), &count) == KERN_SUCCESS) {
        VmPages p;
        p.free = vm.free_count;
        p.active = vm.active_count;
        p.inactive = vm.inactive_count;
        p.wired = vm.wire_count;
        p.speculative = vm.speculative_count;
        p.purgeable = vm.purgeable_count;
        p.internal = vm.internal_page_count;
        p.external = vm.external_page_count;
        p.compressor = vm.compressor_page_count;
        s.memAvailable = memAvailable(p, page, s.memTotal);
    }
    xsw_usage swap{};
    len = sizeof swap;
    if (::sysctlbyname("vm.swapusage", &swap, &len, nullptr, 0) == 0) {
        s.swapTotal = swap.xsu_total;
        s.swapFree = swap.xsu_avail;
    }
    struct timeval boot{};
    len = sizeof boot;
    if (::sysctlbyname("kern.boottime", &boot, &len, nullptr, 0) == 0 && boot.tv_sec > 0) {
        const auto nowS = static_cast<std::int64_t>(::time(nullptr));
        if (nowS > boot.tv_sec) s.uptimeSeconds = static_cast<std::uint64_t>(nowS - boot.tv_sec);
    }
    double load[3] = {0, 0, 0};
    if (::getloadavg(load, 3) == 3) {  // a real run-queue load average (unlike Windows)
        s.load1 = load[0];
        s.load5 = load[1];
        s.load15 = load[2];
    }
    s.hostname = computerName();
    return s;
}

// ---- capture ------------------------------------------------------------------------------------------------------

std::optional<CapturedWindow> MacBackend::captureWindow(const RemoteWindow& w) {
    if (!d_->perm.screenRecording || d_->capture.permissionDenied()) return std::nullopt;
    auto it = d_->wins.find(static_cast<std::uint32_t>(w.id));
    if (it == d_->wins.end() || it->second.minimised) return std::nullopt;
    return d_->capture.capture(static_cast<std::uint32_t>(w.id), Size{w.rect.w, w.rect.h}, monotonicMs());
}

std::optional<CursorImage> MacBackend::cursorImage(std::uint32_t knownSerial) {
    if (!d_->perm.screenRecording || d_->capture.permissionDenied()) return std::nullopt;
    @autoreleasepool {
        // https://developer.apple.com/documentation/appkit/nscursor/1527062-currentsystemcursor
        NSCursor* c = NSCursor.currentSystemCursor;
        NSImage* image = c.image;
        if (!image || image.size.width <= 0 || image.size.height <= 0) return std::nullopt;
        const double k = d_->mapper.scale();
        const auto w = static_cast<std::int32_t>(std::lround(image.size.width * k));
        const auto h = static_cast<std::int32_t>(std::lround(image.size.height * k));
        if (w <= 0 || h <= 0 || w > 256 || h > 256) return std::nullopt;
        NSRect proposed = NSMakeRect(0, 0, w, h);
        auto img = renderCgImage([image CGImageForProposedRect:&proposed context:nil hints:nil], w, h, true);
        if (!img) return std::nullopt;
        const NSPoint hot = c.hotSpot;  // points, from the image's top-left corner
        std::string key(reinterpret_cast<const char*>(img->bgra.data()), img->bgra.size());
        key += std::to_string(hot.x) + "," + std::to_string(hot.y);
        const std::uint32_t serial = fnv1a(key);
        if (serial == knownSerial) return std::nullopt;
        CursorImage out;
        out.serial = serial;
        out.width = static_cast<std::uint32_t>(w);
        out.height = static_cast<std::uint32_t>(h);
        out.hotX = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max(0.0, std::round(hot.x * k))), out.width - 1);
        out.hotY = std::min<std::uint32_t>(static_cast<std::uint32_t>(std::max(0.0, std::round(hot.y * k))), out.height - 1);
        out.bgra.resize(img->bgra.size());
        std::memcpy(out.bgra.data(), img->bgra.data(), img->bgra.size());  // premultiplied B,G,R,A
        return out;
    }
}

// ---- input --------------------------------------------------------------------------------------------------------

std::string MacBackend::pointer(const RemoteWindow& w, const PointerInput& in) {
    Impl& d = *d_;
    std::string err;
    Impl::WinRec* r = d.rec(w, err, false);
    if (!r) return err;
    if (!d.perm.accessibility || !AXIsProcessTrusted()) return kAccessibilityRequired;  // CGEventPost needs it
    using A = PointerInput::Action;
    const std::int32_t x = std::clamp(in.x, 0, std::max(0, w.rect.w - 1)), y = std::clamp(in.y, 0, std::max(0, w.rect.h - 1));
    const PointD g = d.mapper.toGlobal(w.rect.x + x, w.rect.y + y);
    const CGPoint pt = CGPointMake(g.x, g.y);
    if (in.action == A::ButtonDown) {
        if (!w.state.overrideRedirect && frontmostPid() != r->pid) {
            d.activate(r->pid);
            if (r->el) AXUIElementPerformAction(ax(r->el), kAXRaiseAction);
            d.pumpBriefly(30);
        }
        // Activation can move a window or expose a sheet. Verify the live target before
        // updating click counts. Never gate drag moves or releases on the new hit.
        if (!r->popup && frontmostPid() != r->pid) return "focus_failed";
        const auto hit = r->popup && !r->el ? AxHit::DirectPopup : clickHit(ax(r->el), r->pid, r->bounds, g);
        if (hit == AxHit::Unverified) return "occluded";
        const auto stack = listWindows(kCGWindowListOptionOnScreenOnly | kCGWindowListExcludeDesktopElements);
        if (!clickTargetsWindow(stack, g, w.id, r->pid, r->bounds, hit, isShellOverlay)) return "occluded";
    }
    switch (in.action) {
        case A::Move: {
            const auto spec = mouseEvent(A::Move, 0, d.buttons);
            d.clicks.moved(g);
            d.postMouse(spec->type, spec->cgButton, pt, 0);
            return {};
        }
        case A::Wheel: {
            const auto spec = mouseEvent(A::Move, 0, d.buttons);
            d.postMouse(spec->type, spec->cgButton, pt, 0);  // scroll events go to the window under the pointer
            const ScrollLines lines = scrollLines(in.wheelX, in.wheelY);
            // https://developer.apple.com/documentation/coregraphics/1541327-cgeventcreatescrollwheelevent2
            CGEventRef ev = CGEventCreateScrollWheelEvent2(d.source, kCGScrollEventUnitLine, 2, lines.wheel1, lines.wheel2, 0);
            if (ev) {
                CGEventSetLocation(ev, pt);
                CGEventSetFlags(ev, static_cast<CGEventFlags>(d.planner.heldFlags()));
                CGEventPost(kCGHIDEventTap, ev);
                CFRelease(ev);
            }
            return {};
        }
        case A::ButtonDown:
        case A::ButtonUp: {
            const auto spec = mouseEvent(in.action, in.button, d.buttons);
            if (!spec) return "bad_request";
            const bool down = in.action == A::ButtonDown;
            const auto intervalMs = static_cast<std::uint64_t>(std::max(0.1, NSEvent.doubleClickInterval) * 1000.0);
            const std::int64_t count = down ? d.clicks.down(spec->cgButton, g, monotonicMs(), intervalMs) : d.clicks.up(spec->cgButton);
            d.postMouse(spec->type, spec->cgButton, pt, count);
            if (down) d.buttons |= 1u << in.button;
            else d.buttons &= ~(1u << in.button);
            return {};
        }
    }
    return "bad_request";
}

std::string MacBackend::key(const RemoteWindow& w, const KeyInput& in) {
    Impl& d = *d_;
    std::string err;
    Impl::WinRec* r = d.rec(w, err, false);
    if (!r) return err;
    if (!d.perm.accessibility || !AXIsProcessTrusted()) return kAccessibilityRequired;
    if (!in.down) {
        for (const KeyEvent& e : d.planner.release(in).events) d.postKey(e);
        return {};
    }
    // Keys go to the active application: make sure that is the target's.
    if (frontmostPid() != r->pid) {
        if (!d.activate(r->pid)) return "focus_failed";
        if (r->el && !r->popup) setBool(ax(r->el), kAXMainAttribute, true);
    }
    auto plan = d.planner.press(in, d.layout.current());
    if (!plan.error.empty()) return plan.error;
    for (const KeyEvent& e : plan.events) d.postKey(e);
    return {};
}

void MacBackend::releaseKeys() {
    for (const KeyEvent& e : d_->planner.releaseAll()) d_->postKey(e);
}

void MacBackend::releaseButtons() {
    Impl& d = *d_;
    CGEventRef now = CGEventCreate(nullptr);
    const CGPoint at = now ? CGEventGetLocation(now) : CGPointZero;
    if (now) CFRelease(now);
    for (std::uint8_t b : {std::uint8_t{1}, std::uint8_t{2}, std::uint8_t{3}, std::uint8_t{8}, std::uint8_t{9}}) {
        if (!(d.buttons & (1u << b))) continue;
        if (const auto spec = mouseEvent(PointerInput::Action::ButtonUp, b, 0)) d.postMouse(spec->type, spec->cgButton, at, d.clicks.up(spec->cgButton));
    }
    d.buttons = 0;
}

// ---- awareness ----------------------------------------------------------------------------------------------------

void MacBackend::controllersChanged(const std::vector<std::string>& names) {
    // Discard the old source without changing the local preference.
    d_->audio.stop();
    if (d_->ui) d_->ui->setControllers(names);
    std::string joined;
    for (const auto& n : names) joined += (joined.empty() ? "" : ", ") + n;
    log::info(kLog, "controllers.changed", {{"count", names.size()}, {"names", joined}});
}

}  // namespace remotewm::host::mac

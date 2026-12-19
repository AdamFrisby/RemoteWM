#import "status_ui.h"

#import <AppKit/AppKit.h>
#import <UserNotifications/UserNotifications.h>

#include <cmath>
#include <set>

#include "mac_util.h"
#include "remotewm/base/log.h"

@interface RemoteWMAction : NSObject
@property(nonatomic, copy) void (^block)(void);
- (void)fire:(id)sender;
@end
@implementation RemoteWMAction
- (void)fire:(id)sender {
    (void)sender;
    if (self.block) self.block();
}
@end

@interface RemoteWMNotificationDelegate : NSObject <UNUserNotificationCenterDelegate>
@end
@implementation RemoteWMNotificationDelegate
// Show banners even if remotewm-host happens to be the active app (e.g. its permissions window is open).
- (void)userNotificationCenter:(UNUserNotificationCenter*)center
       willPresentNotification:(UNNotification*)notification
         withCompletionHandler:(void (^)(UNNotificationPresentationOptions))completionHandler {
    (void)center;
    (void)notification;
    completionHandler(UNNotificationPresentationOptionBanner | UNNotificationPresentationOptionList);
}
@end

namespace remotewm::host::mac {

namespace {
constexpr const char* kLog = "host.mac.ui";

NSTextField* label(NSString* text, CGFloat size, bool bold) {
    NSTextField* l = [NSTextField wrappingLabelWithString:text];
    l.font = bold ? [NSFont boldSystemFontOfSize:size] : [NSFont systemFontOfSize:size];
    l.selectable = NO;
    return l;
}

void activateApp() {
    if (@available(macOS 14.0, *)) [NSApp activate];
    else [NSApp activateIgnoringOtherApps:YES];
}
}  // namespace

struct StatusUi::Impl {
    Callbacks cb;
    NSStatusItem* item = nil;
    // Targets of buttons / menu items (NSControl.target and NSMenuItem.target are weak): window buttons live as long
    // as the window, menu targets are replaced whenever the menu is rebuilt.
    NSMutableArray* actions = [NSMutableArray array];
    NSMutableArray* menuActions = [NSMutableArray array];
    NSMutableArray* windows = [NSMutableArray array];   // text windows we keep alive
    NSPanel* indicator = nil;
    NSTextField* indicatorText = nil;
    NSWindow* permWindow = nil;
    struct PermissionRow {
        NSTextField* state = nil;
        NSButton* button = nil;
        bool requested = false;
    };
    PermissionRow screenRow, accessRow;
    NSTextField* hint = nil;
    id activationObserver = nil;
    bool setup = false;
    NSButton* restartButton = nil;
    RemoteWMNotificationDelegate* notifyDelegate = nil;
    bool notificationsUsable = false;
    std::vector<std::string> names;
    Permissions perm, permAtStart;

    RemoteWMAction* action(void (^block)(void), NSMutableArray* into = nil) {
        RemoteWMAction* a = [RemoteWMAction new];
        a.block = block;
        [(into ? into : actions) addObject:a];
        return a;
    }

    NSMenuItem* menuItem(NSString* title, void (^block)(void)) {
        NSMenuItem* mi = [[NSMenuItem alloc] initWithTitle:title action:(block ? @selector(fire:) : nil) keyEquivalent:@""];
        if (block) mi.target = action(block, menuActions);
        else mi.enabled = NO;
        return mi;
    }

    void rebuildMenu() {
        [menuActions removeAllObjects];
        NSMenu* menu = [[NSMenu alloc] initWithTitle:@"RemoteWM Host"];
        menu.autoenablesItems = NO;
        NSString* status = names.empty() ? @"RemoteWM Host: no controller connected"
                                         : [NSString stringWithFormat:@"RemoteWM Host: %lu controller(s) connected", (unsigned long)names.size()];
        [menu addItem:menuItem(status, nil)];
        for (const auto& n : names) [menu addItem:menuItem([@"   " stringByAppendingString:toNs(n)], nil)];
        [menu addItem:NSMenuItem.separatorItem];
        Impl* me = this;
        [menu addItem:menuItem(@"Show Enrolment Code…", ^{
                  me->showText(@"RemoteWM Host enrolment code", toNs(me->cb.enrolText ? me->cb.enrolText() : std::string()));
              })];
        const bool allowed = cb.audioAllowed && cb.audioAllowed();
        NSMenuItem* sound = menuItem(@"Allow Application Audio", ^{
            if (me->cb.setAudioAllowed) me->cb.setAudioAllowed(!allowed);
            me->updateItem();
        });
        sound.state = allowed ? NSControlStateValueOn : NSControlStateValueOff;
        sound.enabled = static_cast<bool>(cb.setAudioAllowed);
        [menu addItem:sound];
        [menu addItem:menuItem(@"Listen shares sound from all windows of the selected app.", nil)];
        [menu addItem:NSMenuItem.separatorItem];
        const bool missing = !ready(perm, permAtStart);
        [menu addItem:menuItem(missing ? @"Permissions… (action needed)" : @"Permissions…", ^{ me->showPermissions(); })];
        [menu addItem:menuItem(@"Open Log Folder", ^{
                  if (me->cb.logFolder)
                      [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:toNs(me->cb.logFolder()) isDirectory:YES]];
              })];
        [menu addItem:NSMenuItem.separatorItem];
        [menu addItem:menuItem(@"Quit RemoteWM Host", ^{
                  if (me->cb.quit) me->cb.quit();
              })];
        item.menu = menu;
    }

    void updateItem() {
        if (!item) return;
        const bool active = !names.empty();
        item.button.title = active ? @"RemoteWM ●" : @"RemoteWM";
        item.button.contentTintColor = active ? NSColor.systemOrangeColor : nil;
        NSString* tip = @"RemoteWM Host - no controller connected";
        if (active) {
            std::string joined;
            for (const auto& n : names) joined += (joined.empty() ? "" : ", ") + n;
            tip = [NSString stringWithFormat:@"RemoteWM Host - connected: %@", toNs(joined)];
        }
        item.button.toolTip = tip;
        rebuildMenu();
    }

    void updateIndicator() {
        if (names.empty()) {
            [indicator orderOut:nil];
            return;
        }
        std::string joined;
        for (const auto& n : names) joined += (joined.empty() ? "" : ", ") + n;
        NSString* text = [NSString stringWithFormat:@"RemoteWM: %@ %@ connected and can see and control this Mac", toNs(joined),
                                                    names.size() == 1 ? @"is" : @"are"];
        if (!indicator) {
            indicator = [[NSPanel alloc] initWithContentRect:NSMakeRect(0, 0, 200, 24)
                                                   styleMask:NSWindowStyleMaskBorderless | NSWindowStyleMaskNonactivatingPanel
                                                     backing:NSBackingStoreBuffered
                                                       defer:NO];
            indicator.releasedWhenClosed = NO;
            indicator.level = NSStatusWindowLevel;
            indicator.ignoresMouseEvents = YES;  // click-through
            indicator.opaque = NO;
            indicator.hasShadow = YES;
            indicator.backgroundColor = NSColor.clearColor;
            indicator.hidesOnDeactivate = NO;
            indicator.sharingType = NSWindowSharingNone;  // not in screenshots / captures sent to controllers
            indicator.collectionBehavior = NSWindowCollectionBehaviorCanJoinAllSpaces | NSWindowCollectionBehaviorStationary |
                                           NSWindowCollectionBehaviorIgnoresCycle | NSWindowCollectionBehaviorFullScreenAuxiliary;
            NSView* bg = [[NSView alloc] initWithFrame:NSMakeRect(0, 0, 200, 24)];
            bg.wantsLayer = YES;
            bg.layer.backgroundColor = [NSColor colorWithSRGBRed:0.85 green:0.35 blue:0.05 alpha:0.92].CGColor;
            bg.layer.cornerRadius = 6;
            indicatorText = [NSTextField labelWithString:@""];
            indicatorText.font = [NSFont boldSystemFontOfSize:12];
            indicatorText.textColor = NSColor.whiteColor;
            [bg addSubview:indicatorText];
            indicator.contentView = bg;
        }
        indicatorText.stringValue = text;
        [indicatorText sizeToFit];
        const NSSize ts = indicatorText.frame.size;
        const CGFloat w = std::ceil(ts.width) + 24, h = std::ceil(ts.height) + 8;
        [indicatorText setFrameOrigin:NSMakePoint(12, 4)];
        NSScreen* screen = NSScreen.screens.firstObject ?: NSScreen.mainScreen;
        const NSRect vf = screen.visibleFrame;  // below the menu bar
        [indicator setFrame:NSMakeRect(NSMidX(vf) - w / 2, NSMaxY(vf) - h - 4, w, h) display:YES];
        [indicator orderFrontRegardless];
    }

    void notify(const std::string& who) {
        if (!notificationsUsable) return;
        UNMutableNotificationContent* c = [UNMutableNotificationContent new];
        c.title = @"RemoteWM Host";
        c.body = [NSString stringWithFormat:@"%@ connected and can see and control this Mac.", toNs(who)];
        UNNotificationRequest* r = [UNNotificationRequest requestWithIdentifier:NSUUID.UUID.UUIDString content:c trigger:nil];
        [UNUserNotificationCenter.currentNotificationCenter addNotificationRequest:r
                                                             withCompletionHandler:^(NSError* e) {
                                                               if (e) log::warn(kLog, "notify.failed", {{"code", static_cast<long>(e.code)}});
                                                             }];
    }

    void showText(NSString* title, NSString* text) {
        NSWindow* w = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 520, 180)
                                                  styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                    backing:NSBackingStoreBuffered
                                                      defer:NO];
        w.releasedWhenClosed = NO;  // ARC owns it (kept in `windows`)
        w.title = title;
        NSTextField* body = [NSTextField wrappingLabelWithString:text];
        body.selectable = YES;
        body.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
        NSButton* copy = [NSButton buttonWithTitle:@"Copy"
                                            target:action(^{
                                              [NSPasteboard.generalPasteboard clearContents];
                                              [NSPasteboard.generalPasteboard setString:text forType:NSPasteboardTypeString];
                                            })
                                            action:@selector(fire:)];
        NSStackView* stack = [NSStackView stackViewWithViews:@[ body, copy ]];
        stack.orientation = NSUserInterfaceLayoutOrientationVertical;
        stack.alignment = NSLayoutAttributeLeading;
        stack.edgeInsets = NSEdgeInsetsMake(16, 16, 16, 16);
        w.contentView = stack;
        [w center];
        [windows addObject:w];
        while (windows.count > 4) [windows removeObjectAtIndex:0];
        activateApp();
        [w makeKeyAndOrderFront:nil];
    }

    NSStackView* permissionRow(NSString* name, NSString* why, PermissionRow& row, bool screen) {
        Impl* me = this;
        row.state = label(@"", 12, true);
        row.button = [NSButton buttonWithTitle:@"Request Access…" target:action(^{
            auto& control = screen ? me->screenRow : me->accessRow;
            if (control.requested) {
                openPrivacyPane(screen);
            } else {
                control.requested = true;
                me->refreshPermWindow();
                if (screen) requestScreenRecording();
                else requestAccessibility();
            }
            if (me->cb.refresh) me->cb.refresh();
        }) action:@selector(fire:)];
        NSStackView* buttons = [NSStackView stackViewWithViews:@[ row.state, row.button ]];
        NSStackView* group = [NSStackView stackViewWithViews:@[ label(name, 14, true), label(why, 12, false), buttons ]];
        group.orientation = NSUserInterfaceLayoutOrientationVertical;
        group.alignment = NSLayoutAttributeLeading;
        group.spacing = 5;
        return group;
    }

    void refreshRow(PermissionRow& row, bool current, bool initial) {
        const auto state = grantState(current, initial, row.requested);
        row.button.hidden = current;
        row.button.title = row.requested ? @"Open System Settings…" : @"Request Access…";
        row.state.textColor = current ? NSColor.systemGreenColor : NSColor.labelColor;
        switch (state) {
            case GrantState::Missing: row.state.stringValue = @"Access needed"; break;
            case GrantState::Pending: row.state.stringValue = @"Waiting for macOS approval"; break;
            case GrantState::Restart: row.state.stringValue = @"Granted · Restart required"; break;
            case GrantState::Granted: row.state.stringValue = @"Granted"; break;
        }
    }

    void refreshPermWindow() {
        if (!permWindow) return;
        refreshRow(screenRow, perm.screenRecording, permAtStart.screenRecording);
        refreshRow(accessRow, perm.accessibility, permAtStart.accessibility);
        const bool done = ready(perm, permAtStart);
        restartButton.hidden = done;
        if (done) {
            hint.stringValue = @"Both permissions are active. You can close this window.";
            if (setup) [permWindow orderOut:nil];
        } else if (perm.screenRecording && perm.accessibility) {
            hint.stringValue = @"Restart the Host once to use both permissions. Connected controllers will briefly disconnect.";
        } else {
            hint.stringValue = @"In Privacy & Security, enable the copy shown below. If both switches are already on, restart the Host to check again. This briefly disconnects controllers.";
        }
        setup = !done;
    }

    void showPermissions() {
        if (!permWindow) {
            permWindow = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 600, 460)
                                                     styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                                       backing:NSBackingStoreBuffered defer:NO];
            permWindow.releasedWhenClosed = NO;
            permWindow.title = @"RemoteWM Host – Permissions";
            Impl* me = this;
            NSString* accessName = @"Accessibility";
            if (@available(macOS 27.0, *)) accessName = @"Device Control and Data Access (Accessibility)";
            NSStackView* ax = permissionRow(accessName, @"Allow paired controllers to type, click and manage windows.", accessRow, false);
            NSStackView* sr = permissionRow(@"Screen & System Audio Recording", @"Share windows. App sound starts only when the controller selects Listen.", screenRow, true);
            hint = label(@"", 12, false);
            [hint.widthAnchor constraintEqualToConstant:552].active = YES;
            NSURL* url = NSBundle.mainBundle.bundleURL;
            NSTextField* path = label(url.path, 12, false);
            path.selectable = YES;
            path.toolTip = url.path;
            path.lineBreakMode = NSLineBreakByTruncatingMiddle;
            path.maximumNumberOfLines = 1;
            [path.widthAnchor constraintLessThanOrEqualToConstant:552].active = YES;
            NSButton* reveal = [NSButton buttonWithTitle:@"Reveal in Finder" target:action(^{
                [NSWorkspace.sharedWorkspace activateFileViewerSelectingURLs:@[url]];
            }) action:@selector(fire:)];
            restartButton = [NSButton buttonWithTitle:@"Restart RemoteWM Host" target:action(^{
                if (me->cb.restart) me->cb.restart();
            }) action:@selector(fire:)];
            NSButton* close = [NSButton buttonWithTitle:@"Close" target:action(^{ [me->permWindow orderOut:nil]; }) action:@selector(fire:)];
            NSStackView* buttons = [NSStackView stackViewWithViews:@[ reveal, restartButton, close ]];
            NSString* copy = selfBundle() == installedApp() ? @"Installed app" : @"Running copy · outside the install location";
            NSStackView* stack = [NSStackView stackViewWithViews:@[ax, sr, hint, label(copy, 13, true), path, buttons]];
            stack.orientation = NSUserInterfaceLayoutOrientationVertical;
            stack.alignment = NSLayoutAttributeLeading;
            stack.spacing = 16;
            stack.edgeInsets = NSEdgeInsetsMake(24, 24, 24, 24);
            permWindow.contentView = stack;
            [permWindow center];
        }
        setup = !ready(perm, permAtStart);
        refreshPermWindow();
        if (cb.refresh) cb.refresh();
        activateApp();
        [permWindow makeKeyAndOrderFront:nil];
    }

};

StatusUi::StatusUi(Callbacks cb) : impl_(std::make_unique<Impl>()) { impl_->cb = std::move(cb); }

StatusUi::~StatusUi() {
    if (impl_->activationObserver) [NSNotificationCenter.defaultCenter removeObserver:impl_->activationObserver];
    [impl_->permWindow orderOut:nil];
    if (impl_->item) [NSStatusBar.systemStatusBar removeStatusItem:impl_->item];
    [impl_->indicator orderOut:nil];
}

void StatusUi::create(Permissions startup) {
    Impl& d = *impl_;
    d.perm = d.permAtStart = startup;
    Impl* me = &d;
    d.activationObserver = [NSNotificationCenter.defaultCenter addObserverForName:NSApplicationDidBecomeActiveNotification
        object:NSApp queue:nil usingBlock:^(NSNotification*) {
            if (me->cb.refresh) me->cb.refresh();
        }];
    d.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    d.updateItem();
    // UNUserNotificationCenter raises an exception in a process without a bundle identifier (a bare executable).
    if (NSBundle.mainBundle.bundleIdentifier != nil) {
        d.notifyDelegate = [RemoteWMNotificationDelegate new];
        UNUserNotificationCenter* center = UNUserNotificationCenter.currentNotificationCenter;
        center.delegate = d.notifyDelegate;
        [center requestAuthorizationWithOptions:(UNAuthorizationOptionAlert | UNAuthorizationOptionSound)
                              completionHandler:^(BOOL granted, NSError* e) {
                                log::info(kLog, "notify.authorisation", {{"granted", static_cast<bool>(granted)},
                                                                         {"code", e ? static_cast<long>(e.code) : 0L}});
                              }];
        d.notificationsUsable = true;
    } else {
        log::warn(kLog, "notify.unavailable", {{"reason", "not running from an app bundle"}});
    }
}

void StatusUi::setControllers(const std::vector<std::string>& names) {
    Impl& d = *impl_;
    std::set<std::string> before(d.names.begin(), d.names.end());
    d.names = names;
    d.updateItem();
    d.updateIndicator();
    for (const auto& n : names)
        if (!before.contains(n)) d.notify(n);
}

void StatusUi::showPermissions() { impl_->showPermissions(); }

void StatusUi::permissionsChanged(const Permissions& now, const Permissions& atStart) {
    Impl& d = *impl_;
    d.permAtStart = atStart;
    const bool changed = !(now == d.perm);
    if (d.perm.screenRecording && !now.screenRecording) d.screenRow.requested = false;
    if (d.perm.accessibility && !now.accessibility) d.accessRow.requested = false;
    d.perm = now;
    if (d.permWindow) d.refreshPermWindow();
    if (changed) d.updateItem();
}

}  // namespace remotewm::host::mac

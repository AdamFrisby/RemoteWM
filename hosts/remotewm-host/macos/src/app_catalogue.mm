#import "app_catalogue.h"

#import <AppKit/AppKit.h>

#include <sys/stat.h>

#include "mac_util.h"
#include "remotewm/base/log.h"
#include "remotewm/host/image.h"

namespace remotewm::host::mac {

namespace {

constexpr const char* kLog = "host.mac.apps";

struct Root {
    NSString* path;
    AppScope scope;
};

std::vector<Root> roots() {
    return {{@"/Applications", AppScope::Local},
            {@"/System/Applications", AppScope::System},
            {[NSHomeDirectory() stringByAppendingPathComponent:@"Applications"], AppScope::User}};
}

NSString* stringValue(NSDictionary* d, NSString* key) {
    id v = d[key];
    return [v isKindOfClass:NSString.class] ? (NSString*)v : nil;
}

bool boolValue(NSDictionary* d, NSString* key) {
    id v = d[key];
    if ([v isKindOfClass:NSNumber.class]) return [(NSNumber*)v boolValue];
    if ([v isKindOfClass:NSString.class]) return [(NSString*)v boolValue];
    return false;
}

// Info.plist of a bundle, read fresh from disk (NSBundle caches instances for the life of the process).
NSDictionary* readInfoPlist(NSURL* app) {
    NSURL* plist = [app URLByAppendingPathComponent:@"Contents/Info.plist"];
    NSData* data = [NSData dataWithContentsOfURL:plist options:0 error:nil];
    if (!data) return nil;
    id obj = [NSPropertyListSerialization propertyListWithData:data options:NSPropertyListImmutable format:nil error:nil];
    return [obj isKindOfClass:NSDictionary.class] ? (NSDictionary*)obj : nil;
}

void addBundle(std::vector<BundleInfo>& out, NSURL* url, AppScope scope, bool utilities) {
    NSBundle* b = [NSBundle bundleWithURL:url];
    NSDictionary* info = b.infoDictionary ?: readInfoPlist(url);
    if (!info) return;
    NSDictionary* loc = b.localizedInfoDictionary;
    BundleInfo bi;
    bi.path = toStd(url.path);
    bi.scope = scope;
    bi.bundleId = toStd(stringValue(info, @"CFBundleIdentifier"));
    bi.displayName = toStd(stringValue(loc, @"CFBundleDisplayName") ?: stringValue(info, @"CFBundleDisplayName"));
    if (bi.displayName.empty()) {
        // Finder's name (localised, without ".app") when the bundle has no display name.
        NSString* shown = [NSFileManager.defaultManager displayNameAtPath:url.path];
        if ([shown.pathExtension.lowercaseString isEqualToString:@"app"]) shown = shown.stringByDeletingPathExtension;
        bi.displayName = toStd(shown);
    }
    bi.name = toStd(stringValue(loc, @"CFBundleName") ?: stringValue(info, @"CFBundleName"));
    bi.category = toStd(stringValue(info, @"LSApplicationCategoryType"));
    bi.backgroundOnly = boolValue(info, @"LSBackgroundOnly");
    bi.inUtilitiesFolder = utilities;
    out.push_back(std::move(bi));
}

}  // namespace

MacAppCatalogue::~MacAppCatalogue() {
    if (worker_.joinable()) worker_.join();
}

std::string MacAppCatalogue::signature() {
    std::string sig;
    for (const Root& r : roots()) {
        for (NSString* dir : @[ r.path, [r.path stringByAppendingPathComponent:@"Utilities"] ]) {
            struct stat st{};
            if (::stat(dir.fileSystemRepresentation, &st) == 0)
                sig += toStd(dir) + ":" + std::to_string(st.st_mtimespec.tv_sec) + "." + std::to_string(st.st_mtimespec.tv_nsec) + ";";
        }
    }
    return sig;
}

std::vector<CatalogueItem> MacAppCatalogue::scan() {
    @autoreleasepool {
        std::vector<BundleInfo> bundles;
        NSFileManager* fm = NSFileManager.defaultManager;
        for (const Root& r : roots()) {
            NSArray<NSURL*>* top = [fm contentsOfDirectoryAtURL:[NSURL fileURLWithPath:r.path isDirectory:YES]
                                     includingPropertiesForKeys:@[ NSURLIsDirectoryKey ]
                                                        options:NSDirectoryEnumerationSkipsHiddenFiles
                                                          error:nil];
            for (NSURL* u in top) {
                if ([u.pathExtension.lowercaseString isEqualToString:@"app"]) {
                    addBundle(bundles, u, r.scope, false);
                    continue;
                }
                NSNumber* isDir = nil;
                [u getResourceValue:&isDir forKey:NSURLIsDirectoryKey error:nil];
                if (!isDir.boolValue) continue;
                // One level of sub-folders (Utilities, vendor folders such as "Microsoft Office").
                NSArray<NSURL*>* sub = [fm contentsOfDirectoryAtURL:u includingPropertiesForKeys:nil
                                                            options:NSDirectoryEnumerationSkipsHiddenFiles error:nil];
                const bool utilities = [u.lastPathComponent isEqualToString:@"Utilities"];
                for (NSURL* s in sub)
                    if ([s.pathExtension.lowercaseString isEqualToString:@"app"]) addBundle(bundles, s, r.scope, utilities);
                if (bundles.size() > 4096) break;
            }
        }
        std::vector<CatalogueItem> items = buildCatalogue(std::move(bundles), bundleId());
        const seamless::Limits lim;
        for (CatalogueItem& it : items) {
            @autoreleasepool {
                // -[NSWorkspace iconForFile:] is safe off the main thread; the image is rendered into our own bitmap.
                NSImage* icon = [NSWorkspace.sharedWorkspace iconForFile:toNs(it.bundle.path)];
                for (std::int32_t extent : {64, 48, 32}) {
                    auto img = renderNsImage(icon, extent);
                    if (!img) break;
                    auto png = encodePng(*img, true);
                    if (png.empty() || png.size() > lim.maxPngIconBytes) continue;
                    it.entry.iconFormat = seamless::IconFormat::Png;
                    it.entry.iconWidth = img->width;
                    it.entry.iconHeight = img->height;
                    it.entry.icon = std::move(png);
                    break;
                }
            }
        }
        return items;
    }
}

void MacAppCatalogue::refresh() {
    const std::uint64_t now = monotonicMs();
    if (busy_.load() || (lastCheck_ != 0 && now < lastCheck_ + 10000)) return;
    lastCheck_ = now;
    std::string sig = signature();
    if (sig == signature_) return;
    signature_ = std::move(sig);
    if (worker_.joinable()) worker_.join();
    busy_ = true;
    worker_ = std::thread([this] {
        auto items = scan();
        auto index = indexCatalogue(items);
        log::info(kLog, "apps.scanned", {{"count", items.size()}});
        {
            std::lock_guard lock(mutex_);
            items_ = std::move(items);
            index_ = std::move(index);
            scanned_ = true;
        }
        scannedCv_.notify_all();
        busy_ = false;
    });
}

std::vector<seamless::AppEntry> MacAppCatalogue::entries(int waitMs) {
    refresh();
    std::unique_lock lock(mutex_);
    if (!scanned_ && waitMs > 0) scannedCv_.wait_for(lock, std::chrono::milliseconds(waitMs), [&] { return scanned_; });
    std::vector<seamless::AppEntry> out;
    out.reserve(items_.size());
    for (const auto& it : items_) out.push_back(it.entry);
    return out;
}

std::string MacAppCatalogue::idForBundleId(const std::string& bundleId) const {
    if (bundleId.empty()) return {};
    std::lock_guard lock(mutex_);
    auto it = index_.byBundleId.find(bundleId);
    return it == index_.byBundleId.end() ? std::string() : it->second;
}

std::string MacAppCatalogue::launch(std::string_view appId) {
    std::string path, expectId;
    {
        std::lock_guard lock(mutex_);
        auto it = index_.byId.find(std::string(appId));
        if (it == index_.byId.end()) return "unknown_app";
        path = items_[it->second].bundle.path;
        expectId = items_[it->second].bundle.bundleId;
    }
    NSURL* url = [NSURL fileURLWithPath:toNs(path) isDirectory:YES];
    // The bundle may have been replaced since the scan: launch only what we listed.
    NSDictionary* info = readInfoPlist(url);
    if (!info || toStd(stringValue(info, @"CFBundleIdentifier")) != expectId) return "unknown_app";
    NSWorkspaceOpenConfiguration* cfg = [NSWorkspaceOpenConfiguration configuration];
    cfg.activates = YES;
    cfg.addsToRecentItems = NO;
    const std::string logId(appId);
    // https://developer.apple.com/documentation/appkit/nsworkspace/3172700-openapplicationaturl
    [NSWorkspace.sharedWorkspace openApplicationAtURL:url
                                        configuration:cfg
                                    completionHandler:^(NSRunningApplication* app, NSError* error) {
                                      if (error || !app)
                                          log::warn(kLog, "launch.failed", {{"app", logId}, {"code", static_cast<long>(error.code)}});
                                      else
                                          log::info(kLog, "launch.started", {{"app", logId}, {"pid", static_cast<long>(app.processIdentifier)}});
                                    }];
    return {};
}

}  // namespace remotewm::host::mac

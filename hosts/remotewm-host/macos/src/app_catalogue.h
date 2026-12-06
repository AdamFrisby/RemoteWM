// macOS app catalogue of remotewm-host (protocol v3 list_apps / launch): application bundles in /Applications,
// /System/Applications and ~/Applications (one level of sub-folders each, e.g. Utilities), read through NSBundle,
// modelled by portable/catalogue_model.h, with 64 px PNG icons from NSWorkspace.
//
// Scans run on a background thread (icons take a while for ~100 apps); a rescan starts when one of the folders'
// modification time changed (checked at most every 10 s). launch() is the only code path in remotewm-host that starts a
// program: id -> the bundle this process enumerated -> re-check its CFBundleIdentifier on disk -> NSWorkspace
// openApplicationAtURL:configuration:completionHandler: (macOS 10.15+). No path, argument or URL comes from the wire.
#pragma once
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "catalogue_model.h"

namespace remotewm::host::mac {

class MacAppCatalogue {
public:
    ~MacAppCatalogue();
    void refresh();  // never blocks
    std::vector<seamless::AppEntry> entries(int waitMs = 0);
    std::string idForBundleId(const std::string& bundleId) const;
    std::string launch(std::string_view appId);  // "" / "unknown_app" / "exec_failed"

private:
    static std::vector<CatalogueItem> scan();
    static std::string signature();
    mutable std::mutex mutex_;
    std::condition_variable scannedCv_;
    std::vector<CatalogueItem> items_;  // guarded by mutex_
    CatalogueIndex index_;              // guarded by mutex_
    bool scanned_ = false;              // guarded by mutex_
    std::string signature_;
    std::uint64_t lastCheck_ = 0;
    std::thread worker_;
    std::atomic<bool> busy_{false};
};

}  // namespace remotewm::host::mac

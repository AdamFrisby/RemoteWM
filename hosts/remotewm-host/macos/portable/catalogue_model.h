// Portable (Linux-testable) app catalogue model of the macOS remotewm-host backend.
//
// app_catalogue.mm enumerates application bundles itself (no wire input reaches the file system):
//   /Applications (+ one level of sub-folders such as /Applications/Utilities), /System/Applications (+ Utilities),
//   ~/Applications (+ one level). For each *.app it reads Info.plist through NSBundle and hands a BundleInfo here.
//
// ids: the protocol requires desktop-entry-like ids (seamless::validDesktopId). An id is
// "<sanitised name>-<8 hex of FNV-1a(bundle id)>.desktop": stable across rescans and app updates, opaque to
// controllers. launch(id) maps it back to the bundle this process enumerated and opens THAT bundle URL with
// NSWorkspace (after re-checking that its bundle id is unchanged), never a path or argument from the wire.
#pragma once
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "remotewm/seamless/protocol.h"

namespace remotewm::host::mac {

enum class AppScope : std::uint8_t { Local, User, System };  // /Applications, ~/Applications, /System/Applications

struct BundleInfo {
    std::string path;            // file system path of the .app (never sent to controllers)
    AppScope scope = AppScope::Local;
    std::string bundleId;        // CFBundleIdentifier
    std::string displayName;     // CFBundleDisplayName (localised when NSBundle provides it)
    std::string name;            // CFBundleName
    std::string category;        // LSApplicationCategoryType, e.g. "public.app-category.developer-tools"
    std::string getInfo;         // NSHumanReadableCopyright (shown as the entry's comment when short)
    bool backgroundOnly = false; // LSBackgroundOnly: not an app a user launches
    bool inUtilitiesFolder = false;
};

// The entry name: display name, else bundle name, else the file name without ".app".
std::string appName(const BundleInfo& b);
// Freedesktop categories for an LSApplicationCategoryType ("public.app-category.games" -> {"Game"}).
std::vector<std::string> categoriesFor(std::string_view lsCategory, bool inUtilitiesFolder);
// "<sanitised name>-<hash>.desktop" (always valid per seamless::validDesktopId).
std::string catalogueId(const BundleInfo& b);

struct CatalogueItem {
    seamless::AppEntry entry;  // icon filled in later by the macOS side
    BundleInfo bundle;
};

// Filters (background-only, no bundle id, remotewm-host itself), de-duplicates by bundle id (Local, then User, then
// System), sorts by name (case-insensitive) and caps at Limits::maxApps.
std::vector<CatalogueItem> buildCatalogue(std::vector<BundleInfo> bundles, std::string_view ownBundleId);

// Lookup tables over a built catalogue.
struct CatalogueIndex {
    std::map<std::string, std::size_t> byId;        // catalogue id -> item index
    std::map<std::string, std::string> byBundleId;  // bundle id -> catalogue id
};
CatalogueIndex indexCatalogue(const std::vector<CatalogueItem>& items);

}  // namespace remotewm::host::mac

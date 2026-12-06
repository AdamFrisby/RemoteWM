#include "catalogue_model.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <set>

#include "window_model.h"

namespace remotewm::host::mac {

namespace {

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string fileStem(const std::string& path) {
    std::string base = path;
    while (!base.empty() && base.back() == '/') base.pop_back();
    if (const auto slash = base.rfind('/'); slash != std::string::npos) base = base.substr(slash + 1);
    if (base.size() > 4 && lower(base.substr(base.size() - 4)) == ".app") base.resize(base.size() - 4);
    return base;
}

// Text the protocol carries: no control characters, bounded.
std::string clean(std::string s, std::size_t max) {
    std::string out;
    for (const char ch : s) {
        const auto c = static_cast<unsigned char>(ch);
        if (c < 0x20 || c == 0x7f) continue;
        out.push_back(ch);
    }
    if (out.size() > max) {
        out.resize(max);
        while (!out.empty() && (static_cast<unsigned char>(out.back()) & 0xC0) == 0x80) out.pop_back();  // no torn UTF-8
        if (!out.empty() && static_cast<unsigned char>(out.back()) >= 0xC0) out.pop_back();
    }
    return out;
}

}  // namespace

std::string appName(const BundleInfo& b) {
    std::string n = !b.displayName.empty() ? b.displayName : !b.name.empty() ? b.name : fileStem(b.path);
    n = clean(n, 128);
    return n.empty() ? std::string("App") : n;
}

std::vector<std::string> categoriesFor(std::string_view ls, bool utilities) {
    static const std::map<std::string_view, std::vector<std::string>> kMap = {
        {"business", {"Office"}},
        {"developer-tools", {"Development"}},
        {"education", {"Education"}},
        {"entertainment", {"AudioVideo"}},
        {"finance", {"Office", "Finance"}},
        {"games", {"Game"}},
        {"action-games", {"Game", "ActionGame"}},
        {"adventure-games", {"Game", "AdventureGame"}},
        {"arcade-games", {"Game", "ArcadeGame"}},
        {"board-games", {"Game", "BoardGame"}},
        {"card-games", {"Game", "CardGame"}},
        {"casino-games", {"Game"}},
        {"dice-games", {"Game"}},
        {"educational-games", {"Game", "Education"}},
        {"family-games", {"Game", "KidsGame"}},
        {"kids-games", {"Game", "KidsGame"}},
        {"music-games", {"Game"}},
        {"puzzle-games", {"Game", "LogicGame"}},
        {"racing-games", {"Game"}},
        {"role-playing-games", {"Game", "RolePlaying"}},
        {"simulation-games", {"Game", "Simulation"}},
        {"sports-games", {"Game", "SportsGame"}},
        {"strategy-games", {"Game", "StrategyGame"}},
        {"trivia-games", {"Game"}},
        {"word-games", {"Game"}},
        {"graphics-design", {"Graphics"}},
        {"healthcare-fitness", {"Utility"}},
        {"lifestyle", {"Utility"}},
        {"medical", {"Science", "MedicalSoftware"}},
        {"music", {"AudioVideo", "Audio", "Music"}},
        {"news", {"Network", "News"}},
        {"photography", {"Graphics", "Photography"}},
        {"productivity", {"Office"}},
        {"reference", {"Education"}},
        {"social-networking", {"Network", "Chat"}},
        {"sports", {"Utility"}},
        {"travel", {"Utility"}},
        {"utilities", {"Utility"}},
        {"video", {"AudioVideo", "Video"}},
        {"weather", {"Utility"}},
    };
    constexpr std::string_view kPrefix = "public.app-category.";
    if (ls.starts_with(kPrefix)) {
        if (auto it = kMap.find(ls.substr(kPrefix.size())); it != kMap.end()) return it->second;
    }
    if (utilities) return {"Utility"};
    return {};
}

std::string catalogueId(const BundleInfo& b) {
    std::string stem;
    for (const char ch : appName(b)) {
        const auto c = static_cast<unsigned char>(ch);
        const bool ok = std::isalnum(c) || c == '.' || c == '_' || c == '-';
        if (ok && c < 0x80) stem.push_back(ch);
        else if (!stem.empty() && stem.back() != '-') stem.push_back('-');
        if (stem.size() >= 48) break;
    }
    while (!stem.empty() && (stem.back() == '-' || stem.back() == '.')) stem.pop_back();
    while (!stem.empty() && (stem.front() == '-' || stem.front() == '.')) stem.erase(stem.begin());
    if (stem.empty()) stem = "app";
    char hex[16];
    std::snprintf(hex, sizeof hex, "%08x", fnv1a(b.bundleId.empty() ? b.path : b.bundleId));
    return stem + "-" + hex + ".desktop";
}

std::vector<CatalogueItem> buildCatalogue(std::vector<BundleInfo> bundles, std::string_view ownBundleId) {
    std::stable_sort(bundles.begin(), bundles.end(), [](const BundleInfo& a, const BundleInfo& b) { return a.scope < b.scope; });
    std::set<std::string> seenBundles, seenIds;
    std::vector<CatalogueItem> out;
    const seamless::Limits lim;
    for (BundleInfo& b : bundles) {
        if (b.backgroundOnly || b.bundleId.empty() || b.bundleId == ownBundleId) continue;
        if (!seenBundles.insert(b.bundleId).second) continue;
        CatalogueItem item;
        item.entry.id = catalogueId(b);
        if (!seamless::validDesktopId(item.entry.id) || !seenIds.insert(item.entry.id).second) continue;  // hash collision: first wins
        item.entry.name = appName(b);
        item.entry.categories = categoriesFor(b.category, b.inUtilitiesFolder);
        if (!b.getInfo.empty() && b.getInfo.size() <= 160) item.entry.comment = clean(b.getInfo, 160);
        item.bundle = std::move(b);
        out.push_back(std::move(item));
    }
    std::stable_sort(out.begin(), out.end(), [](const CatalogueItem& a, const CatalogueItem& b) { return lower(a.entry.name) < lower(b.entry.name); });
    if (out.size() > lim.maxApps) out.resize(lim.maxApps);
    return out;
}

CatalogueIndex indexCatalogue(const std::vector<CatalogueItem>& items) {
    CatalogueIndex idx;
    for (std::size_t i = 0; i < items.size(); ++i) {
        idx.byId.emplace(items[i].entry.id, i);
        idx.byBundleId.emplace(items[i].bundle.bundleId, items[i].entry.id);
    }
    return idx;
}

}  // namespace remotewm::host::mac

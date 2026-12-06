#include <unordered_map>

#include "remotewm/storage/store.h"
#include "table.h"

namespace remotewm::storage {

using json = detail::Json;

namespace {
constexpr int kExportFormatVersion = 1;
constexpr int kWorkspaceFormatVersion = 1;

Result<json> parseDocument(std::string_view text, const char* format, int maxVersion) {
    json doc = json::parse(text);
    if (doc.is_discarded() || !doc.is_object())
        return fail(ErrorCode::InvalidArgument, "import: not a JSON object");
    const json* f = doc.find("format");
    if (!f || !f->is_string() || f->asString() != format)
        return fail(ErrorCode::InvalidArgument, std::string("import: not an ") + format + " document");
    const json* v = doc.find("format_version");
    if (!v || !v->is_number_integer())
        return fail(ErrorCode::InvalidArgument, "import: missing format_version");
    if (v->asInt() > maxVersion || v->asInt() < 1)
        return fail(ErrorCode::Unsupported, "import: unsupported format_version");
    const json* sv = doc.find("schema_version");
    if (sv && sv->is_number_integer() && sv->asInt() > latestSchemaVersion())
        return fail(ErrorCode::Unsupported, "import: document was written by a newer schema");
    return doc;
}

std::string dump(const json& j, int indent) {
    return j.dump(indent);
}
}  // namespace

Result<std::string> Store::exportJson(const ExportOptions& options) {
    auto tx = Transaction::begin(*db_);  // one consistent snapshot
    if (!tx)
        return std::unexpected(tx.error());
    auto version = currentSchemaVersion(*db_);
    if (!version)
        return std::unexpected(version.error());
    json doc = json::object();
    doc["format"] = "remotewm-export";
    doc["format_version"] = kExportFormatVersion;
    doc["schema_version"] = *version;
    doc["exported_at"] = json(nowMs());
    doc["contains_secrets"] = false;
    json tables = json::object();
    for (const auto& t : detail::allTables()) {
        if (t.audit && !options.includeAudit)
            continue;
        auto rows = t.dump(*db_);
        if (!rows)
            return std::unexpected(rows.error());
        tables[t.name] = std::move(*rows);
    }
    doc["tables"] = std::move(tables);
    if (auto s = tx->commit(); !s)
        return std::unexpected(s.error());
    return dump(doc, options.indent);
}

Result<ImportReport> Store::importJson(std::string_view text, ImportMode mode) {
    auto doc = parseDocument(text, "remotewm-export", kExportFormatVersion);
    if (!doc)
        return std::unexpected(doc.error());
    const json* tables = doc->find("tables");
    if (!tables || !tables->is_object())
        return fail(ErrorCode::InvalidArgument, "import: missing tables");

    ImportReport report;
    auto tx = Transaction::begin(*db_);
    if (!tx)
        return std::unexpected(tx.error());
    // Foreign keys are checked at COMMIT, so row order inside the document does not matter.
    if (auto s = db_->exec("PRAGMA defer_foreign_keys=ON"); !s)
        return std::unexpected(s.error());
    const auto& all = detail::allTables();
    if (mode == ImportMode::Replace) {
        for (auto it = all.rbegin(); it != all.rend(); ++it) {
            if (it->audit && !tables->contains(it->name))
                continue;  // keep the local audit trail
            if (auto s = db_->exec("DELETE FROM " + it->name); !s)
                return std::unexpected(s.error());
        }
    }
    for (const auto& t : all) {
        const json* rows = tables->find(t.name);
        if (!rows)
            continue;
        auto n = t.load(*db_, *rows);
        if (!n)
            return std::unexpected(n.error());
        report.rows += *n;
    }
    if (auto s = tx->commit(); !s)
        return std::unexpected(
            Error{s.error().code, "import rejected (dangling reference or constraint): " + s.error().message});
    return report;
}

Result<std::string> Store::exportWorkspaceJson(const WorkspaceId& id, int indent) {
    auto bundle = workspaces.loadBundle(id);
    if (!bundle)
        return std::unexpected(bundle.error());
    auto version = currentSchemaVersion(*db_);
    if (!version)
        return std::unexpected(version.error());
    json doc = json::object();
    doc["format"] = "remotewm-workspace";
    doc["format_version"] = kWorkspaceFormatVersion;
    doc["schema_version"] = *version;
    doc["exported_at"] = json(nowMs());
    doc["workspace"] = detail::rowToJson(bundle->workspace);
    json zonesJson = json::array(), tilesJson = json::array();
    for (const auto& z : bundle->zones)
        zonesJson.push_back(detail::rowToJson(z));
    for (const auto& t : bundle->tiles)
        tilesJson.push_back(detail::rowToJson(t));
    doc["zones"] = std::move(zonesJson);
    doc["tiles"] = std::move(tilesJson);
    return dump(doc, indent);
}

Result<ImportReport> Store::importWorkspaceJson(std::string_view text, bool newIds) {
    auto doc = parseDocument(text, "remotewm-workspace", kWorkspaceFormatVersion);
    if (!doc)
        return std::unexpected(doc.error());
    if (!doc->contains("workspace"))
        return fail(ErrorCode::InvalidArgument, "import: missing workspace");
    WorkspaceBundle b;
    auto ws = detail::jsonToRow<WorkspaceRecord>(*doc->find("workspace"));
    if (!ws)
        return std::unexpected(ws.error());
    b.workspace = std::move(*ws);
    for (const char* key : {"zones", "tiles"}) {
        const json* it = doc->find(key);
        if (!it)
            continue;
        if (!it->is_array())
            return fail(ErrorCode::InvalidArgument, std::string("import: ") + key + " must be an array");
        for (const auto& j : it->items()) {
            if (std::string_view(key) == "zones") {
                auto z = detail::jsonToRow<ZoneRecord>(j);
                if (!z)
                    return std::unexpected(z.error());
                b.zones.push_back(std::move(*z));
            } else {
                auto t = detail::jsonToRow<TileRecord>(j);
                if (!t)
                    return std::unexpected(t.error());
                b.tiles.push_back(std::move(*t));
            }
        }
    }
    if (b.workspace.id.isNil())
        newIds = true;
    if (newIds) {
        b.workspace.id = WorkspaceId::generate();
        std::unordered_map<ZoneId, ZoneId> zoneMap;
        for (auto& z : b.zones) {
            ZoneId fresh = ZoneId::generate();
            zoneMap.emplace(z.id, fresh);
            z.id = fresh;
        }
        for (auto& t : b.tiles) {
            t.id = TileId::generate();
            if (t.zoneId) {
                auto it = zoneMap.find(*t.zoneId);
                if (it != zoneMap.end())
                    t.zoneId = it->second;
                else
                    t.zoneId.reset();
            }
        }
    }
    for (auto& z : b.zones)
        z.workspaceId = b.workspace.id;
    for (auto& t : b.tiles)
        t.workspaceId = b.workspace.id;

    // References to objects that do not exist on this controller are dropped, not invented.
    ImportReport report;
    auto exists = [&](const char* sql, const Uuid& id) -> Result<bool> {
        auto v = db_->scalar(sql, {Value{id}});
        if (!v)
            return std::unexpected(v.error());
        return !std::holds_alternative<std::monostate>(*v);
    };
    auto tx = Transaction::begin(*db_);
    if (!tx)
        return std::unexpected(tx.error());
    auto resolve = [&](auto& ref, const char* sql) -> Status {
        if (!ref)
            return {};
        auto ok = exists(sql, ref->value);
        if (!ok)
            return std::unexpected(ok.error());
        if (!*ok) {
            ref.reset();
            ++report.unresolvedReferences;
        }
        return {};
    };
    if (auto s = resolve(b.workspace.topologyId, "SELECT 1 FROM topology_profiles WHERE topology_id=?"); !s)
        return std::unexpected(s.error());
    for (auto& z : b.zones)
        if (auto s = resolve(z.topologyId, "SELECT 1 FROM topology_profiles WHERE topology_id=?"); !s)
            return std::unexpected(s.error());
    for (auto& t : b.tiles) {
        if (auto s = resolve(t.endpointId, "SELECT 1 FROM endpoints WHERE endpoint_id=?"); !s)
            return std::unexpected(s.error());
        if (auto s = resolve(t.profileId, "SELECT 1 FROM connection_profiles WHERE profile_id=?"); !s)
            return std::unexpected(s.error());
        if (auto s = resolve(t.projectionId, "SELECT 1 FROM desktop_projections WHERE projection_id=?"); !s)
            return std::unexpected(s.error());
    }
    if (auto s = workspaces.saveBundle(b); !s)
        return std::unexpected(s.error());
    if (auto s = tx->commit(); !s)
        return std::unexpected(s.error());
    report.rows = static_cast<std::int64_t>(1 + b.zones.size() + b.tiles.size());
    return report;
}

}  // namespace remotewm::storage

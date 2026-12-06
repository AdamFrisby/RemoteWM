#include <gtest/gtest.h>

#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>

#include "remotewm/storage/store.h"
#include "remotewm/storage/testing.h"

using namespace remotewm;
using namespace remotewm::storage;
namespace fs = std::filesystem;

#define ASSERT_OK(expr)                                                    \
    do {                                                                   \
        auto&& remotewm_r = (expr);                                        \
        ASSERT_TRUE(remotewm_r.has_value()) << remotewm_r.error().message; \
    } while (0)

namespace {

class StorageTest : public ::testing::Test {
protected:
    void SetUp() override {
        dir_ = fs::temp_directory_path() / ("remotewm_storage_" + Uuid::generate().toString());
        fs::create_directories(dir_);
        path_ = dir_ / "state.db";
    }
    void TearDown() override { fs::remove_all(dir_); }
    std::unique_ptr<Store> open(StoreOptions o = {}) {
        auto s = Store::open(path_, o);
        EXPECT_TRUE(s.has_value()) << (s ? "" : s.error().message);
        return s ? std::move(*s) : nullptr;
    }
    fs::path dir_, path_;
};

EndpointRecord makeEndpoint(const std::string& name, std::optional<int> slot = {}) {
    EndpointRecord e;
    e.id = EndpointId::generate();
    e.displayName = name;
    e.presentationAlias = "alias-" + name;
    e.osFamily = 2;
    e.trustZone = "dev";
    e.directSlot = slot;
    e.tagsJson = R"(["gpu","lab"])";
    e.hostColor = "#3366CC";
    e.seamlessMode = 1;
    e.seamlessPrefsJson = R"({"decorations":"host"})";
    e.createdAt = e.updatedAt = nowMs();
    return e;
}
ConnectionProfileRecord makeProfile(const EndpointId& ep, const std::string& name) {
    ConnectionProfileRecord p;
    p.id = ConnectionProfileId::generate();
    p.endpointId = ep;
    p.name = name;
    p.protocol = 1;
    p.sessionMode = 1;
    p.port = 3389;
    p.settingsJson = R"({"version":1})";
    return p;
}
WorkspaceBundle makeBundle(const std::string& name, const std::vector<EndpointId>& eps, int zones = 2, int tiles = 3) {
    WorkspaceBundle b;
    b.workspace.id = WorkspaceId::generate();
    b.workspace.name = name;
    b.workspace.policyJson = R"({"audio":"focused"})";
    b.workspace.createdAt = b.workspace.updatedAt = nowMs();
    for (int i = 0; i < zones; ++i) {
        ZoneRecord z;
        z.id = ZoneId::generate();
        z.workspaceId = b.workspace.id;
        z.name = "Zone " + std::to_string(i);
        z.displayRef = "centre";
        z.x = 0.25 * i;
        z.width = 0.25;
        z.ordinal = i;
        b.zones.push_back(z);
    }
    for (int i = 0; i < tiles; ++i) {
        TileRecord t;
        t.id = TileId::generate();
        t.workspaceId = b.workspace.id;
        t.zoneId = b.zones.empty() ? std::optional<ZoneId>{} : b.zones[static_cast<size_t>(i) % b.zones.size()].id;
        if (!eps.empty())
            t.endpointId = eps[static_cast<size_t>(i) % eps.size()];
        t.zOrder = i;
        t.width = 0.5;
        b.tiles.push_back(t);
    }
    // loadBundle returns tiles ordered by (z_order, id) and zones by ordinal: already in that order.
    return b;
}

bool tableExists(Database& db, const std::string& name) {
    auto v = db.scalar("SELECT count(*) FROM sqlite_master WHERE type='table' AND name=?", {Value{name}});
    return v && std::get<std::int64_t>(*v) == 1;
}

Status failingMigration(Database& db) {
    if (auto s = db.exec("CREATE TABLE half_done (x INTEGER); DELETE FROM endpoints;"); !s)
        return s;
    return db.exec("THIS IS NOT SQL");
}

}  // namespace

TEST_F(StorageTest, MigratesFromEmpty) {
    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_EQ(store->migrationReport().fromVersion, 0);
    EXPECT_EQ(store->migrationReport().toVersion, latestSchemaVersion());
    EXPECT_FALSE(store->migrationReport().backupPath.has_value());
    EXPECT_EQ(*store->schemaVersion(), latestSchemaVersion());
    for (const char* t :
         {"endpoints", "endpoint_addresses", "connection_profiles", "credential_metadata", "topology_profiles",
          "workspaces", "zones", "tiles", "wake_profiles", "peer_identities", "desktop_projections", "audit_events",
          "settings", "relays", "companions", "virtual_desktop_descriptors", "schema_version"})
        EXPECT_TRUE(tableExists(store->db(), t)) << t;
    EXPECT_EQ(std::get<std::string>(*store->db().scalar("PRAGMA journal_mode")), "wal");
    EXPECT_EQ(std::get<std::int64_t>(*store->db().scalar("PRAGMA foreign_keys")), 1);
    EXPECT_EQ(std::get<std::int64_t>(*store->db().scalar("PRAGMA busy_timeout")), 5000);
    ASSERT_OK(store->integrityCheck());
    // Re-open is a no-op migration.
    store.reset();
    store = open();
    EXPECT_EQ(store->migrationReport().fromVersion, latestSchemaVersion());
}

TEST_F(StorageTest, MigratesFromOlderVersionWithBackup) {
    const Uuid id = Uuid::generate();
    {
        StoreOptions v1;
        v1.migrations = {builtinMigrations()[0]};
        auto old = open(v1);
        ASSERT_TRUE(old);
        EXPECT_EQ(*old->schemaVersion(), 1);
        EXPECT_FALSE(tableExists(old->db(), "relays"));
        ASSERT_OK(
            old->db().run("INSERT INTO endpoints (endpoint_id, display_name, os_family, created_at, updated_at) "
                          "VALUES (?, 'legacy-box', 1, 5, 6)",
                          {Value{id}}));
    }
    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_EQ(store->migrationReport().fromVersion, 1);
    EXPECT_EQ(store->migrationReport().toVersion, latestSchemaVersion());
    ASSERT_TRUE(store->migrationReport().backupPath.has_value());
    EXPECT_TRUE(fs::exists(*store->migrationReport().backupPath));
    auto e = store->endpoints.get(EndpointId{id});
    ASSERT_OK(e);
    EXPECT_EQ(e->displayName, "legacy-box");
    EXPECT_EQ(e->seamlessMode, 0);
    EXPECT_EQ(e->seamlessPrefsJson, "{}");
    EXPECT_FALSE(e->hostColor.has_value());
    e->hostColor = "#FF8800";
    ASSERT_OK(store->endpoints.update(*e));
    // The backup is a usable v1 database containing the old row.
    auto backup = Database::open(*store->migrationReport().backupPath);
    ASSERT_OK(backup);
    EXPECT_EQ(*currentSchemaVersion(**backup), 1);
    EXPECT_EQ(std::get<std::int64_t>(*(*backup)->scalar("SELECT count(*) FROM endpoints")), 1);
    ASSERT_OK(store->integrityCheck());
}

TEST_F(StorageTest, FailedMigrationRollsBackAndKeepsData) {
    EndpointRecord ep = makeEndpoint("keeper", 3);
    {
        auto s = open();
        ASSERT_TRUE(s);
        ASSERT_OK(s->endpoints.insert(ep));
    }
    StoreOptions bad;
    bad.migrations = builtinMigrations();
    bad.migrations.push_back({latestSchemaVersion() + 1, "broken", failingMigration});
    auto failed = Store::open(path_, bad);
    ASSERT_FALSE(failed.has_value());
    EXPECT_NE(failed.error().message.find("broken"), std::string::npos) << failed.error().message;
    EXPECT_TRUE(fs::exists(path_.string() + ".bak-v" + std::to_string(latestSchemaVersion())));

    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_EQ(*store->schemaVersion(), latestSchemaVersion());
    EXPECT_FALSE(tableExists(store->db(), "half_done"));
    auto e = store->endpoints.get(ep.id);
    ASSERT_OK(e);
    EXPECT_EQ(*e, ep);
    ASSERT_OK(store->integrityCheck());
}

TEST_F(StorageTest, RestoreBackupReplacesDamagedDatabase) {
    EndpointRecord ep = makeEndpoint("restorable");
    fs::path backup = dir_ / "manual.bak";
    {
        auto s = open();
        ASSERT_OK(s->endpoints.insert(ep));
        ASSERT_OK(s->db().backupTo(backup));
        ASSERT_OK(s->endpoints.remove(ep.id));
    }
    {
        std::ofstream trash(path_, std::ios::binary | std::ios::trunc);
        trash << "this is not a database, sorry........";
    }
    fs::remove(path_.string() + "-wal");
    EXPECT_FALSE(Store::open(path_).has_value());
    ASSERT_OK(restoreBackup(path_, backup));
    auto s = open();
    ASSERT_TRUE(s);
    ASSERT_OK(s->endpoints.get(ep.id));
}

TEST_F(StorageTest, RefusesNewerSchema) {
    {
        StoreOptions future;
        future.migrations = builtinMigrations();
        future.migrations.push_back(
            {99, "from_the_future", [](Database& db) { return db.exec("CREATE TABLE future_t (x)"); }});
        ASSERT_TRUE(open(future));
    }
    auto r = Store::open(path_);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().code, ErrorCode::Unsupported);
}

TEST_F(StorageTest, TransactionRollsBackOnScopeExitAndNests) {
    auto store = open();
    EndpointRecord a = makeEndpoint("a"), b = makeEndpoint("b"), c = makeEndpoint("c");
    {
        auto tx = Transaction::begin(store->db());
        ASSERT_OK(tx);
        ASSERT_OK(store->endpoints.insert(a));
        EXPECT_TRUE(store->db().inTransaction());
    }  // no commit
    EXPECT_FALSE(store->db().inTransaction());
    EXPECT_EQ(*store->endpoints.count(), 0);
    {
        auto tx = Transaction::begin(store->db());
        ASSERT_OK(tx);
        ASSERT_OK(store->endpoints.insert(b));
        {
            auto inner = Transaction::begin(store->db());
            ASSERT_OK(inner);
            ASSERT_OK(store->endpoints.insert(c));
        }  // savepoint rolled back
        ASSERT_OK(tx->commit());
    }
    EXPECT_EQ(*store->endpoints.count(), 1);
    ASSERT_OK(store->endpoints.get(b.id));
    EXPECT_EQ(store->endpoints.get(c.id).error().code, ErrorCode::NotFound);
}

TEST_F(StorageTest, WorkspaceSaveIsAtomic) {
    auto store = open();
    EndpointRecord ep = makeEndpoint("ws-host");
    ASSERT_OK(store->endpoints.insert(ep));
    WorkspaceBundle good = makeBundle("Code", {ep.id});
    ASSERT_OK(store->workspaces.saveBundle(good));
    auto loaded = store->workspaces.loadBundle(good.workspace.id);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->zones.size(), 2u);
    EXPECT_EQ(loaded->tiles.size(), 3u);
    EXPECT_EQ(loaded->workspace, good.workspace);

    // A replacement whose LAST tile references a missing endpoint must leave everything untouched.
    WorkspaceBundle bad = good;
    bad.workspace.name = "Renamed";
    bad.zones.resize(1);
    for (auto& t : bad.tiles)
        t.zoneId = bad.zones[0].id;
    bad.tiles.back().endpointId = EndpointId::generate();
    auto s = store->workspaces.saveBundle(bad);
    ASSERT_FALSE(s.has_value());
    EXPECT_EQ(s.error().code, ErrorCode::InvalidArgument);
    EXPECT_FALSE(store->db().inTransaction());
    auto after = store->workspaces.loadBundle(good.workspace.id);
    ASSERT_OK(after);
    EXPECT_EQ(*after, *loaded);

    // A valid replacement swaps zones and tiles in one step.
    bad.tiles.back().endpointId = ep.id;
    ASSERT_OK(store->workspaces.saveBundle(bad));
    auto replaced = store->workspaces.loadBundle(good.workspace.id);
    ASSERT_OK(replaced);
    EXPECT_EQ(replaced->workspace.name, "Renamed");
    EXPECT_EQ(replaced->zones.size(), 1u);
    EXPECT_EQ(*store->zones.count(), 1);
}

TEST_F(StorageTest, ForeignKeysCascade) {
    auto store = open();
    EndpointRecord ep = makeEndpoint("doomed"), other = makeEndpoint("survivor");
    ASSERT_OK(store->endpoints.insert(ep));
    ASSERT_OK(store->endpoints.insert(other));
    CredentialProfileRecord cred;
    cred.id = CredentialId::generate();
    cred.label = "lab";
    cred.username = "adam";
    cred.sealedSecretLocator = "vault://v1/abc";
    ASSERT_OK(store->credentials.insert(cred));
    auto profile = makeProfile(ep.id, "rdp");
    profile.credentialRef = cred.id;
    ASSERT_OK(store->connectionProfiles.insert(profile));
    auto keep = makeProfile(other.id, "vnc");
    keep.credentialRef = cred.id;
    ASSERT_OK(store->connectionProfiles.insert(keep));
    ASSERT_OK(store->endpointAddresses.insert({Uuid::generate(), ep.id, "10.0.0.5", 3389, 1, 0, {}}));
    ASSERT_OK(store->wakeProfiles.insert({Uuid::generate(), ep.id, "aa:bb:cc:dd:ee:ff", {}, "{}"}));
    ASSERT_OK(
        store->knownIdentities.insert({Uuid::generate(), profile.id, 1, "sha256:aa", 1, 2, IdentityState::Pinned}));
    CompanionRecord comp;
    comp.id = CompanionId::generate();
    comp.endpointId = ep.id;
    ASSERT_OK(store->companions.insert(comp));
    VirtualDesktopDescriptorRecord vd;
    vd.id = VirtualDesktopId::generate();
    vd.endpointId = ep.id;
    vd.name = "Desktop 2";
    vd.providerId = "{guid}";
    ASSERT_OK(store->virtualDesktops.insert(vd));
    ProjectionRecord proj;
    proj.id = ProjectionId::generate();
    proj.endpointId = ep.id;
    proj.displayName = "Build desktop";
    proj.alias = "build";
    proj.transportProfileId = profile.id;
    ASSERT_OK(store->projections.insert(proj));
    WorkspaceBundle b = makeBundle("QA", {ep.id, other.id}, 2, 4);
    b.tiles[0].projectionId = proj.id;
    ASSERT_OK(store->workspaces.saveBundle(b));

    // Orphans are rejected outright.
    EXPECT_EQ(store->connectionProfiles.insert(makeProfile(EndpointId::generate(), "orphan")).error().code,
              ErrorCode::InvalidArgument);
    EXPECT_EQ(store->knownIdentities.pinnedForProfile(profile.id)->size(), 1u);

    ASSERT_OK(store->endpoints.remove(ep.id));
    EXPECT_EQ(*store->connectionProfiles.count(), 1);
    EXPECT_EQ(*store->endpointAddresses.count(), 0);
    EXPECT_EQ(*store->wakeProfiles.count(), 0);
    EXPECT_EQ(*store->knownIdentities.count(), 0);
    EXPECT_EQ(*store->companions.count(), 0);
    EXPECT_EQ(*store->virtualDesktops.count(), 0);
    EXPECT_EQ(*store->projections.count(), 0);
    EXPECT_EQ(store->tiles.listForWorkspace(b.workspace.id)->size(), 2u);  // only the survivor's tiles remain

    ASSERT_OK(store->credentials.remove(cred.id));
    EXPECT_FALSE(store->connectionProfiles.get(keep.id)->credentialRef.has_value());  // SET NULL

    ASSERT_OK(store->zones.remove(b.zones[0].id));
    for (const auto& t : *store->tiles.listForWorkspace(b.workspace.id))
        EXPECT_NE(t.zoneId, b.zones[0].id);
    ASSERT_OK(store->workspaces.remove(b.workspace.id));
    EXPECT_EQ(*store->zones.count(), 0);
    EXPECT_EQ(*store->tiles.count(), 0);
    EXPECT_EQ(store->workspaces.remove(b.workspace.id).error().code, ErrorCode::NotFound);
    ASSERT_OK(store->integrityCheck());
}

TEST_F(StorageTest, LookupsAndUniqueness) {
    auto store = open();
    EndpointRecord a = makeEndpoint("Mac Studio", 1), b = makeEndpoint("win-build", 2);
    ASSERT_OK(store->endpoints.insert(a));
    ASSERT_OK(store->endpoints.insert(b));
    EXPECT_EQ(store->endpoints.findByAlias("alias-win-build")->id, b.id);
    EXPECT_EQ(store->endpoints.findByAlias("mac studio")->id, a.id);  // display-name fallback, case-insensitive
    EXPECT_EQ(store->endpoints.findBySlot(2)->id, b.id);
    EXPECT_EQ(store->endpoints.findBySlot(9).error().code, ErrorCode::NotFound);
    EXPECT_EQ(store->endpoints.insert(a).error().code, ErrorCode::AlreadyExists);
    EndpointRecord clash = makeEndpoint("third", 2);
    EXPECT_EQ(store->endpoints.insert(clash).error().code, ErrorCode::AlreadyExists);  // slot taken
    clash.directSlot.reset();
    clash.tagsJson = "{not json";
    EXPECT_EQ(store->endpoints.insert(clash).error().code, ErrorCode::InvalidArgument);  // json_valid CHECK
    EXPECT_EQ(store->endpoints.update(makeEndpoint("ghost")).error().code, ErrorCode::NotFound);
    EXPECT_EQ(store->endpoints.list()->size(), 2u);

    WorkspaceBundle w = makeBundle("Incident", {});
    w.workspace.directSlot = 4;
    ASSERT_OK(store->workspaces.saveBundle(w));
    EXPECT_EQ(store->workspaces.findByName("incident")->id, w.workspace.id);
    EXPECT_EQ(store->workspaces.findBySlot(4)->id, w.workspace.id);
    WorkspaceBundle dup = makeBundle("INCIDENT", {});
    EXPECT_EQ(store->workspaces.saveBundle(dup).error().code, ErrorCode::AlreadyExists);

    ASSERT_OK(store->settings.set("ui.theme", R"("dark")"));
    ASSERT_OK(store->settings.set("ui.theme", R"("light")"));
    EXPECT_EQ(**store->settings.value("ui.theme"), R"("light")");
    EXPECT_FALSE(store->settings.value("missing")->has_value());
    EXPECT_GT(store->db().cachedStatementCount(), 0u);
}

TEST_F(StorageTest, ReopenKeepsCommittedAndDropsUncommitted) {
    EndpointRecord committed = makeEndpoint("committed"), lost = makeEndpoint("uncommitted");
    fs::path crashCopy = dir_ / "crash" / "state.db";
    fs::create_directories(crashCopy.parent_path());
    {
        auto store = open();
        ASSERT_OK(store->endpoints.insert(committed));
        auto tx = Transaction::begin(store->db());
        ASSERT_OK(tx);
        ASSERT_OK(store->endpoints.insert(lost));
        // Simulate a kill -9 mid-transaction: snapshot the on-disk files as they are right now.
        fs::copy_file(path_, crashCopy);
        if (fs::exists(path_.string() + "-wal"))
            fs::copy_file(path_.string() + "-wal", crashCopy.string() + "-wal");
        // store destroyed with the transaction still open → rollback
    }
    for (const fs::path& p : {path_, crashCopy}) {
        auto store = Store::open(p);
        ASSERT_OK(store);
        ASSERT_OK((*store)->integrityCheck());
        auto e = (*store)->endpoints.get(committed.id);
        ASSERT_OK(e);
        EXPECT_EQ(*e, committed);
        EXPECT_EQ((*store)->endpoints.get(lost.id).error().code, ErrorCode::NotFound);
        EXPECT_EQ(*(*store)->endpoints.count(), 1);
    }
}

TEST_F(StorageTest, AuditAppendQueryPrune) {
    auto store = open();
    EndpointId ep = EndpointId::generate();  // audit rows need no live endpoint
    for (int i = 0; i < 10; ++i) {
        AuditEventRecord e;
        e.timestamp = 1000 + i;
        e.type = i % 2 ? AuditEventType::Connect : AuditEventType::ClipboardCrossZone;
        if (i < 4)
            e.endpointId = ep;
        e.metadataJson = R"({"bytes":12,"from_zone":"dev","to_zone":"prod"})";
        auto stored = store->audit.append(e);
        ASSERT_OK(stored);
        EXPECT_FALSE(stored->id.isNil());
    }
    auto all = store->audit.query({});
    ASSERT_OK(all);
    ASSERT_EQ(all->size(), 10u);
    EXPECT_EQ(all->front().timestamp, 1009);  // newest first
    AuditQuery q;
    q.type = AuditEventType::Connect;
    q.since = 1003;
    EXPECT_EQ(store->audit.query(q)->size(), 4u);
    AuditQuery byEp;
    byEp.endpointId = ep;
    byEp.limit = 3;
    EXPECT_EQ(store->audit.query(byEp)->size(), 3u);
    EXPECT_EQ(*store->audit.pruneOlderThan(1004), 4);
    EXPECT_EQ(*store->audit.pruneToMaxRows(2), 4);
    auto rest = store->audit.query({});
    ASSERT_EQ(rest->size(), 2u);
    EXPECT_EQ(rest->back().timestamp, 1008);
    auto now = store->audit.append({});
    ASSERT_OK(now);
    EXPECT_GT(now->timestamp, 1'600'000'000'000);
}

TEST_F(StorageTest, ExportImportRoundTrip) {
    auto store = open();
    std::vector<EndpointId> eps;
    for (int i = 0; i < 3; ++i) {
        EndpointRecord e = makeEndpoint("host-" + std::to_string(i), i + 1);
        e.notes = "line1\nline2 \"quoted\" \xC3\xA9";
        ASSERT_OK(store->endpoints.insert(e));
        eps.push_back(e.id);
        ASSERT_OK(store->endpointAddresses.insert({Uuid::generate(), e.id, "host.lan", {}, 1, i, 123}));
    }
    CredentialProfileRecord cred;
    cred.id = CredentialId::generate();
    cred.label = "work";
    cred.username = "adam";
    cred.domain = "CORP";
    cred.authType = 2;
    cred.sealedSecretLocator = "vault://v1/0123";
    cred.policyJson = R"({"reauth":"biometric"})";
    cred.expiresAt = 99;
    ASSERT_OK(store->credentials.insert(cred));
    auto profile = makeProfile(eps[0], "rdp-main");
    profile.credentialRef = cred.id;
    ASSERT_OK(store->connectionProfiles.insert(profile));
    ASSERT_OK(
        store->knownIdentities.insert({Uuid::generate(), profile.id, 1, "sha256:beef", 10, 20, IdentityState::Pinned}));
    TopologyProfileRecord topo{
        TopologyProfileId::generate(), "Desk", R"({"displays":[{"w":5120,"h":1440}]})", "{}", 1, 2};
    ASSERT_OK(store->topologies.insert(topo));
    RelayRecord relay{RelayId::generate(), "closet-pi", "10.0.0.2", 7009, "sha256:11", "{}", {}};
    ASSERT_OK(store->relays.insert(relay));
    ASSERT_OK(store->wakeProfiles.insert({Uuid::generate(), eps[1], "aa:bb:cc:00:11:22", relay.id, "{}"}));
    CompanionRecord comp;
    comp.id = CompanionId::generate();
    comp.endpointId = eps[2];
    comp.port = 7010;
    ASSERT_OK(store->companions.insert(comp));
    VirtualDesktopDescriptorRecord vd;
    vd.id = VirtualDesktopId::generate();
    vd.endpointId = eps[2];
    vd.name = "Desktop 2";
    vd.active = false;
    vd.lastObservedAt = 77;
    ASSERT_OK(store->virtualDesktops.insert(vd));
    ProjectionRecord proj;
    proj.id = ProjectionId::generate();
    proj.endpointId = eps[2];
    proj.displayName = "Build";
    proj.alias = "build";
    proj.negotiatedMode = 2;
    ASSERT_OK(store->projections.insert(proj));
    WorkspaceBundle w = makeBundle("Code", eps, 3, 5);
    w.workspace.topologyId = topo.id;
    w.workspace.directSlot = 1;
    w.workspace.protectedLayout = true;
    w.tiles[1].projectionId = proj.id;
    w.tiles[1].x = 0.125;
    ASSERT_OK(store->workspaces.saveBundle(w));
    ASSERT_OK(store->settings.set("leader", R"({"key":"F13"})"));
    ASSERT_OK(store->audit.append({Uuid{}, 5, AuditEventType::PolicyChange, eps[0], {}, "{}"}));

    auto json = store->exportJson({.includeAudit = true, .indent = 2});
    ASSERT_OK(json);
    EXPECT_NE(json->find("\"format\": \"remotewm-export\""), std::string::npos);
    EXPECT_NE(json->find("\"schema_version\": " + std::to_string(latestSchemaVersion())), std::string::npos);
    EXPECT_NE(json->find("\"displays\""), std::string::npos);  // policy JSON embedded structurally

    fs::path otherPath = dir_ / "other.db";
    auto other = Store::open(otherPath);
    ASSERT_OK(other);
    ASSERT_OK((*other)->endpoints.insert(makeEndpoint("stale-should-vanish")));
    auto report = (*other)->importJson(*json, ImportMode::Replace);
    ASSERT_OK(report);
    EXPECT_GT(report->rows, 20);
    Store& o = **other;
    EXPECT_EQ(*o.endpoints.list(), *store->endpoints.list());
    EXPECT_EQ(*o.endpointAddresses.list(), *store->endpointAddresses.list());
    EXPECT_EQ(*o.credentials.list(), *store->credentials.list());
    EXPECT_EQ(*o.connectionProfiles.list(), *store->connectionProfiles.list());
    EXPECT_EQ(*o.knownIdentities.list(), *store->knownIdentities.list());
    EXPECT_EQ(*o.topologies.list(), *store->topologies.list());
    EXPECT_EQ(*o.relays.list(), *store->relays.list());
    EXPECT_EQ(*o.wakeProfiles.list(), *store->wakeProfiles.list());
    EXPECT_EQ(*o.companions.list(), *store->companions.list());
    EXPECT_EQ(*o.virtualDesktops.list(), *store->virtualDesktops.list());
    EXPECT_EQ(*o.projections.list(), *store->projections.list());
    EXPECT_EQ(*o.workspaces.loadBundle(w.workspace.id), *store->workspaces.loadBundle(w.workspace.id));
    EXPECT_EQ(*o.settings.list(), *store->settings.list());
    EXPECT_EQ(*o.audit.list(), *store->audit.list());
    ASSERT_OK(o.integrityCheck());
    // Merge is idempotent.
    ASSERT_OK(o.importJson(*json, ImportMode::Merge));
    EXPECT_EQ(*o.endpoints.count(), 3);

    // Hostile / incompatible documents are rejected without touching state.
    EXPECT_EQ(o.importJson("{nope").error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(o.importJson(R"({"format":"remotewm-export","format_version":99,"tables":{}})").error().code,
              ErrorCode::Unsupported);
    EXPECT_EQ(o.importJson(R"({"format":"remotewm-export","format_version":1,"schema_version":9999,"tables":{}})")
                  .error()
                  .code,
              ErrorCode::Unsupported);
    std::string dangling =
        R"({"format":"remotewm-export","format_version":1,"tables":{"connection_profiles":[{"profile_id":")" +
        Uuid::generate().toString() + R"(","endpoint_id":")" + Uuid::generate().toString() +
        R"(","name":"x","protocol":1,"session_mode":1}]}})";
    EXPECT_FALSE(o.importJson(dangling, ImportMode::Replace).has_value());
    EXPECT_FALSE(o.db().inTransaction());
    EXPECT_EQ(*o.endpoints.count(), 3);  // the failed Replace wiped nothing
    std::string badType =
        R"({"format":"remotewm-export","format_version":1,"tables":{"endpoints":[{"endpoint_id":42}]}})";
    EXPECT_EQ(o.importJson(badType).error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(*o.endpoints.count(), 3);

    // Single-workspace export/import (`remotewm workspace export`).
    auto wsJson = store->exportWorkspaceJson(w.workspace.id);
    ASSERT_OK(wsJson);
    fs::path thirdPath = dir_ / "third.db";
    auto third = Store::open(thirdPath);
    ASSERT_OK(third);
    auto wsReport = (*third)->importWorkspaceJson(*wsJson);
    ASSERT_OK(wsReport);
    EXPECT_EQ(wsReport->rows, 1 + 3 + 5);
    EXPECT_EQ(wsReport->unresolvedReferences, 1 + 5 + 1);  // topology, 5 tile endpoints, 1 projection
    auto imported = (*third)->workspaces.loadBundle(w.workspace.id);
    ASSERT_OK(imported);
    EXPECT_EQ(imported->zones, w.zones);
    EXPECT_FALSE(imported->tiles[0].endpointId.has_value());
    // On the origin controller every reference resolves; importing as a copy needs a new name.
    EXPECT_EQ(store->importWorkspaceJson(*wsJson, true).error().code, ErrorCode::AlreadyExists);
    auto same = store->importWorkspaceJson(*wsJson);
    ASSERT_OK(same);
    EXPECT_EQ(same->unresolvedReferences, 0);
    EXPECT_EQ(*store->workspaces.loadBundle(w.workspace.id)->tiles[1].projectionId, proj.id);
}

TEST_F(StorageTest, PlaintextSecretsNeverLandInDatabase) {
    const std::string password = "Tr0ub4dor&3-plaintext-password";
    const std::string locator = "vault://v1/5f1c";
    {
        auto store = open();
        CredentialProfileRecord cred;
        cred.id = CredentialId::generate();
        cred.label = "prod";
        cred.username = "svc-build";
        cred.sealedSecretLocator = locator;
        ASSERT_OK(store->credentials.insert(cred));
        EndpointRecord ep = makeEndpoint("prod-box");
        ASSERT_OK(store->endpoints.insert(ep));
        ASSERT_OK(store->audit.append(
            {Uuid{}, 0, AuditEventType::AuthenticationFailure, ep.id, {}, R"({"reason":"denied"})"}));
        auto json = store->exportJson({.includeAudit = true});
        ASSERT_OK(json);
        EXPECT_EQ(json->find(password), std::string::npos);
        auto clean = scanForSecrets(path_, {password});
        ASSERT_OK(clean);
        EXPECT_TRUE(clean->empty());
        // Positive controls: the scanner does find what is stored (WAL included), in each encoding.
        auto found = scanForSecrets(path_, {password, locator});
        ASSERT_OK(found);
        ASSERT_FALSE(found->empty());
        EXPECT_EQ(found->front().needleIndex, 1u);
        ep.notes = "oops " + password;
        ASSERT_OK(store->endpoints.update(ep));
        auto leaked = scanForSecrets(path_, {password});
        ASSERT_OK(leaked);
        EXPECT_FALSE(leaked->empty());
    }
    EXPECT_EQ(scanForSecrets(dir_ / "missing.db", {password}).error().code, ErrorCode::NotFound);
}

// Epic 1.3 acceptance: 1,000 endpoints / 100 workspaces.
TEST_F(StorageTest, Benchmark1000Endpoints100Workspaces) {
    using Clock = std::chrono::steady_clock;
    auto ms = [](Clock::time_point a) { return std::chrono::duration<double, std::milli>(Clock::now() - a).count(); };
    auto store = open();
    std::vector<EndpointRecord> eps;
    std::vector<WorkspaceBundle> bundles;
    for (int i = 0; i < 1000; ++i)
        eps.push_back(makeEndpoint("endpoint-" + std::to_string(i), i));
    std::vector<EndpointId> ids;
    for (const auto& e : eps)
        ids.push_back(e.id);

    auto t = Clock::now();
    {
        auto tx = Transaction::begin(store->db());
        ASSERT_OK(tx);
        for (const auto& e : eps) {
            ASSERT_OK(store->endpoints.insert(e));
            ASSERT_OK(store->endpointAddresses.insert({Uuid::generate(), e.id, "10.1.2.3", 3389, 1, 0, {}}));
            ASSERT_OK(store->endpointAddresses.insert({Uuid::generate(), e.id, "host.tailnet", {}, 2, 1, {}}));
            ASSERT_OK(store->connectionProfiles.insert(makeProfile(e.id, "default")));
        }
        ASSERT_OK(tx->commit());
    }
    double insertEndpoints = ms(t);

    t = Clock::now();
    for (int i = 0; i < 100; ++i) {
        std::vector<EndpointId> subset(ids.begin() + i * 10, ids.begin() + i * 10 + 8);
        WorkspaceBundle b = makeBundle("workspace-" + std::to_string(i), subset, 4, 8);
        b.workspace.directSlot = i;
        ASSERT_OK(store->workspaces.saveBundle(b));  // one transaction each (realistic save path)
        bundles.push_back(std::move(b));
    }
    double saveWorkspaces = ms(t);

    t = Clock::now();
    auto all = store->endpoints.list();
    ASSERT_OK(all);
    ASSERT_EQ(all->size(), 1000u);
    double listEndpoints = ms(t);

    t = Clock::now();
    for (int i = 0; i < 1000; ++i)
        ASSERT_OK(store->endpoints.findByAlias("alias-endpoint-" + std::to_string(i)));
    double aliasLookups = ms(t);

    t = Clock::now();
    for (int i = 0; i < 1000; ++i)
        ASSERT_OK(store->endpoints.findBySlot(i));
    double slotLookups = ms(t);

    t = Clock::now();
    for (const auto& b : bundles) {
        auto loaded = store->workspaces.loadBundle(b.workspace.id);
        ASSERT_OK(loaded);
        ASSERT_EQ(loaded->tiles.size(), 8u);
    }
    double loadWorkspaces = ms(t);

    t = Clock::now();
    auto json = store->exportJson({.includeAudit = false, .indent = -1});
    ASSERT_OK(json);
    double exportAll = ms(t);

    fs::path otherPath = dir_ / "bench-import.db";
    auto other = Store::open(otherPath);
    ASSERT_OK(other);
    t = Clock::now();
    ASSERT_OK((*other)->importJson(*json));
    double importAll = ms(t);
    EXPECT_EQ(*(*other)->endpoints.count(), 1000);
    EXPECT_EQ(*(*other)->tiles.count(), 800);

    t = Clock::now();
    ASSERT_OK(store->integrityCheck());
    double integrity = ms(t);

    store.reset();
    t = Clock::now();
    store = open();
    ASSERT_TRUE(store);
    ASSERT_EQ(*store->workspaces.count(), 100);
    double reopen = ms(t);

    std::printf("[ BENCH    ] insert 1000 endpoints (+2000 addresses, +1000 profiles), 1 txn : %8.2f ms\n",
                insertEndpoints);
    std::printf("[ BENCH    ] save 100 workspaces (4 zones + 8 tiles each), 100 txns        : %8.2f ms\n",
                saveWorkspaces);
    std::printf("[ BENCH    ] list 1000 endpoints                                           : %8.2f ms\n",
                listEndpoints);
    std::printf("[ BENCH    ] 1000 alias lookups                                            : %8.2f ms\n",
                aliasLookups);
    std::printf("[ BENCH    ] 1000 direct-slot lookups                                      : %8.2f ms\n", slotLookups);
    std::printf("[ BENCH    ] load 100 workspace bundles                                    : %8.2f ms\n",
                loadWorkspaces);
    std::printf("[ BENCH    ] export all to JSON (%zu bytes)                             : %8.2f ms\n", json->size(),
                exportAll);
    std::printf("[ BENCH    ] import all from JSON (replace)                                : %8.2f ms\n", importAll);
    std::printf("[ BENCH    ] integrity_check + foreign_key_check                           : %8.2f ms\n", integrity);
    std::printf("[ BENCH    ] reopen + count                                                : %8.2f ms\n", reopen);
    // Generous ceilings so the benchmark also guards against gross regressions on slow CI.
    EXPECT_LT(insertEndpoints, 5000.0);
    EXPECT_LT(saveWorkspaces, 5000.0);
    EXPECT_LT(listEndpoints, 500.0);
    EXPECT_LT(aliasLookups, 1000.0);
    EXPECT_LT(loadWorkspaces, 1000.0);
}

// ---- desktop mode (ADR 0010): placement history and per-topology desktop state ----

namespace {
WindowPlacementRecord makePlacement(const EndpointId& ep, const std::string& app, const std::string& title, int ordinal,
                                    const std::string& topology, int x = 10) {
    WindowPlacementRecord p;
    p.endpointId = ep;
    p.appKey = app;
    p.titleKey = title;
    p.ordinal = ordinal;
    p.topology = topology;
    p.displayId = "DP-1";
    p.x = x;
    p.y = 20;
    p.width = 800;
    p.height = 600;
    p.desktop = 1;
    p.snap = "left";
    p.maximised = true;
    return p;
}
}  // namespace

TEST_F(StorageTest, MigrationV3CreatesDesktopTables) {
    {
        StoreOptions o;
        o.migrations = {builtinMigrations()[0], builtinMigrations()[1]};
        auto old = open(o);
        ASSERT_TRUE(old);
        EXPECT_EQ(*old->schemaVersion(), 2);
        EXPECT_FALSE(tableExists(old->db(), "window_placements"));
        ASSERT_OK(old->endpoints.insert(makeEndpoint("kept")));
    }
    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_GE(*store->schemaVersion(), 3);
    EXPECT_TRUE(tableExists(store->db(), "window_placements"));
    EXPECT_TRUE(tableExists(store->db(), "desktop_state"));
    EXPECT_EQ(*store->endpoints.count(), 1);
}

TEST_F(StorageTest, WindowPlacementPutFindListAndNaturalKey) {
    auto store = open();
    ASSERT_TRUE(store);
    auto a = makeEndpoint("a"), b = makeEndpoint("b");
    ASSERT_OK(store->endpoints.insert(a));
    ASSERT_OK(store->endpoints.insert(b));

    auto p1 = store->windowPlacements.put(makePlacement(a.id, "firefox", "browser", 0, "topo-1"));
    ASSERT_OK(p1);
    EXPECT_FALSE(p1->id.isNil());
    EXPECT_GT(p1->lastUsedAt, 0);
    auto got = store->windowPlacements.get(p1->id);
    ASSERT_OK(got);
    EXPECT_EQ(*got, *p1);

    // Same natural key: the row is replaced in place and keeps its id.
    auto again = makePlacement(a.id, "firefox", "browser", 0, "topo-1", 333);
    again.minimised = true;
    auto p1b = store->windowPlacements.put(again);
    ASSERT_OK(p1b);
    EXPECT_EQ(p1b->id, p1->id);
    EXPECT_EQ(*store->windowPlacements.count(), 1);
    auto found = store->windowPlacements.find(a.id, "firefox", "browser", 0, "topo-1");
    ASSERT_OK(found);
    EXPECT_EQ(found->x, 333);
    EXPECT_TRUE(found->minimised);
    EXPECT_TRUE(found->maximised);
    EXPECT_EQ(found->snap, "left");
    EXPECT_EQ(found->displayId, "DP-1");

    // Every component of the key distinguishes rows.
    ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "firefox", "browser", 1, "topo-1")));
    ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "firefox", "", 0, "topo-1")));
    ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "xterm", "browser", 0, "topo-1")));
    ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "firefox", "browser", 0, "topo-2")));
    ASSERT_OK(store->windowPlacements.put(makePlacement(b.id, "firefox", "browser", 0, "topo-1")));
    EXPECT_EQ(*store->windowPlacements.count(), 6);
    EXPECT_EQ(store->windowPlacements.listForTopology("topo-1")->size(), 5u);
    EXPECT_EQ(store->windowPlacements.listForTopology("topo-2")->size(), 1u);
    EXPECT_EQ(store->windowPlacements.listForTopology("")->size(), 6u);
    EXPECT_EQ(store->windowPlacements.listForEndpoint(b.id)->size(), 1u);
    EXPECT_EQ(store->windowPlacements.find(a.id, "nope", "", 0, "topo-1").error().code, ErrorCode::NotFound);

    // Re-keying a row onto another row's natural key replaces that row.
    auto moved = *found;
    moved.ordinal = 1;
    ASSERT_OK(store->windowPlacements.put(moved));
    EXPECT_EQ(*store->windowPlacements.count(), 5);
    EXPECT_EQ(store->windowPlacements.find(a.id, "firefox", "browser", 1, "topo-1")->id, found->id);

    // Validation.
    EXPECT_EQ(store->windowPlacements.put(makePlacement(a.id, "", "t", 0, "topo-1")).error().code,
              ErrorCode::InvalidArgument);
    EXPECT_EQ(store->windowPlacements.put(makePlacement(a.id, "app", "t", 0, "")).error().code,
              ErrorCode::InvalidArgument);
    EXPECT_FALSE(
        store->windowPlacements.put(makePlacement(EndpointId::generate(), "app", "t", 0, "topo-1")).has_value());  // FK
    auto negative = makePlacement(a.id, "app", "t", 0, "topo-1");
    negative.width = -1;
    EXPECT_FALSE(store->windowPlacements.put(negative).has_value());

    // remove / clear.
    ASSERT_OK(store->windowPlacements.remove(found->id));
    EXPECT_EQ(store->windowPlacements.remove(found->id).error().code, ErrorCode::NotFound);
    EXPECT_EQ(*store->windowPlacements.clear(a.id, "topo-2"), 1);
    EXPECT_EQ(*store->windowPlacements.clear(b.id), 1);
    EXPECT_EQ(*store->windowPlacements.clear(), 2);
    EXPECT_EQ(*store->windowPlacements.count(), 0);
}

TEST_F(StorageTest, WindowPlacementHistoryIsBoundedPerEndpoint) {
    auto store = open();
    ASSERT_TRUE(store);
    auto a = makeEndpoint("a"), b = makeEndpoint("b");
    ASSERT_OK(store->endpoints.insert(a));
    ASSERT_OK(store->endpoints.insert(b));
    ASSERT_OK(store->windowPlacements.put(makePlacement(b.id, "other", "", 0, "topo")));
    for (int i = 0; i < 12; ++i) {
        auto p = makePlacement(a.id, "app" + std::to_string(i), "", 0, "topo");
        p.lastUsedAt = 1000 + i;
        ASSERT_OK(store->windowPlacements.put(p, 5));
    }
    auto rows = store->windowPlacements.listForEndpoint(a.id);
    ASSERT_OK(rows);
    ASSERT_EQ(rows->size(), 5u);  // the five newest survive, newest first
    EXPECT_EQ(rows->front().appKey, "app11");
    EXPECT_EQ(rows->back().appKey, "app7");
    EXPECT_EQ(store->windowPlacements.listForEndpoint(b.id)->size(), 1u);  // other endpoints untouched
    // Refreshing an old row keeps it.
    auto old = makePlacement(a.id, "app7", "", 0, "topo");
    old.lastUsedAt = 5000;
    ASSERT_OK(store->windowPlacements.put(old, 5));
    ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "fresh", "", 0, "topo"), 5));
    rows = store->windowPlacements.listForEndpoint(a.id);
    ASSERT_EQ(rows->size(), 5u);
    EXPECT_TRUE(store->windowPlacements.find(a.id, "app7", "", 0, "topo").has_value());
    EXPECT_FALSE(store->windowPlacements.find(a.id, "app8", "", 0, "topo").has_value());
    EXPECT_EQ(*store->windowPlacements.pruneEndpoint(a.id, 0), 5);
}

TEST_F(StorageTest, WindowPlacementsCascadeWithEndpointAndSurviveReopen) {
    auto a = makeEndpoint("a"), b = makeEndpoint("b");
    {
        auto store = open();
        ASSERT_TRUE(store);
        ASSERT_OK(store->endpoints.insert(a));
        ASSERT_OK(store->endpoints.insert(b));
        ASSERT_OK(store->windowPlacements.put(makePlacement(a.id, "x", "", 0, "t")));
        ASSERT_OK(store->windowPlacements.put(makePlacement(b.id, "x", "", 0, "t")));
        ASSERT_OK(store->desktopStates.set("t", R"({"desktops":4,"pinned":["firefox.desktop"]})"));
    }
    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_EQ(*store->windowPlacements.count(), 2);
    ASSERT_OK(store->endpoints.remove(a.id));
    auto rows = store->windowPlacements.list();
    ASSERT_OK(rows);
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ(rows->front().endpointId, b.id);
    EXPECT_EQ(**store->desktopStates.value("t"), R"({"desktops":4,"pinned":["firefox.desktop"]})");
}

TEST_F(StorageTest, DesktopStatePerTopology) {
    auto store = open();
    ASSERT_TRUE(store);
    EXPECT_FALSE(store->desktopStates.value("t1")->has_value());
    ASSERT_OK(store->desktopStates.set("t1", R"({"desktops":2})"));
    ASSERT_OK(store->desktopStates.set("t2", R"({"desktops":3})"));
    ASSERT_OK(store->desktopStates.set("t1", R"({"desktops":5})"));
    EXPECT_EQ(**store->desktopStates.value("t1"), R"({"desktops":5})");
    EXPECT_EQ(**store->desktopStates.value("t2"), R"({"desktops":3})");
    EXPECT_EQ(*store->desktopStates.count(), 2);
    EXPECT_FALSE(store->desktopStates.set("t1", "not json").has_value());
    EXPECT_EQ(store->desktopStates.set("", "{}").error().code, ErrorCode::InvalidArgument);
    EXPECT_EQ(**store->desktopStates.value("t1"), R"({"desktops":5})");
    ASSERT_OK(store->desktopStates.remove("t1"));
    EXPECT_FALSE(store->desktopStates.value("t1")->has_value());
}

TEST_F(StorageTest, ExportImportCarriesDesktopTables) {
    auto store = open();
    ASSERT_TRUE(store);
    auto a = makeEndpoint("a");
    ASSERT_OK(store->endpoints.insert(a));
    auto p = store->windowPlacements.put(makePlacement(a.id, "firefox", "browser", 2, "topo"));
    ASSERT_OK(p);
    ASSERT_OK(store->desktopStates.set("topo", R"({"desktops":2})"));
    auto json = store->exportJson();
    ASSERT_OK(json);
    ASSERT_OK(store->windowPlacements.clear());
    ASSERT_OK(store->desktopStates.remove("topo"));
    ASSERT_OK(store->importJson(*json));
    auto back = store->windowPlacements.get(p->id);
    ASSERT_OK(back);
    EXPECT_EQ(*back, *p);
    EXPECT_EQ(**store->desktopStates.value("topo"), R"({"desktops":2})");
}

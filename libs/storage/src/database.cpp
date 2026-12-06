#include "remotewm/storage/database.h"

#include <sqlite3.h>

#include <chrono>
#include <cstring>

#include "remotewm/base/platform.h"

namespace remotewm::storage {

std::int64_t nowMs() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

namespace {
Error sqliteError(sqlite3* db, int rc, std::string_view context) {
    ErrorCode code = ErrorCode::IoError;
    switch (rc & 0xff) {
        case SQLITE_CONSTRAINT:
            code = (rc == SQLITE_CONSTRAINT_UNIQUE || rc == SQLITE_CONSTRAINT_PRIMARYKEY) ? ErrorCode::AlreadyExists
                                                                                          : ErrorCode::InvalidArgument;
            break;
        case SQLITE_BUSY:
        case SQLITE_LOCKED:
            code = ErrorCode::Unavailable;
            break;
        case SQLITE_READONLY:
        case SQLITE_PERM:
        case SQLITE_AUTH:
            code = ErrorCode::PermissionDenied;
            break;
        case SQLITE_FULL:
        case SQLITE_NOMEM:
        case SQLITE_TOOBIG:
            code = ErrorCode::ResourceExhausted;
            break;
        case SQLITE_MISUSE:
        case SQLITE_RANGE:
        case SQLITE_MISMATCH:
            code = ErrorCode::InvalidArgument;
            break;
        case SQLITE_INTERRUPT:
            code = ErrorCode::Cancelled;
            break;
        default:
            break;
    }
    // sqlite3_errmsg names tables/columns/constraints only, never bound values.
    std::string msg(context);
    msg += ": ";
    msg += db ? sqlite3_errmsg(db) : sqlite3_errstr(rc);
    msg += " (sqlite " + std::to_string(rc) + ")";
    return Error{code, std::move(msg)};
}
}  // namespace

// ---- Statement -------------------------------------------------------------

Statement::Statement(Statement&& o) noexcept : db_(o.db_), stmt_(o.stmt_), owned_(o.owned_) {
    o.stmt_ = nullptr;
}
Statement& Statement::operator=(Statement&& o) noexcept {
    if (this != &o) {
        release();
        db_ = o.db_;
        stmt_ = o.stmt_;
        owned_ = o.owned_;
        o.stmt_ = nullptr;
    }
    return *this;
}
Statement::~Statement() {
    release();
}
void Statement::release() noexcept {
    if (!stmt_)
        return;
    if (owned_) {
        sqlite3_finalize(stmt_);
    } else {
        sqlite3_reset(stmt_);
        sqlite3_clear_bindings(stmt_);
    }
    stmt_ = nullptr;
}

Status Statement::bind(int index, const Value& value) {
    if (!stmt_)
        return fail(ErrorCode::InvalidArgument, "bind on empty statement");
    int rc = SQLITE_OK;
    if (std::holds_alternative<std::monostate>(value)) {
        rc = sqlite3_bind_null(stmt_, index);
    } else if (auto* i = std::get_if<std::int64_t>(&value)) {
        rc = sqlite3_bind_int64(stmt_, index, *i);
    } else if (auto* d = std::get_if<double>(&value)) {
        rc = sqlite3_bind_double(stmt_, index, *d);
    } else if (auto* s = std::get_if<std::string>(&value)) {
        rc = sqlite3_bind_text64(stmt_, index, s->data(), s->size(), SQLITE_TRANSIENT, SQLITE_UTF8);
    } else if (auto* u = std::get_if<Uuid>(&value)) {
        rc = sqlite3_bind_blob(stmt_, index, u->bytes.data(), 16, SQLITE_TRANSIENT);
    }
    if (rc != SQLITE_OK)
        return std::unexpected(sqliteError(db_, rc, "bind"));
    return {};
}

Status Statement::bindAll(std::span<const Value> values) {
    int i = 1;
    for (const auto& v : values) {
        if (auto s = bind(i++, v); !s)
            return s;
    }
    return {};
}

Result<bool> Statement::step() {
    if (!stmt_)
        return fail(ErrorCode::InvalidArgument, "step on empty statement");
    int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_ROW)
        return true;
    if (rc == SQLITE_DONE)
        return false;
    Error e = sqliteError(db_, sqlite3_extended_errcode(db_), "step");
    sqlite3_reset(stmt_);
    return std::unexpected(std::move(e));
}

Status Statement::run() {
    for (;;) {
        auto r = step();
        if (!r)
            return std::unexpected(r.error());
        if (!*r)
            return {};
    }
}

void Statement::reset() {
    if (stmt_)
        sqlite3_reset(stmt_);
}

int Statement::columnCount() const {
    return stmt_ ? sqlite3_column_count(stmt_) : 0;
}
bool Statement::columnIsNull(int col) const {
    return sqlite3_column_type(stmt_, col) == SQLITE_NULL;
}
std::int64_t Statement::columnInt(int col) const {
    return sqlite3_column_int64(stmt_, col);
}
double Statement::columnDouble(int col) const {
    return sqlite3_column_double(stmt_, col);
}
std::string Statement::columnText(int col) const {
    const auto* p = sqlite3_column_text(stmt_, col);
    int n = sqlite3_column_bytes(stmt_, col);
    return p ? std::string(reinterpret_cast<const char*>(p), static_cast<std::size_t>(n)) : std::string();
}
Value Statement::column(int col) const {
    switch (sqlite3_column_type(stmt_, col)) {
        case SQLITE_INTEGER:
            return Value{static_cast<std::int64_t>(sqlite3_column_int64(stmt_, col))};
        case SQLITE_FLOAT:
            return Value{sqlite3_column_double(stmt_, col)};
        case SQLITE_TEXT:
            return Value{columnText(col)};
        case SQLITE_BLOB: {
            const void* p = sqlite3_column_blob(stmt_, col);
            int n = sqlite3_column_bytes(stmt_, col);
            if (n == 16 && p) {
                Uuid u;
                std::memcpy(u.bytes.data(), p, 16);
                return Value{u};
            }
            return Value{std::string(static_cast<const char*>(p), static_cast<std::size_t>(n))};
        }
        default:
            return Value{};
    }
}

// ---- Database --------------------------------------------------------------

Result<std::unique_ptr<Database>> Database::open(const std::filesystem::path& path, const OpenOptions& o) {
    std::error_code ec;
    const bool existed = std::filesystem::exists(path, ec);
    if (!existed && (!o.create || o.readOnly))
        return fail(ErrorCode::NotFound, "database file does not exist");
    int flags = o.readOnly ? SQLITE_OPEN_READONLY : (SQLITE_OPEN_READWRITE | (o.create ? SQLITE_OPEN_CREATE : 0));
    flags |= SQLITE_OPEN_NOMUTEX;
    std::unique_ptr<Database> db(new Database());
    db->path_ = path;
    int rc = sqlite3_open_v2(platform::pathUtf8(path).c_str(), &db->db_, flags, nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(sqliteError(db->db_, rc, "open"));
    sqlite3_extended_result_codes(db->db_, 1);
    sqlite3_busy_timeout(db->db_, o.busyTimeoutMs);
    if (!existed)
        platform::restrictToCurrentUser(path);  // non-secret, but still private user state
    // Touch the header so a non-database file is rejected here rather than later.
    if (auto s = db->exec("SELECT count(*) FROM sqlite_master"); !s)
        return std::unexpected(s.error());
    if (!o.readOnly) {
        if (o.wal) {
            auto mode = db->scalar("PRAGMA journal_mode=WAL");
            if (!mode)
                return std::unexpected(mode.error());
        }
        if (auto s = db->exec(o.synchronousFull ? "PRAGMA synchronous=FULL" : "PRAGMA synchronous=NORMAL"); !s)
            return std::unexpected(s.error());
    }
    if (auto s = db->exec("PRAGMA foreign_keys=ON"); !s)
        return std::unexpected(s.error());
    auto fk = db->scalar("PRAGMA foreign_keys");
    if (!fk || std::get_if<std::int64_t>(&*fk) == nullptr || std::get<std::int64_t>(*fk) != 1)
        return fail(ErrorCode::Unsupported, "SQLite build lacks foreign key enforcement");
    return db;
}

Database::~Database() {
    clearStatementCache();
    if (db_)
        sqlite3_close(db_);
}

void Database::clearStatementCache() {
    for (auto& [sql, st] : cache_)
        sqlite3_finalize(st);
    cache_.clear();
}

Status Database::exec(std::string_view sql) {
    std::string z(sql);
    int rc = sqlite3_exec(db_, z.c_str(), nullptr, nullptr, nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(sqliteError(db_, sqlite3_extended_errcode(db_), "exec"));
    return {};
}

Result<Statement> Database::prepare(std::string_view sql) {
    Statement st;
    st.db_ = db_;
    int rc = sqlite3_prepare_v2(db_, sql.data(), static_cast<int>(sql.size()), &st.stmt_, nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(sqliteError(db_, sqlite3_extended_errcode(db_), "prepare"));
    if (!st.stmt_)
        return fail(ErrorCode::InvalidArgument, "empty SQL statement");
    return st;
}

Result<Statement> Database::cached(std::string_view sql) {
    std::string key(sql);
    auto it = cache_.find(key);
    if (it != cache_.end()) {
        if (sqlite3_stmt_busy(it->second))
            return prepare(sql);  // re-entrant use: fall back to a private copy
        Statement st;
        st.db_ = db_;
        st.stmt_ = it->second;
        st.owned_ = false;
        return st;
    }
    sqlite3_stmt* raw = nullptr;
    int rc =
        sqlite3_prepare_v3(db_, sql.data(), static_cast<int>(sql.size()), SQLITE_PREPARE_PERSISTENT, &raw, nullptr);
    if (rc != SQLITE_OK)
        return std::unexpected(sqliteError(db_, sqlite3_extended_errcode(db_), "prepare"));
    if (!raw)
        return fail(ErrorCode::InvalidArgument, "empty SQL statement");
    cache_.emplace(std::move(key), raw);
    Statement st;
    st.db_ = db_;
    st.stmt_ = raw;
    st.owned_ = false;
    return st;
}

Status Database::run(std::string_view sql, std::initializer_list<Value> args) {
    auto st = cached(sql);
    if (!st)
        return std::unexpected(st.error());
    if (auto s = st->bindAll(std::span<const Value>(args.begin(), args.size())); !s)
        return s;
    return st->run();
}

Result<Value> Database::scalar(std::string_view sql, std::initializer_list<Value> args) {
    auto st = cached(sql);
    if (!st)
        return std::unexpected(st.error());
    if (auto s = st->bindAll(std::span<const Value>(args.begin(), args.size())); !s)
        return std::unexpected(s.error());
    auto row = st->step();
    if (!row)
        return std::unexpected(row.error());
    if (!*row)
        return Value{};
    return st->column(0);
}

std::int64_t Database::changes() const {
    return sqlite3_changes64(db_);
}

Status Database::integrityCheck(bool quick) {
    {
        auto st = prepare(quick ? "PRAGMA quick_check" : "PRAGMA integrity_check");
        if (!st)
            return std::unexpected(st.error());
        auto row = st->step();
        if (!row)
            return std::unexpected(row.error());
        if (!*row)
            return fail(ErrorCode::IoError, "integrity check returned no result");
        std::string first = st->columnText(0);
        if (first != "ok")
            return fail(ErrorCode::IoError, "integrity check failed: " + first);
    }
    auto st = prepare("PRAGMA foreign_key_check");
    if (!st)
        return std::unexpected(st.error());
    auto row = st->step();
    if (!row)
        return std::unexpected(row.error());
    if (*row)
        return fail(ErrorCode::IoError, "foreign key violation in table " + st->columnText(0));
    return {};
}

Status Database::checkpoint() {
    auto st = prepare("PRAGMA wal_checkpoint(TRUNCATE)");
    if (!st)
        return std::unexpected(st.error());
    return st->run();
}

Status Database::backupTo(const std::filesystem::path& destination) {
    if (inTransaction())
        return fail(ErrorCode::InvalidArgument, "backup inside a transaction");
    std::error_code ec;
    std::filesystem::remove(destination, ec);
    auto st = prepare("VACUUM INTO ?1");
    if (!st)
        return std::unexpected(st.error());
    if (auto s = st->bind(1, Value{platform::pathUtf8(destination)}); !s)
        return s;
    if (auto s = st->run(); !s)
        return s;
    platform::restrictToCurrentUser(destination);
    return {};
}

// ---- Transaction -----------------------------------------------------------

Result<Transaction> Transaction::begin(Database& db) {
    int depth = db.txDepth_ + 1;
    Status s = depth == 1 ? db.exec("BEGIN IMMEDIATE") : db.exec("SAVEPOINT remotewm_sp_" + std::to_string(depth));
    if (!s)
        return std::unexpected(s.error());
    db.txDepth_ = depth;
    return Transaction(&db, depth);
}

Transaction::Transaction(Transaction&& o) noexcept : db_(o.db_), depth_(o.depth_) {
    o.db_ = nullptr;
}
Transaction::~Transaction() {
    rollback();
}

Status Transaction::commit() {
    if (!db_)
        return fail(ErrorCode::InvalidArgument, "transaction already finished");
    Status s = depth_ == 1 ? db_->exec("COMMIT") : db_->exec("RELEASE remotewm_sp_" + std::to_string(depth_));
    if (!s) {
        rollback();
        return s;
    }
    db_->txDepth_ = depth_ - 1;
    db_ = nullptr;
    return {};
}

void Transaction::rollback() noexcept {
    if (!db_)
        return;
    if (depth_ == 1) {
        (void)db_->exec("ROLLBACK");
    } else {
        const std::string sp = "remotewm_sp_" + std::to_string(depth_);
        (void)db_->exec("ROLLBACK TO " + sp);
        (void)db_->exec("RELEASE " + sp);
    }
    db_->txDepth_ = depth_ - 1;
    db_ = nullptr;
}

}  // namespace remotewm::storage

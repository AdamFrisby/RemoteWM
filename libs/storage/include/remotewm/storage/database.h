// RAII SQLite wrapper (design §21.6): WAL, foreign keys, busy timeout, prepared
// statement cache, scoped transactions. All errors are remotewm::Result; no exceptions.
#pragma once
#include <cstdint>
#include <filesystem>
#include <initializer_list>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

#include "remotewm/base/ids.h"
#include "remotewm/base/result.h"

struct sqlite3;
struct sqlite3_stmt;

namespace remotewm::storage {

// NULL, INTEGER, REAL, TEXT, 16-byte BLOB (ids are always stored as raw 16-byte blobs).
using Value = std::variant<std::monostate, std::int64_t, double, std::string, Uuid>;

std::int64_t nowMs();  // unix epoch milliseconds (all *_at columns)

class Statement {
public:
    Statement() = default;
    Statement(Statement&&) noexcept;
    Statement& operator=(Statement&&) noexcept;
    Statement(const Statement&) = delete;
    Statement& operator=(const Statement&) = delete;
    ~Statement();  // finalizes (owned) or resets + clears bindings (cached)

    Status bind(int index, const Value& value);  // 1-based
    Status bindAll(std::span<const Value> values);
    Result<bool> step();  // true = a row is available, false = done
    Status run();         // step to completion, discarding rows
    void reset();

    int columnCount() const;
    bool columnIsNull(int col) const;
    std::int64_t columnInt(int col) const;
    double columnDouble(int col) const;
    std::string columnText(int col) const;
    Value column(int col) const;  // 16-byte blobs come back as Uuid

private:
    friend class Database;
    sqlite3* db_ = nullptr;
    sqlite3_stmt* stmt_ = nullptr;
    bool owned_ = true;
    void release() noexcept;
};

struct OpenOptions {
    bool create = true;
    bool readOnly = false;
    bool wal = true;
    bool synchronousFull = false;  // false = NORMAL (consistent after crash; default), true = FULL (durable)
    int busyTimeoutMs = 5000;
};

class Database {
public:
    static Result<std::unique_ptr<Database>> open(const std::filesystem::path& path, const OpenOptions& options = {});
    ~Database();
    Database(const Database&) = delete;
    Database& operator=(const Database&) = delete;

    Status exec(std::string_view sql);                 // one or more statements, no parameters
    Result<Statement> prepare(std::string_view sql);   // uncached, finalized by the Statement
    Result<Statement> cached(std::string_view sql);    // from the prepared-statement cache
    Status run(std::string_view sql, std::initializer_list<Value> args = {});
    Result<Value> scalar(std::string_view sql, std::initializer_list<Value> args = {});  // NULL if no row
    std::int64_t changes() const;
    std::size_t cachedStatementCount() const { return cache_.size(); }
    void clearStatementCache();

    Status integrityCheck(bool quick = false);  // PRAGMA integrity_check / quick_check + foreign_key_check
    Status checkpoint();                        // wal_checkpoint(TRUNCATE)
    Status backupTo(const std::filesystem::path& destination);  // consistent snapshot (VACUUM INTO)

    const std::filesystem::path& path() const { return path_; }
    bool inTransaction() const { return txDepth_ > 0; }

private:
    friend class Transaction;
    Database() = default;
    sqlite3* db_ = nullptr;
    std::filesystem::path path_;
    std::unordered_map<std::string, sqlite3_stmt*> cache_;
    int txDepth_ = 0;
};

// Scoped transaction. Rolls back on scope exit unless commit() succeeded.
// Nested transactions use savepoints.
class Transaction {
public:
    static Result<Transaction> begin(Database& db);
    Transaction(Transaction&&) noexcept;
    Transaction& operator=(Transaction&&) = delete;
    Transaction(const Transaction&) = delete;
    ~Transaction();
    Status commit();
    void rollback() noexcept;

private:
    Transaction(Database* db, int depth) : db_(db), depth_(depth) {}
    Database* db_ = nullptr;
    int depth_ = 0;  // 1 = outermost
};

}  // namespace remotewm::storage

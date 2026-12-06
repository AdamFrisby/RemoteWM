// Internal: column-descriptor tables shared by repositories and JSON import/export.
#pragma once
#include <functional>
#include <optional>
#include <string>
#include <type_traits>
#include <vector>

#include "mini_json.h"
#include "remotewm/storage/database.h"
#include "remotewm/storage/records.h"

namespace remotewm::storage::detail {

// ---- member <-> Value conversions -------------------------------------------
inline Value toValue(const std::string& v) {
    return Value{v};
}
inline Value toValue(std::int64_t v) {
    return Value{v};
}
inline Value toValue(std::int32_t v) {
    return Value{static_cast<std::int64_t>(v)};
}
inline Value toValue(bool v) {
    return Value{static_cast<std::int64_t>(v ? 1 : 0)};
}
inline Value toValue(double v) {
    return Value{v};
}
inline Value toValue(const Uuid& v) {
    return Value{v};
}
template <typename Tag>
Value toValue(const TypedId<Tag>& v) {
    return Value{v.value};
}
template <typename E>
    requires std::is_enum_v<E>
Value toValue(E v) {
    return Value{static_cast<std::int64_t>(v)};
}
template <typename T>
Value toValue(const std::optional<T>& v) {
    return v ? toValue(*v) : Value{};
}

inline bool fromValue(std::string& out, const Value& v) {
    if (auto* s = std::get_if<std::string>(&v)) {
        out = *s;
        return true;
    }
    return false;
}
inline bool fromValue(std::int64_t& out, const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v)) {
        out = *i;
        return true;
    }
    return false;
}
inline bool fromValue(std::int32_t& out, const Value& v) {
    auto* i = std::get_if<std::int64_t>(&v);
    if (!i || *i < INT32_MIN || *i > INT32_MAX)
        return false;
    out = static_cast<std::int32_t>(*i);
    return true;
}
inline bool fromValue(bool& out, const Value& v) {
    if (auto* i = std::get_if<std::int64_t>(&v)) {
        out = *i != 0;
        return true;
    }
    return false;
}
inline bool fromValue(double& out, const Value& v) {
    if (auto* d = std::get_if<double>(&v)) {
        out = *d;
        return true;
    }
    if (auto* i = std::get_if<std::int64_t>(&v)) {
        out = static_cast<double>(*i);
        return true;
    }
    return false;
}
inline bool fromValue(Uuid& out, const Value& v) {
    if (auto* u = std::get_if<Uuid>(&v)) {
        out = *u;
        return true;
    }
    if (auto* s = std::get_if<std::string>(&v)) {  // JSON form
        if (auto u = Uuid::parse(*s)) {
            out = *u;
            return true;
        }
    }
    return false;
}
template <typename Tag>
bool fromValue(TypedId<Tag>& out, const Value& v) {
    return fromValue(out.value, v);
}
template <typename E>
    requires std::is_enum_v<E>
bool fromValue(E& out, const Value& v) {
    std::int32_t i = 0;
    if (!fromValue(i, v))
        return false;
    out = static_cast<E>(i);
    return true;
}
template <typename T>
bool fromValue(std::optional<T>& out, const Value& v) {
    if (std::holds_alternative<std::monostate>(v)) {
        out.reset();
        return true;
    }
    T tmp{};
    if (!fromValue(tmp, v))
        return false;
    out = std::move(tmp);
    return true;
}

// ---- table descriptors -------------------------------------------------------
template <typename R>
struct Column {
    std::string name;
    std::function<Value(const R&)> get;
    std::function<bool(R&, const Value&)> set;
};

template <typename R, typename M>
Column<R> col(const char* name, M R::* member) {
    return Column<R>{name, [member](const R& r) { return toValue(r.*member); },
                     [member](R& r, const Value& v) { return fromValue(r.*member, v); }};
}

template <typename R>
struct TableDef {
    std::string table;
    std::vector<Column<R>> cols;  // cols[0] is the primary key
    std::string orderBy;
    std::string insertSql, upsertSql, updateSql, selectSql, deleteSql, countSql;

    TableDef(std::string t, std::string order, std::vector<Column<R>> c)
        : table(std::move(t)), cols(std::move(c)), orderBy(std::move(order)) {
        std::string names, marks, sets, excl;
        for (std::size_t i = 0; i < cols.size(); ++i) {
            if (i) {
                names += ",";
                marks += ",";
            }
            names += cols[i].name;
            marks += "?";
            if (i) {
                if (i > 1) {
                    sets += ",";
                    excl += ",";
                }
                sets += cols[i].name + "=?";
                excl += cols[i].name + "=excluded." + cols[i].name;
            }
        }
        const std::string& pk = cols[0].name;
        insertSql = "INSERT INTO " + table + " (" + names + ") VALUES (" + marks + ")";
        upsertSql = insertSql + " ON CONFLICT(" + pk + ") DO UPDATE SET " + excl;
        updateSql = "UPDATE " + table + " SET " + sets + " WHERE " + pk + "=?";
        selectSql = "SELECT " + names + " FROM " + table;
        deleteSql = "DELETE FROM " + table + " WHERE " + pk + "=?";
        countSql = "SELECT count(*) FROM " + table;
    }
};

template <typename R>
const TableDef<R>& tableDef();  // specialised in tables.cpp for every record type

template <typename R>
Status writeRow(Database& db, const std::string& sql, const R& r) {
    const auto& def = tableDef<R>();
    auto st = db.cached(sql);
    if (!st)
        return std::unexpected(st.error());
    int i = 1;
    for (const auto& c : def.cols) {
        if (auto s = st->bind(i++, c.get(r)); !s)
            return s;
    }
    return st->run();
}

template <typename R>
Result<std::vector<R>> selectRows(Database& db, const std::string& sql, std::span<const Value> args) {
    const auto& def = tableDef<R>();
    auto st = db.cached(sql);
    if (!st)
        return std::unexpected(st.error());
    if (auto s = st->bindAll(args); !s)
        return std::unexpected(s.error());
    std::vector<R> out;
    for (;;) {
        auto row = st->step();
        if (!row)
            return std::unexpected(row.error());
        if (!*row)
            break;
        R r{};
        for (std::size_t i = 0; i < def.cols.size(); ++i) {
            if (!def.cols[i].set(r, st->column(static_cast<int>(i))))
                return fail(ErrorCode::Internal, "unexpected stored type in " + def.table + "." + def.cols[i].name);
        }
        out.push_back(std::move(r));
    }
    return out;
}

// ---- JSON --------------------------------------------------------------------
inline bool isJsonColumn(const std::string& name) {
    return name.size() > 5 && name.ends_with("_json");
}

template <typename R>
Json rowToJson(const R& r) {
    Json o = Json::object();
    for (const auto& c : tableDef<R>().cols) {
        Value v = c.get(r);
        Json j;
        if (auto* i = std::get_if<std::int64_t>(&v))
            j = Json(*i);
        else if (auto* d = std::get_if<double>(&v))
            j = Json(*d);
        else if (auto* u = std::get_if<Uuid>(&v))
            j = Json(u->toString());
        else if (auto* s = std::get_if<std::string>(&v)) {
            j = Json(*s);
            if (isJsonColumn(c.name)) {  // embed structured settings instead of a quoted blob
                auto parsed = Json::parse(*s);
                if (parsed.is_structured())
                    j = std::move(parsed);
            }
        }
        o[c.name] = std::move(j);
    }
    return o;
}

template <typename R>
Result<R> jsonToRow(const Json& o) {
    const auto& def = tableDef<R>();
    if (!o.is_object())
        return fail(ErrorCode::InvalidArgument, def.table + ": row is not an object");
    R r{};
    for (const auto& c : def.cols) {
        const Json* it = o.find(c.name);
        if (!it)
            continue;  // older export: keep the record default
        Value v;
        if (it->is_null())
            v = Value{};
        else if (it->is_boolean())
            v = Value{static_cast<std::int64_t>(it->asBool() ? 1 : 0)};
        else if (it->is_number_integer())
            v = Value{it->asInt()};
        else if (it->is_number_float())
            v = Value{it->asDouble()};
        else if (it->is_string())
            v = Value{it->asString()};
        else
            v = Value{it->dump()};
        if (!c.set(r, v))
            return fail(ErrorCode::InvalidArgument, def.table + "." + c.name + ": wrong type");
    }
    return r;
}

struct AnyTable {
    std::string name;
    bool audit = false;
    std::function<Result<Json>(Database&)> dump;
    std::function<Result<std::int64_t>(Database&, const Json& rows)> load;  // upsert each row
};
const std::vector<AnyTable>& allTables();  // parents before children

}  // namespace remotewm::storage::detail

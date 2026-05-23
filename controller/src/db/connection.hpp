// SPDX-License-Identifier: Apache-2.0
//
// Thin RAII wrapper over the sqlite3 C API.
//
// Why raw sqlite3 (not Drogon ORM)?
//   * Migrations are plain SQL files; an ORM mapper would add boilerplate
//     for no benefit when we just want `executeRaw` + prepared statements.
//   * Drogon's ORM is async-by-default and assumes a thread pool — overkill
//     for a small embedded SQLite store accessed from request handlers.
//   * Repositories can later be promoted to use Drogon's ORM if needed;
//     this wrapper keeps the surface area tight.
//
// Threading: SQLite itself is built with SQLITE_THREADSAFE=1 by default on
// Linux. The wrapper is *not* synchronised — callers must serialise access
// to a single Connection (one connection per thread is the recommended
// pattern). WAL mode gives us concurrent readers across multiple Connection
// objects pointed at the same DB file.
//
// Errors: anything that's not SQLITE_OK / SQLITE_DONE / SQLITE_ROW becomes
// a thrown SqliteError carrying the sqlite errmsg + the failing SQL when
// available. We don't try to translate sqlite error codes to std::errc;
// callers either succeed or fail.

#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>

struct sqlite3;
struct sqlite3_stmt;

namespace acc::db {

// All sqlite-originated errors funnel through this type. `code` is the
// raw sqlite3 error code (SQLITE_BUSY, SQLITE_CONSTRAINT, ...) so callers
// who care can switch on it (e.g. UNIQUE-violation vs generic failure).
class SqliteError : public std::runtime_error {
public:
    SqliteError(int code, std::string msg)
        : std::runtime_error(std::move(msg)), code_{code} {}

    [[nodiscard]] int code() const noexcept { return code_; }

private:
    int code_;
};

class Connection;

// RAII wrapper around sqlite3_stmt. Move-only — sqlite handles are owning.
// Designed for one-shot use: `bind*` -> `step()` (loop while SQLITE_ROW)
// -> destructor finalises. `reset()` is exposed for callers that want to
// re-execute the same prepared statement (the canonical optimisation).
class Statement {
public:
    Statement() = default;
    Statement(sqlite3* db, sqlite3_stmt* stmt) noexcept;
    ~Statement();

    Statement(const Statement&)            = delete;
    Statement& operator=(const Statement&) = delete;

    Statement(Statement&& other) noexcept;
    Statement& operator=(Statement&& other) noexcept;

    // 1-based parameter indices to match the sqlite3 C API. Throws on a
    // bind failure (invalid index, OOM).
    void bindNull(int idx);
    void bindInt(int idx, int64_t v);
    void bindDouble(int idx, double v);
    // Bound text/blob are copied (SQLITE_TRANSIENT) so the caller's buffer
    // can go out of scope before step().
    void bindText(int idx, std::string_view v);
    void bindBlob(int idx, const void* data, std::size_t n);

    // Convenience: bind a std::optional<T>. nullopt -> NULL, else bindT.
    void bindOptInt(int idx, const std::optional<int64_t>& v);
    void bindOptText(int idx, const std::optional<std::string>& v);

    // Advance the cursor. Returns true if a row is now available
    // (SQLITE_ROW), false on SQLITE_DONE (no more rows). Throws on error.
    bool step();

    // Column accessors — 0-based, valid only after a successful step()==true.
    [[nodiscard]] bool        isNull(int col) const;
    [[nodiscard]] int64_t     columnInt(int col) const;
    [[nodiscard]] double      columnDouble(int col) const;
    [[nodiscard]] std::string columnText(int col) const;
    [[nodiscard]] std::optional<int64_t>     columnOptInt(int col) const;
    [[nodiscard]] std::optional<std::string> columnOptText(int col) const;

    // Reset the cursor + clear bindings so the statement can be re-run.
    void reset();

    [[nodiscard]] sqlite3_stmt* raw() const noexcept { return stmt_; }
    [[nodiscard]] bool          valid() const noexcept { return stmt_ != nullptr; }

private:
    sqlite3*      db_   {nullptr};   // not owned
    sqlite3_stmt* stmt_ {nullptr};   // owned, finalised in dtor
};

// Connection: opens (or creates) a SQLite DB file, configures WAL mode,
// foreign-key enforcement, and a sane busy_timeout. Move-only.
//
// Lifetime: the underlying sqlite3* is closed in the destructor via
// sqlite3_close_v2 which is safe even if prepared statements outlive the
// Connection (they'll be cleaned up lazily). In practice all Statement
// objects must drop before the Connection — we keep the relationship
// caller-managed and document it here.
class Connection {
public:
    // Opens (or creates) `dbFile`. Throws SqliteError on open failure,
    // PRAGMA failure, or filesystem issues (e.g. parent dir missing).
    explicit Connection(const std::filesystem::path& dbFile);
    ~Connection();

    Connection(const Connection&)            = delete;
    Connection& operator=(const Connection&) = delete;

    Connection(Connection&& other) noexcept;
    Connection& operator=(Connection&& other) noexcept;

    // Run one or more SQL statements separated by ';'. Used for DDL /
    // migrations / one-shot pragmas. No parameters, no result rows.
    void executeRaw(std::string_view sql);

    // Prepare a single SQL statement. Returns a Statement bound to this
    // Connection's sqlite3 handle.
    [[nodiscard]] Statement prepare(std::string_view sql);

    // Transaction helpers — implemented as BEGIN/COMMIT/ROLLBACK on the
    // underlying handle. Nesting is *not* supported (sqlite has SAVEPOINTs
    // but the migrator doesn't need them).
    void begin();
    void commit();
    void rollback() noexcept;

    // Escape hatch for code that needs to call sqlite3_* directly
    // (e.g. for sqlite3_last_insert_rowid). Don't sqlite3_close this!
    [[nodiscard]] sqlite3* raw() const noexcept { return db_; }

    // Convenience wrapper around sqlite3_last_insert_rowid. Valid only
    // after a successful INSERT into a ROWID table.
    [[nodiscard]] int64_t lastInsertRowid() const noexcept;

private:
    sqlite3* db_{nullptr};
};

}  // namespace acc::db

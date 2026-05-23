// SPDX-License-Identifier: Apache-2.0

#include "db/connection.hpp"

#include <sqlite3.h>

#include <string>
#include <utility>

namespace acc::db {

namespace {

// Build a SqliteError carrying both the sqlite errcode and its errmsg.
// We prefix with optional context (e.g. failing SQL) so logs are useful.
[[noreturn]] void throwSqlite(sqlite3* db, int code, std::string_view ctx)
{
    const char* msg = db ? sqlite3_errmsg(db) : sqlite3_errstr(code);
    std::string out;
    if (!ctx.empty()) {
        out.append(ctx);
        out.append(": ");
    }
    out.append("sqlite3 error ");
    out.append(std::to_string(code));
    out.append(": ");
    out.append(msg ? msg : "(no message)");
    throw SqliteError(code, std::move(out));
}

}  // namespace

// ---------------------------------------------------------------------------
// Statement
// ---------------------------------------------------------------------------

Statement::Statement(sqlite3* db, sqlite3_stmt* stmt) noexcept
    : db_{db}, stmt_{stmt}
{
}

Statement::~Statement()
{
    if (stmt_) {
        // finalize is safe to call on a stale stmt; ignore the return code
        // (we can't throw from a dtor and the program is exiting the
        // statement's scope anyway).
        sqlite3_finalize(stmt_);
    }
}

Statement::Statement(Statement&& other) noexcept
    : db_{other.db_}, stmt_{other.stmt_}
{
    other.db_   = nullptr;
    other.stmt_ = nullptr;
}

Statement& Statement::operator=(Statement&& other) noexcept
{
    if (this != &other) {
        if (stmt_) {
            sqlite3_finalize(stmt_);
        }
        db_         = other.db_;
        stmt_       = other.stmt_;
        other.db_   = nullptr;
        other.stmt_ = nullptr;
    }
    return *this;
}

void Statement::bindNull(int idx)
{
    const int rc = sqlite3_bind_null(stmt_, idx);
    if (rc != SQLITE_OK) {
        throwSqlite(db_, rc, "bind_null");
    }
}

void Statement::bindInt(int idx, int64_t v)
{
    const int rc = sqlite3_bind_int64(stmt_, idx, v);
    if (rc != SQLITE_OK) {
        throwSqlite(db_, rc, "bind_int64");
    }
}

void Statement::bindDouble(int idx, double v)
{
    const int rc = sqlite3_bind_double(stmt_, idx, v);
    if (rc != SQLITE_OK) {
        throwSqlite(db_, rc, "bind_double");
    }
}

void Statement::bindText(int idx, std::string_view v)
{
    // SQLITE_TRANSIENT tells sqlite to *copy* the buffer, so the caller
    // doesn't have to keep `v` alive until step(). std::string_view's
    // pointer + length map cleanly onto sqlite3_bind_text's signature.
    const int rc = sqlite3_bind_text(
        stmt_, idx, v.data(),
        static_cast<int>(v.size()),
        SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        throwSqlite(db_, rc, "bind_text");
    }
}

void Statement::bindBlob(int idx, const void* data, std::size_t n)
{
    const int rc = sqlite3_bind_blob(
        stmt_, idx, data,
        static_cast<int>(n),
        SQLITE_TRANSIENT);
    if (rc != SQLITE_OK) {
        throwSqlite(db_, rc, "bind_blob");
    }
}

void Statement::bindOptInt(int idx, const std::optional<int64_t>& v)
{
    if (v.has_value()) {
        bindInt(idx, *v);
    } else {
        bindNull(idx);
    }
}

void Statement::bindOptText(int idx, const std::optional<std::string>& v)
{
    if (v.has_value()) {
        bindText(idx, *v);
    } else {
        bindNull(idx);
    }
}

bool Statement::step()
{
    const int rc = sqlite3_step(stmt_);
    if (rc == SQLITE_ROW)  return true;
    if (rc == SQLITE_DONE) return false;
    throwSqlite(db_, rc, "step");
}

bool Statement::isNull(int col) const
{
    return sqlite3_column_type(stmt_, col) == SQLITE_NULL;
}

int64_t Statement::columnInt(int col) const
{
    return sqlite3_column_int64(stmt_, col);
}

double Statement::columnDouble(int col) const
{
    return sqlite3_column_double(stmt_, col);
}

std::string Statement::columnText(int col) const
{
    const unsigned char* text = sqlite3_column_text(stmt_, col);
    if (text == nullptr) {
        return {};   // NULL column or OOM (rare) — caller checks isNull
                     // first if the distinction matters.
    }
    const int n = sqlite3_column_bytes(stmt_, col);
    return std::string{reinterpret_cast<const char*>(text),
                       static_cast<std::size_t>(n)};
}

std::optional<int64_t> Statement::columnOptInt(int col) const
{
    if (isNull(col)) return std::nullopt;
    return columnInt(col);
}

std::optional<std::string> Statement::columnOptText(int col) const
{
    if (isNull(col)) return std::nullopt;
    return columnText(col);
}

void Statement::reset()
{
    if (!stmt_) return;
    // sqlite3_reset returns the *last* step's error code if there was
    // one — we deliberately ignore it here so reset() doesn't re-throw
    // an error that was already surfaced from step().
    sqlite3_reset(stmt_);
    sqlite3_clear_bindings(stmt_);
}

// ---------------------------------------------------------------------------
// Connection
// ---------------------------------------------------------------------------

Connection::Connection(const std::filesystem::path& dbFile)
{
    // OPEN_URI lets callers pass `:memory:` or `file::memory:?cache=shared`
    // through the same code path (tests benefit). NOMUTEX is fine because
    // we own the connection per-thread; FULLMUTEX would serialise every
    // call internally and we don't need that overhead.
    const int flags =
        SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE |
        SQLITE_OPEN_NOMUTEX   | SQLITE_OPEN_URI;

    const int rc = sqlite3_open_v2(dbFile.string().c_str(), &db_, flags,
                                   /*zVfs=*/nullptr);
    if (rc != SQLITE_OK) {
        // sqlite3_open_v2 sometimes returns a non-OK code with db_ still
        // set (so we can read errmsg). Free it and clear before throwing.
        const std::string msg =
            std::string{"sqlite3_open_v2("} + dbFile.string() + ")";
        sqlite3* tmp = db_;
        db_ = nullptr;
        try {
            throwSqlite(tmp, rc, msg);
        } catch (...) {
            if (tmp) sqlite3_close_v2(tmp);
            throw;
        }
    }

    // Set a busy_timeout *first* — subsequent PRAGMAs may briefly contend
    // with another writer on shared-cache scenarios; 5s gives them room.
    // sqlite3_busy_timeout itself never blocks.
    sqlite3_busy_timeout(db_, /*ms=*/5000);

    // WAL mode: better concurrent reader behaviour, durable rollback. The
    // PRAGMA returns the mode it ended up in as a row — we don't care
    // about the value, just that the call succeeds.
    executeRaw("PRAGMA journal_mode=WAL;");

    // Foreign keys are off by default in sqlite (back-compat). Turn them
    // on for every connection — the migration file assumes it.
    executeRaw("PRAGMA foreign_keys=ON;");

    // synchronous=NORMAL is the recommended pairing with WAL; FULL is
    // overkill for a controller DB whose worst-case loss is a few seconds
    // of audit log on a host crash.
    executeRaw("PRAGMA synchronous=NORMAL;");
}

Connection::~Connection()
{
    if (db_) {
        // close_v2 vs close: close_v2 defers cleanup if any prepared
        // statements are still alive, instead of returning SQLITE_BUSY.
        // Safer for nested scopes during dev.
        sqlite3_close_v2(db_);
    }
}

Connection::Connection(Connection&& other) noexcept : db_{other.db_}
{
    other.db_ = nullptr;
}

Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other) {
        if (db_) {
            sqlite3_close_v2(db_);
        }
        db_       = other.db_;
        other.db_ = nullptr;
    }
    return *this;
}

void Connection::executeRaw(std::string_view sql)
{
    // sqlite3_exec wants a NUL-terminated string. std::string_view doesn't
    // guarantee that, so we materialise once. Migration files are small
    // (single KBs); the copy is negligible.
    const std::string buf{sql};
    char* errmsg = nullptr;
    const int rc = sqlite3_exec(db_, buf.c_str(),
                                /*callback=*/nullptr,
                                /*arg=*/nullptr,
                                &errmsg);
    if (rc != SQLITE_OK) {
        // sqlite3_exec uses its own malloc'd errmsg buffer separate from
        // sqlite3_errmsg(db) — copy it out then free.
        std::string msg = "executeRaw failed: ";
        if (errmsg) {
            msg.append(errmsg);
            sqlite3_free(errmsg);
        } else {
            msg.append(sqlite3_errstr(rc));
        }
        throw SqliteError(rc, std::move(msg));
    }
}

Statement Connection::prepare(std::string_view sql)
{
    sqlite3_stmt* stmt = nullptr;
    // sqlite3_prepare_v2 wants byte length OR -1; supplying the size lets
    // us skip the NUL terminator (string_view doesn't guarantee one).
    const int rc = sqlite3_prepare_v2(
        db_, sql.data(),
        static_cast<int>(sql.size()),
        &stmt,
        /*pzTail=*/nullptr);
    if (rc != SQLITE_OK) {
        // Echo back the offending SQL to make debugging less painful --
        // truncate to keep one-line errors readable in test output.
        std::string snippet{sql.substr(0, std::min<std::size_t>(sql.size(), 80))};
        throwSqlite(db_, rc, "prepare(\"" + snippet + "\")");
    }
    return Statement{db_, stmt};
}

void Connection::begin()    { executeRaw("BEGIN;"); }
void Connection::commit()   { executeRaw("COMMIT;"); }
void Connection::rollback() noexcept
{
    // Best-effort: don't throw from rollback -- callers invoke this on the
    // error path of a transaction and don't want a second exception
    // shadowing the original failure.
    char* errmsg = nullptr;
    sqlite3_exec(db_, "ROLLBACK;", nullptr, nullptr, &errmsg);
    if (errmsg) sqlite3_free(errmsg);
}

int64_t Connection::lastInsertRowid() const noexcept
{
    return db_ ? sqlite3_last_insert_rowid(db_) : 0;
}

}  // namespace acc::db

// SPDX-License-Identifier: Apache-2.0

#include "db/migrations.hpp"

#include <trantor/utils/Logger.h>

#include <algorithm>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_set>

namespace acc::db {

namespace {

// Parse the leading integer prefix from a filename. Returns nullopt if the
// stem doesn't start with at least one digit followed by '_'. We refuse
// negative numbers and leading '+' (str -> int rules differ between locales,
// from_chars stays well-defined).
std::optional<int> parseLeadingVersion(std::string_view stem)
{
    // Find the underscore that separates "0001" from "initial".
    const auto under = stem.find('_');
    if (under == std::string_view::npos || under == 0) {
        return std::nullopt;
    }
    const auto numPart = stem.substr(0, under);
    int        v       = 0;
    const auto first   = numPart.data();
    const auto last    = numPart.data() + numPart.size();
    const auto [ptr, ec] = std::from_chars(first, last, v);
    if (ec != std::errc{} || ptr != last || v < 0) {
        return std::nullopt;
    }
    return v;
}

// Read entire file into a string. Throws system_error on any I/O failure;
// the migrator catches this at the call site so the error message includes
// the path context.
std::string readWholeFile(const std::filesystem::path& p)
{
    std::ifstream in(p, std::ios::binary);
    if (!in) {
        throw std::system_error(errno, std::generic_category(),
                                "open migration file " + p.string());
    }
    std::ostringstream ss;
    ss << in.rdbuf();
    if (in.bad()) {
        throw std::system_error(errno, std::generic_category(),
                                "read migration file " + p.string());
    }
    return ss.str();
}

// Wall-clock seconds since the UNIX epoch. INTEGER timestamps make the
// schema portable and let us index/order without dragging in iso-strings.
int64_t nowEpochSeconds()
{
    using namespace std::chrono;
    return duration_cast<seconds>(
        system_clock::now().time_since_epoch()).count();
}

}  // namespace

Migrator::Migrator(Connection& conn, std::filesystem::path migrationsDir)
    : conn_{conn}, dir_{std::move(migrationsDir)}
{
}

std::vector<Migration> Migrator::discover() const
{
    std::vector<Migration> out;

    // If the directory is missing we treat that as a hard error (typo in
    // CLI arg, broken Docker mount). A *present* but *empty* directory is
    // fine — applyAll() returns 0 in that case.
    std::error_code ec;
    if (!std::filesystem::exists(dir_, ec) || ec) {
        throw MigrationError("migrations directory does not exist: "
                             + dir_.string());
    }
    if (!std::filesystem::is_directory(dir_, ec) || ec) {
        throw MigrationError("migrations path is not a directory: "
                             + dir_.string());
    }

    std::unordered_set<int> seenVersions;

    for (const auto& entry : std::filesystem::directory_iterator(dir_)) {
        if (!entry.is_regular_file()) continue;

        const auto& path     = entry.path();
        const auto  ext      = path.extension().string();
        const auto  filename = path.filename().string();

        // Quietly skip non-SQL files (README, backups, .swp). Anything
        // ending in .sql but without a parsable prefix is an *error* —
        // a typo in a migration filename should not be invisible.
        if (ext != ".sql") {
            LOG_DEBUG << "migrator: skipping non-.sql entry " << filename;
            continue;
        }

        const auto version = parseLeadingVersion(path.stem().string());
        if (!version.has_value()) {
            throw MigrationError(
                "migration filename does not start with NNNN_: " + filename);
        }

        if (!seenVersions.insert(*version).second) {
            throw MigrationError(
                "duplicate migration version " + std::to_string(*version)
                + " (from " + filename + ")");
        }

        out.push_back(Migration{*version, path});
    }

    std::sort(out.begin(), out.end(),
              [](const Migration& a, const Migration& b) {
                  return a.version < b.version;
              });
    return out;
}

int Migrator::currentVersion() const
{
    // schema_migrations may not exist yet on a brand-new DB. Catch the
    // "no such table" error (SQLITE_ERROR code 1 with that text) and
    // return 0. Any other failure propagates up.
    try {
        auto stmt = conn_.prepare(
            "SELECT COALESCE(MAX(version), 0) FROM schema_migrations;");
        if (stmt.step()) {
            return static_cast<int>(stmt.columnInt(0));
        }
        return 0;
    } catch (const SqliteError& e) {
        // "no such table: schema_migrations" comes back as code 1 with a
        // text we could match — but the cheap and correct test is just
        // "couldn't query the table, assume it doesn't exist".
        return 0;
    }
}

std::vector<int> Migrator::appliedVersions() const
{
    std::vector<int> versions;
    try {
        auto stmt = conn_.prepare(
            "SELECT version FROM schema_migrations ORDER BY version;");
        while (stmt.step()) {
            versions.push_back(static_cast<int>(stmt.columnInt(0)));
        }
    } catch (const SqliteError&) {
        // table missing — no applied versions yet.
    }
    return versions;
}

void Migrator::ensureMigrationsTable()
{
    // We create schema_migrations from C++ so the migrator can record
    // applied versions even when migration files don't define it
    // themselves (e.g. ad-hoc 0001_min.sql in a test, or a project that
    // wants its first migration to be domain-specific). The real
    // 0001_initial.sql also creates this table — that DDL would conflict
    // here, hence IF NOT EXISTS. Schema must match what the SQL file
    // would produce; keep them in sync.
    conn_.executeRaw(
        "CREATE TABLE IF NOT EXISTS schema_migrations ("
        "  version    INTEGER PRIMARY KEY,"
        "  applied_at INTEGER NOT NULL"
        ");");
}

void Migrator::applyOne(const Migration& m)
{
    const std::string sql = readWholeFile(m.path);

    // One transaction wraps both the schema change and the version-record
    // INSERT so a crash mid-migration leaves the DB unchanged.
    conn_.begin();
    try {
        // The SQL file may contain multiple statements separated by ';'.
        // executeRaw uses sqlite3_exec which handles this correctly.
        conn_.executeRaw(sql);

        // Now record the version. We use a prepared statement here so the
        // version + timestamp can't be shell-injected via filename.
        auto rec = conn_.prepare(
            "INSERT INTO schema_migrations(version, applied_at) "
            "VALUES (?1, ?2);");
        rec.bindInt(1, m.version);
        rec.bindInt(2, nowEpochSeconds());
        rec.step();   // INSERT returns SQLITE_DONE, no row to step over.

        conn_.commit();
    } catch (...) {
        conn_.rollback();
        throw;
    }
}

int Migrator::applyAll()
{
    ensureMigrationsTable();

    const auto migrations = discover();
    if (migrations.empty()) {
        LOG_INFO << "migrator: no migrations found in " << dir_.string();
        return 0;
    }

    // Build a set of already-applied versions so we can short-circuit
    // without re-querying the DB for each candidate.
    std::set<int> applied;
    for (int v : appliedVersions()) applied.insert(v);

    int newlyApplied = 0;
    for (const auto& m : migrations) {
        if (applied.count(m.version) != 0) {
            LOG_DEBUG << "migrator: skipping already-applied version "
                      << m.version;
            continue;
        }

        LOG_INFO << "migrator: applying version " << m.version
                 << " (" << m.path.filename().string() << ")";
        applyOne(m);
        ++newlyApplied;
    }

    LOG_INFO << "migrator: " << newlyApplied
             << " migration(s) applied; schema at version "
             << currentVersion();
    return newlyApplied;
}

}  // namespace acc::db

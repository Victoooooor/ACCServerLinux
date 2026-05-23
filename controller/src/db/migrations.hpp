// SPDX-License-Identifier: Apache-2.0
//
// Forward-only SQL migrator for the controller's SQLite DB.
//
// Files in `migrationsDir` whose names start with a zero-padded integer
// followed by an underscore are treated as migrations. Examples:
//   0001_initial.sql
//   0002_add_foo.sql
//   0003_drop_bar.sql
//
// On applyAll():
//   1. Discover *.sql files, parse their leading integer (the version).
//   2. Sort by version.
//   3. Read schema_migrations (creating it lazily if applying 0001).
//   4. For each unapplied version, run inside a single transaction:
//        BEGIN; <file contents>; INSERT INTO schema_migrations; COMMIT.
//      If any step throws, the transaction rolls back and applyAll
//      re-throws — the DB is left in the state of the last successful
//      migration.
//   5. Return the count of newly applied migrations.
//
// Failure modes:
//   * Missing directory  -> std::filesystem::filesystem_error
//   * Unparsable filename -> InvalidMigrationName (logged & skipped *for
//     extension files that aren't .sql*, but throws if a .sql file has a
//     malformed numeric prefix — we don't want a typo to silently
//     downgrade the schema).
//   * Duplicate version numbers across files -> DuplicateVersionError.
//   * SQL execution failure -> SqliteError from Connection (rolled back).

#pragma once

#include "db/connection.hpp"

#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

namespace acc::db {

class MigrationError : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// One discovered migration on disk. Public so callers (and tests) can
// introspect what would be applied before calling applyAll().
struct Migration {
    int                   version;   // e.g. 1, 2, 3
    std::filesystem::path path;      // absolute path to the .sql file
};

class Migrator {
public:
    Migrator(Connection& conn, std::filesystem::path migrationsDir);

    // Discover + apply all unapplied migrations in version order.
    // Returns the number of migrations newly applied (i.e. excluding any
    // that were already at the current version).
    int applyAll();

    // Discover-only: parse the migrations directory and return the
    // sorted list. Useful for `--migrations-dry-run` flags and tests.
    [[nodiscard]] std::vector<Migration> discover() const;

    // Currently applied schema version (max(version) in
    // schema_migrations) or 0 if the table doesn't exist yet.
    [[nodiscard]] int currentVersion() const;

private:
    Connection&           conn_;
    std::filesystem::path dir_;

    // Ensures schema_migrations exists. Idempotent — we use IF NOT EXISTS.
    void ensureMigrationsTable();

    // Apply exactly one migration in a single transaction. The version is
    // recorded *inside* the same transaction so partial schema state is
    // not possible.
    void applyOne(const Migration& m);

    // Set of versions already in schema_migrations, queried once at the
    // start of applyAll() so we don't re-query for every candidate.
    [[nodiscard]] std::vector<int> appliedVersions() const;
};

}  // namespace acc::db

-- SPDX-License-Identifier: Apache-2.0
--
-- ACC Controller — initial schema.
--
-- Purpose:
--   Create the baseline tables for the controller's SQLite database:
--     * schema_migrations  — tracks applied migration versions
--     * users              — local user accounts (auth + RBAC)
--     * sessions           — server-side session store (HttpOnly cookies)
--     * audit_log          — append-only record of state-changing actions
--     * login_attempts     — per-IP attempt log for rate-limiting
--     * instances          — ACC server instance metadata + container handles
--
--   The instances table also carries the controller's authoritative port
--   reservation table — the unique index on udp_port / tcp_port prevents
--   two instances from claiming the same host port even under concurrent
--   API calls.
--
-- IMPORTANT — append-only contract:
--   This file is *immutable* once merged. NEVER edit it in-place; the
--   Migrator records its version (1) in schema_migrations and will skip
--   re-applying. If the schema needs to change, add 0002_*.sql with
--   ALTER TABLE / new tables / etc. The migration history must replay
--   identically on a fresh DB and on an existing one — editing this file
--   silently diverges the two.
--
-- PRAGMAs (foreign_keys, journal_mode=WAL, busy_timeout) live in the
-- application (Connection.cpp) — not here — so they apply to every
-- connection, not just the migration session.

-- schema_migrations is also pre-created by the Migrator (idempotent) so
-- IF NOT EXISTS keeps this file applyable both as the first migration and
-- against a DB that already has the version-tracking table.
CREATE TABLE IF NOT EXISTS schema_migrations (
    version    INTEGER PRIMARY KEY,
    applied_at INTEGER NOT NULL
);

CREATE TABLE users (
    id            INTEGER PRIMARY KEY AUTOINCREMENT,
    username      TEXT    UNIQUE NOT NULL,
    password_hash TEXT    NOT NULL,
    role          TEXT    NOT NULL CHECK(role IN ('admin','mod','viewer')),
    totp_secret   TEXT,
    created_at    INTEGER NOT NULL,
    last_login    INTEGER
);

CREATE TABLE sessions (
    id         TEXT    PRIMARY KEY,
    user_id    INTEGER NOT NULL REFERENCES users(id) ON DELETE CASCADE,
    created_at INTEGER NOT NULL,
    expires_at INTEGER NOT NULL,
    user_agent TEXT,
    ip         TEXT
);

CREATE TABLE audit_log (
    id       INTEGER PRIMARY KEY AUTOINCREMENT,
    user_id  INTEGER REFERENCES users(id) ON DELETE SET NULL,
    action   TEXT    NOT NULL,
    resource TEXT,
    ip       TEXT,
    ts       INTEGER NOT NULL,
    details  TEXT
);

CREATE TABLE login_attempts (
    id      INTEGER PRIMARY KEY AUTOINCREMENT,
    ip      TEXT    NOT NULL,
    ts      INTEGER NOT NULL,
    success INTEGER NOT NULL
);

CREATE INDEX idx_login_attempts_ip_ts ON login_attempts(ip, ts);

CREATE TABLE instances (
    id                   TEXT    PRIMARY KEY,
    name                 TEXT    UNIQUE NOT NULL,
    container_id         TEXT,
    sidecar_container_id TEXT,
    udp_port             INTEGER NOT NULL,
    tcp_port             INTEGER NOT NULL,
    status               TEXT    NOT NULL,
    created_at           INTEGER NOT NULL,
    updated_at           INTEGER NOT NULL,
    config_dir           TEXT    NOT NULL,
    owner_user_id        INTEGER REFERENCES users(id) ON DELETE SET NULL
);

CREATE UNIQUE INDEX idx_instances_udp_port     ON instances(udp_port);
CREATE UNIQUE INDEX idx_instances_tcp_port     ON instances(tcp_port);
CREATE UNIQUE INDEX idx_instances_container_id ON instances(container_id)
    WHERE container_id IS NOT NULL;

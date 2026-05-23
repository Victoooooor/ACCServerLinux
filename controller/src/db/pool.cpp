// SPDX-License-Identifier: Apache-2.0
//
// Implementation of acc::db::ConnectionPool — see pool.hpp.

#include "db/pool.hpp"

#include <trantor/utils/Logger.h>

#include <utility>

namespace acc::db {

std::shared_ptr<ConnectionPool> ConnectionPool::create(
    std::filesystem::path dbPath, std::size_t maxIdle)
{
    // std::make_shared cannot use a private ctor without a helper struct;
    // wrap with new + shared_ptr(unique_ptr) to keep the ctor private.
    return std::shared_ptr<ConnectionPool>{
        new ConnectionPool{std::move(dbPath), maxIdle}};
}

ConnectionPool::ConnectionPool(std::filesystem::path dbPath,
                               std::size_t           maxIdle)
    : dbPath_{std::move(dbPath)}, maxIdle_{maxIdle == 0 ? 1u : maxIdle}
{
}

std::shared_ptr<Connection> ConnectionPool::acquire()
{
    std::unique_ptr<Connection> conn;
    {
        std::lock_guard lock{mu_};
        if (!idle_.empty()) {
            conn = std::move(idle_.back());
            idle_.pop_back();
        }
    }
    if (!conn) {
        // Cold path: no idle handle, open a fresh one. The PRAGMA pass in
        // Connection's ctor only runs here.
        conn = std::make_unique<Connection>(dbPath_);
    }

    // Build a shared_ptr whose deleter returns the raw to the pool. The
    // weak_ptr capture means if the pool has already been destroyed when
    // the deleter fires (process shutdown), we cleanly delete the
    // connection instead of touching a freed pool's mutex.
    auto weakSelf = std::weak_ptr<ConnectionPool>{shared_from_this()};
    return std::shared_ptr<Connection>{
        conn.release(),
        [weakSelf](Connection* raw) {
            ConnectionPool::returnConnection(raw, weakSelf);
        }};
}

void ConnectionPool::returnConnection(Connection*                     raw,
                                      std::weak_ptr<ConnectionPool>   weakSelf)
{
    std::unique_ptr<Connection> conn{raw};
    if (!conn) return;

    // Clear any dangling transaction state so the next acquirer doesn't
    // inherit it. SQLite returns an error if no tx is active — discard.
    try {
        conn->executeRaw("ROLLBACK;");
    } catch (const SqliteError&) {
        // "cannot rollback - no transaction is active" — expected on the
        // common path where the prior user committed or never began.
    } catch (const std::exception& ex) {
        // Anything else (handle in a weird state) — log + drop the conn.
        LOG_WARN << "ConnectionPool: rollback on return failed (dropping conn): "
                 << ex.what();
        return;
    }

    auto pool = weakSelf.lock();
    if (!pool) {
        // Pool's gone — conn dies with our unique_ptr.
        return;
    }
    std::lock_guard lock{pool->mu_};
    if (pool->idle_.size() < pool->maxIdle_) {
        pool->idle_.push_back(std::move(conn));
    }
    // else: pool is full; conn dies as unique_ptr unwinds.
}

std::size_t ConnectionPool::idleCount() const noexcept
{
    std::lock_guard lock{mu_};
    return idle_.size();
}

void ConnectionPool::close()
{
    std::lock_guard lock{mu_};
    idle_.clear();
}

}  // namespace acc::db

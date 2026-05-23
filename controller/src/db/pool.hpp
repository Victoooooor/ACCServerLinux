// SPDX-License-Identifier: Apache-2.0
//
// db::ConnectionPool — bounded reuse pool for sqlite3 connections.
//
// Why a pool: every HTTP handler in the controller previously did
//   std::make_shared<Connection>(dbPath)
// which opens a fresh sqlite handle and re-runs `PRAGMA journal_mode=WAL`
// + `PRAGMA foreign_keys=ON` + `PRAGMA synchronous=NORMAL`. That's a few
// hundred microseconds per request on a local filesystem — invisible at a
// few RPS, but the 12+ call sites in service.cpp + middleware show up as a
// noticeable wall-clock floor as instance count scales (perf review P4,
// 2026-05-23).
//
// Pool semantics:
//   * `acquire()` returns `std::shared_ptr<Connection>` whose deleter
//     returns the handle to the pool instead of closing it (up to the
//     configured cap). The caller's existing code keeps working unchanged
//     — the type matches what the per-call factory in main.cpp used to
//     return.
//   * Connections are NOT shared across threads. Each acquire hands out a
//     handle to ONE caller; that caller is responsible for not handing it
//     to another thread before the shared_ptr is destroyed. SQLite is
//     opened with SQLITE_OPEN_NOMUTEX (see connection.cpp) so concurrent
//     use is UB — same invariant as before.
//   * On return-to-pool, the pool runs `ROLLBACK;` (ignoring errors) so a
//     coroutine that bailed mid-transaction does not leave a BEGIN open
//     for the next acquirer. Cheap and idempotent (sqlite returns
//     "no transaction is active", which we discard).
//   * If the idle list is at the cap when a connection is returned, the
//     extra connection is destroyed rather than queued indefinitely. The
//     cap should be sized to the expected concurrent-request count.
//   * If the pool is closed before all checked-out handles return, the
//     deleter still works — those late returners are simply destroyed.

#pragma once

#include "db/connection.hpp"

#include <cstddef>
#include <filesystem>
#include <memory>
#include <mutex>
#include <vector>

namespace acc::db {

class ConnectionPool : public std::enable_shared_from_this<ConnectionPool> {
public:
    static constexpr std::size_t kDefaultMaxIdle = 8;

    // Two-stage init pattern: `create` returns a shared_ptr<ConnectionPool>
    // because the deleter we hand out needs a weak_ptr back to the pool
    // (so a returner whose pool has already shut down doesn't UAF). Plain
    // ctor returns a stack-allocatable object suitable for tests.
    static std::shared_ptr<ConnectionPool> create(std::filesystem::path dbPath,
                                                  std::size_t maxIdle = kDefaultMaxIdle);

    // Acquire a connection. Caller treats it identically to the old
    // per-request factory: dereference, use, drop. The shared_ptr's
    // deleter returns the conn to the pool.
    std::shared_ptr<Connection> acquire();

    // For tests / metrics. Reports how many idle connections are pooled.
    [[nodiscard]] std::size_t idleCount() const noexcept;

    // For tests / shutdown. Drains the idle pool. New acquires after
    // close() will still create fresh connections — close() does NOT
    // disable the pool, it only frees idle resources eagerly.
    void close();

    ConnectionPool(const ConnectionPool&)            = delete;
    ConnectionPool& operator=(const ConnectionPool&) = delete;
    ConnectionPool(ConnectionPool&&)                 = delete;
    ConnectionPool& operator=(ConnectionPool&&)      = delete;

    ~ConnectionPool() = default;

private:
    // Private ctor — clients use create() so we always own a shared_ptr to
    // pass into the deleter's weak ref.
    ConnectionPool(std::filesystem::path dbPath, std::size_t maxIdle);

    // Custom deleter for the shared_ptr<Connection> returned from acquire.
    // Holds a weak_ptr to the pool so a returner whose pool has been
    // destroyed simply closes the connection (no UAF on pool's mutex).
    static void returnConnection(Connection* raw, std::weak_ptr<ConnectionPool> weakSelf);

    const std::filesystem::path                   dbPath_;
    const std::size_t                             maxIdle_;
    mutable std::mutex                            mu_;
    std::vector<std::unique_ptr<Connection>>      idle_;
};

}  // namespace acc::db

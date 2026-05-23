// SPDX-License-Identifier: Apache-2.0

#include "db/repositories/instances_repo.hpp"

#include <sqlite3.h>

#include <algorithm>
#include <unordered_set>

namespace acc::db {

namespace {

constexpr std::string_view kSqlInsert =
    "INSERT INTO instances("
    " id, name, container_id, sidecar_container_id, udp_port, tcp_port, "
    " status, created_at, updated_at, config_dir, owner_user_id, "
    " internal_token, control_token) "
    "VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10, ?11, ?12, ?13);";

constexpr std::string_view kSqlUpdate =
    "UPDATE instances SET "
    " name = ?2, container_id = ?3, sidecar_container_id = ?4, "
    " udp_port = ?5, tcp_port = ?6, status = ?7, "
    " created_at = ?8, updated_at = ?9, config_dir = ?10, "
    " owner_user_id = ?11, internal_token = ?12, control_token = ?13 "
    "WHERE id = ?1;";

constexpr std::string_view kSqlFindById =
    "SELECT id, name, container_id, sidecar_container_id, udp_port, "
    "       tcp_port, status, created_at, updated_at, config_dir, "
    "       owner_user_id, internal_token, control_token "
    "FROM instances WHERE id = ?1;";

constexpr std::string_view kSqlFindByName =
    "SELECT id, name, container_id, sidecar_container_id, udp_port, "
    "       tcp_port, status, created_at, updated_at, config_dir, "
    "       owner_user_id, internal_token, control_token "
    "FROM instances WHERE name = ?1;";

constexpr std::string_view kSqlList =
    "SELECT id, name, container_id, sidecar_container_id, udp_port, "
    "       tcp_port, status, created_at, updated_at, config_dir, "
    "       owner_user_id, internal_token, control_token "
    "FROM instances ORDER BY created_at ASC, id ASC;";

constexpr std::string_view kSqlDelete =
    "DELETE FROM instances WHERE id = ?1;";

// Pull every (udp, tcp) pair already in the table so the allocator can
// walk a sorted set in O(N).
constexpr std::string_view kSqlAllPorts =
    "SELECT udp_port, tcp_port FROM instances;";

InstanceRow parseInstanceRow(Statement& s)
{
    InstanceRow r;
    r.id                 = s.columnText(0);
    r.name               = s.columnText(1);
    r.containerId        = s.columnOptText(2);
    r.sidecarContainerId = s.columnOptText(3);
    r.udpPort            = static_cast<int>(s.columnInt(4));
    r.tcpPort            = static_cast<int>(s.columnInt(5));
    r.status             = s.columnText(6);
    r.createdAt          = s.columnInt(7);
    r.updatedAt          = s.columnInt(8);
    r.configDir          = s.columnText(9);
    r.ownerUserId        = s.columnOptInt(10);
    r.internalToken      = s.columnOptText(11);
    r.controlToken       = s.columnOptText(12);
    return r;
}

// Bind columns 2..11 for both INSERT and UPDATE. id is bound separately
// since INSERT has it as ?1 and UPDATE puts it at the end of the WHERE.
void bindCommonColumns(Statement& s, const InstanceRow& i, int startIdx)
{
    s.bindText   (startIdx + 0, i.name);
    s.bindOptText(startIdx + 1, i.containerId);
    s.bindOptText(startIdx + 2, i.sidecarContainerId);
    s.bindInt    (startIdx + 3, i.udpPort);
    s.bindInt    (startIdx + 4, i.tcpPort);
    s.bindText   (startIdx + 5, i.status);
    s.bindInt    (startIdx + 6, i.createdAt);
    s.bindInt    (startIdx + 7, i.updatedAt);
    s.bindText   (startIdx + 8, i.configDir);
    s.bindOptInt (startIdx + 9, i.ownerUserId);
    s.bindOptText(startIdx + 10, i.internalToken);
    s.bindOptText(startIdx + 11, i.controlToken);
}

}  // namespace

void insertInstance(Connection& c, const InstanceRow& i)
{
    auto s = c.prepare(kSqlInsert);
    s.bindText(1, i.id);
    bindCommonColumns(s, i, /*startIdx=*/2);
    s.step();
}

bool updateInstance(Connection& c, const InstanceRow& i)
{
    auto s = c.prepare(kSqlUpdate);
    s.bindText(1, i.id);
    bindCommonColumns(s, i, /*startIdx=*/2);
    s.step();
    return sqlite3_changes(c.raw()) > 0;
}

std::optional<InstanceRow> findInstanceById(Connection& c, std::string_view id)
{
    auto s = c.prepare(kSqlFindById);
    s.bindText(1, id);
    if (!s.step()) return std::nullopt;
    return parseInstanceRow(s);
}

std::optional<InstanceRow> findInstanceByName(Connection& c, std::string_view name)
{
    auto s = c.prepare(kSqlFindByName);
    s.bindText(1, name);
    if (!s.step()) return std::nullopt;
    return parseInstanceRow(s);
}

std::vector<InstanceRow> listInstances(Connection& c)
{
    auto s = c.prepare(kSqlList);
    std::vector<InstanceRow> out;
    while (s.step()) {
        out.push_back(parseInstanceRow(s));
    }
    return out;
}

bool deleteInstance(Connection& c, std::string_view id)
{
    auto s = c.prepare(kSqlDelete);
    s.bindText(1, id);
    s.step();
    return sqlite3_changes(c.raw()) > 0;
}

std::optional<std::pair<int, int>> allocateNextPortPair(Connection& c,
                                                       int basePort,
                                                       int maxSlots)
{
    // Pull both port columns at once — the table is small (tens of
    // instances tops) so loading them into a set is cheaper than a query
    // per candidate slot.
    auto s = c.prepare(kSqlAllPorts);
    std::unordered_set<int> taken;
    taken.reserve(static_cast<std::size_t>(maxSlots) * 2u);
    while (s.step()) {
        taken.insert(static_cast<int>(s.columnInt(0)));
        taken.insert(static_cast<int>(s.columnInt(1)));
    }

    // Walk slot indices 0..maxSlots-1, producing the documented (base+2N,
    // base+2N+1) pair. First pair where neither port appears in `taken`
    // wins. Skipping happens transparently when a previous instance was
    // deleted out-of-order.
    for (int idx = 0; idx < maxSlots; ++idx) {
        const int udp = basePort + 2 * idx;
        const int tcp = basePort + 2 * idx + 1;
        if (taken.count(udp) == 0 && taken.count(tcp) == 0) {
            return std::pair{udp, tcp};
        }
    }
    return std::nullopt;
}

}  // namespace acc::db

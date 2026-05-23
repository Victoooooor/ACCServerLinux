// SPDX-License-Identifier: Apache-2.0
//
// Registry of per-instance event buses.
//
// One process-wide BusRegistry owns the InstanceEventBus per ACC instance.
// The WS controller asks the registry for "the bus for instance X" and gets
// either an existing shared_ptr or a freshly-minted one. The LogTailer
// publishes events into the same bus.
//
// Thread-safety: mutated rarely (one entry per instance start/stop), read
// often (every subscribe / publish goes through getOrCreate). A plain mutex
// is fine — the map is tiny (single-digit instances typically), so the lock
// contention is negligible.
//
// Lifetime: shared_ptr semantics. Even after `remove(id)` is called, any
// WS connection still holding a snapshot can finish its work safely; the
// bus is destroyed once the last reference drops.

#pragma once

#include "ws/event_bus.hpp"

#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace acc::ws {

class BusRegistry {
public:
    // Default ring capacity used for new buses. The caller can override
    // per-instance by passing a value to getOrCreate(); the default is
    // sized for "last 100 events backfill plus a generous replay window".
    static constexpr std::size_t kDefaultBusCapacity =
        InstanceEventBus::kDefaultCapacity;

    BusRegistry() = default;

    BusRegistry(const BusRegistry&)            = delete;
    BusRegistry& operator=(const BusRegistry&) = delete;
    BusRegistry(BusRegistry&&)                 = delete;
    BusRegistry& operator=(BusRegistry&&)      = delete;

    ~BusRegistry() = default;

    // Return the bus for `instanceId`, creating one if absent. Calling
    // getOrCreate with a different `capacity` for an existing id is a
    // no-op (existing bus is returned unchanged).
    [[nodiscard]] std::shared_ptr<InstanceEventBus> getOrCreate(
        std::string_view instanceId,
        std::size_t      capacity = kDefaultBusCapacity);

    // Return the existing bus or nullptr. Doesn't create on miss.
    [[nodiscard]] std::shared_ptr<InstanceEventBus> get(
        std::string_view instanceId) const;

    // Drop the registry's reference to the bus. Subscribers still holding
    // a shared_ptr keep it alive until they drop; clear() is invoked
    // first so they observe an empty buffer. Returns true iff a bus was
    // present (idempotent on miss).
    bool remove(std::string_view instanceId);

    // True iff this id has a registered bus.
    [[nodiscard]] bool contains(std::string_view instanceId) const;

    // Introspection / test surface.
    [[nodiscard]] std::size_t size() const;

    // List currently-tracked instance ids (snapshot copy).
    [[nodiscard]] std::vector<std::string> ids() const;

private:
    mutable std::mutex                                                       mu_;
    std::unordered_map<std::string, std::shared_ptr<InstanceEventBus>>       buses_;
};

}  // namespace acc::ws

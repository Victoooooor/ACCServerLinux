// SPDX-License-Identifier: Apache-2.0

#include "ws/bus_registry.hpp"

#include <utility>

namespace acc::ws {

std::shared_ptr<InstanceEventBus> BusRegistry::getOrCreate(
    std::string_view instanceId,
    std::size_t      capacity)
{
    std::lock_guard lock{mu_};
    if (auto it = buses_.find(std::string{instanceId}); it != buses_.end()) {
        return it->second;
    }
    auto bus = std::make_shared<InstanceEventBus>(capacity);
    buses_.emplace(std::string{instanceId}, bus);
    return bus;
}

std::shared_ptr<InstanceEventBus> BusRegistry::get(
    std::string_view instanceId) const
{
    std::lock_guard lock{mu_};
    if (auto it = buses_.find(std::string{instanceId}); it != buses_.end()) {
        return it->second;
    }
    return nullptr;
}

bool BusRegistry::remove(std::string_view instanceId)
{
    // Two-step: extract the entry under the lock, then clear() outside
    // the lock so a long subscriber chain doesn't stall other registry
    // ops. Subscribers still holding a shared_ptr keep it alive until
    // they drop their reference.
    std::shared_ptr<InstanceEventBus> bus;
    {
        std::lock_guard lock{mu_};
        auto it = buses_.find(std::string{instanceId});
        if (it == buses_.end()) return false;
        bus = std::move(it->second);
        buses_.erase(it);
    }
    if (bus) {
        bus->clear();
    }
    return true;
}

bool BusRegistry::contains(std::string_view instanceId) const
{
    std::lock_guard lock{mu_};
    return buses_.find(std::string{instanceId}) != buses_.end();
}

std::size_t BusRegistry::size() const
{
    std::lock_guard lock{mu_};
    return buses_.size();
}

std::vector<std::string> BusRegistry::ids() const
{
    std::lock_guard lock{mu_};
    std::vector<std::string> out;
    out.reserve(buses_.size());
    for (const auto& [k, _] : buses_) out.push_back(k);
    return out;
}

}  // namespace acc::ws

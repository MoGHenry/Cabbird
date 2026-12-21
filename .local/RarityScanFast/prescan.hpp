#pragma once

// The prescan: the whole map is read without moving the player.
//
// The outgoing position report of the controlled character is rewritten to one
// area after the other, so the server sends the object data of every area while
// the player stands still. The last report carries the real position again.
// Adapted from plugins/SpecialKiboMarkers/map_scan.cpp (AGPL-3.0-only); the
// areas are planned by the caller from the groups of the map record.

#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/profile.hpp"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace rarityscan::prescan {

struct Point { float x{}, y{}, z{}; };

enum class Phase { Idle, Running, Complete, Cancelled, MapChanged, ControlTimeout, Failed, CleanupPending };

struct Progress {
    Phase phase{};
    std::size_t done{}, total{};
    // Areas after whose report the server answer count grew.
    std::size_t answered{};
};

class Prescan final {
public:
    // The packet layout and the area radius come from the plugin profile. A
    // profile without them leaves the prescan unavailable, never guessed.
    Prescan(const cabbird::sdk::Host& host, const cabbird::sdk::Profile* profile, std::string profileError);
    ~Prescan();
    Prescan(const Prescan&) = delete;
    Prescan& operator=(const Prescan&) = delete;

    [[nodiscard]] bool Available() const noexcept;
    [[nodiscard]] const std::string& Unavailable() const noexcept;
    [[nodiscard]] float Radius() const noexcept;

    // Game domain only. False when the pass could not start; the reason is logged.
    bool Start(const cabbird::sdk::il2cpp::Context& runtime, std::vector<Point> areas) noexcept;
    // Game domain only. `answers` is a count that grows as the server sends
    // object data; an area is left once it has stopped growing.
    void Tick(const cabbird::sdk::il2cpp::Context& runtime, std::size_t answers) noexcept;
    // Game domain only. Sends the real position again and releases the hook.
    void Cancel(const cabbird::sdk::il2cpp::Context& runtime) noexcept;
    CabbirdStatusV1 Cleanup(const cabbird::sdk::il2cpp::Context& runtime) noexcept;

    [[nodiscard]] Progress Snapshot() const noexcept;
    [[nodiscard]] bool Running() const noexcept;
    // True when no hook and no managed handle is held.
    [[nodiscard]] bool Stopped() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace rarityscan::prescan

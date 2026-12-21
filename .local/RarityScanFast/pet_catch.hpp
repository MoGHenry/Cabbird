#pragma once

#include "cabbird/plugin_support/native_capture.hpp"

#include <cstdint>
#include <string>

// Capture runs only in Game callbacks. Across callbacks, Session owns GC
// handles through NativeCapture; neither a runtime table nor plugin callback
// code is retained by the game's network.
namespace rarityscan::petcatch {
using Runtime = cabbird::plugins::native::Runtime;
using Cache = cabbird::plugins::native::Cache;

struct Live final {
    std::uint64_t uuid{};
    std::int32_t entityId{}, configId{}, petId{}, specialType{};
    float x{}, y{}, z{};
};

struct State final {
    std::string stage{"idle"};
    std::string key, success, guid, uuid, error;
    bool terminal{}, retryable{};
};

bool FindNearestLive(Runtime& runtime, float x, float y, float z, float range,
                     std::int32_t wantedEntityId, std::int32_t wantedConfigId,
                     std::int32_t wantedPetId, std::int32_t wantedRarity,
                     Live& out, bool& complete);
bool IsLoading(Runtime& runtime);
std::uint32_t CurrentBall(Runtime& runtime);
std::int32_t CurrentWorld(Runtime& runtime);

class Session final {
public:
    void Begin(Runtime& runtime, const Live& live, std::int32_t world,
               std::uint32_t ball);
    State Poll(Runtime& runtime);
    void Expire();
    bool Stop(Runtime& runtime);
    [[nodiscard]] bool Owned() const noexcept { return capture_.Owned(); }
private:
    cabbird::plugins::native::NativeCapture capture_;
    std::uint64_t token_{};
    State last_;
};
}  // namespace rarityscan::petcatch

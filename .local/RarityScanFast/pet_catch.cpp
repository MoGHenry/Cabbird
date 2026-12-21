#include "pet_catch.hpp"

#include <cmath>
#include <limits>

namespace rarityscan::petcatch {
namespace native = cabbird::plugins::native;
namespace {
constexpr std::int32_t kScanLimit = 256;

Live Copy(const native::CaptureCreature& row) {
    return {row.uuid, row.entityId, row.configId, row.petId, row.specialType,
            row.position.x, row.position.y, row.position.z};
}

std::int32_t ResolveEnemyConfig(Runtime& r, std::int32_t config) {
    if (config <= 0) return 0;
    bool silent = false;
    const auto* enemyGet = r.Method("Azur.Gameplay.Table.TDEnemyTable", "GetData",
        "Azur.Gameplay.Table.TDEnemy", {"System.Int32", "System.Boolean"}, true);
    const auto* enemyId = r.Method("Azur.Gameplay.Table.TDEnemy", "get_id", "System.Int32");
    auto* enemy = r.Invoke(enemyGet, nullptr, {&config, &silent});
    if (enemy && r.Value<std::int32_t>(r.Invoke(enemyId, enemy)) == config) return config;
    auto* pack = r.Invoke(r.Method("Azur.Gameplay.Table.TDEnemyPackTable", "GetData",
        "Azur.Gameplay.Table.TDEnemyPack", {"System.Int32", "System.Boolean"}, true),
        nullptr, {&config, &silent});
    native::Require(pack && r.Value<std::int32_t>(r.Invoke(r.Method(
        "Azur.Gameplay.Table.TDEnemyPack", "get_id", "System.Int32"), pack)) == config,
        "The selected enemy configuration is unavailable");
    auto resolved = r.Value<std::int32_t>(r.Invoke(r.Method(
        "Azur.Gameplay.Table.TDEnemyPack", "get_enemyId", "System.Int32"), pack));
    enemy = resolved > 0 ? r.Invoke(enemyGet, nullptr, {&resolved, &silent}) : nullptr;
    native::Require(enemy && r.Value<std::int32_t>(r.Invoke(enemyId, enemy)) == resolved,
        "The selected enemy pack has no validated enemy configuration");
    return resolved;
}

bool Matches(Runtime& r, const native::CaptureCreature& row, std::int32_t entity,
             std::int32_t config, std::int32_t pet, std::int32_t rarity) {
    if (row.specialType != rarity || (entity > 0 && row.entityId != entity)) return false;
    if (pet > 0 && row.petId != pet) return false;
    // A supplied enemy/pack identity remains authoritative even when two enemy
    // configurations map to the same pet. Pet-only catalogue rows still work.
    if (config > 0 && ResolveEnemyConfig(r, row.configId) != config) return false;
    return entity > 0 || config > 0 || pet > 0;
}
}  // namespace

bool FindNearestLive(Runtime& r, float x, float y, float z, float range,
                     std::int32_t entity, std::int32_t config, std::int32_t pet,
                     std::int32_t rarity, Live& out, bool& complete) {
    native::Require(std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
        std::isfinite(range) && range > 0 && rarity >= 0 && rarity <= 5,
        "Capture target position or rarity is invalid");
    config = ResolveEnemyConfig(r, config);
    complete = true;
    auto nearest = static_cast<double>(range) * range;
    bool found = false;
    const auto consider = [&](native::Object* handle) {
        const auto row = native::ReadCaptureCreature(r, handle);
        if (!row || !Matches(r, *row, entity, config, pet, rarity)) return;
        const double dx = row->position.x - x, dy = row->position.y - y, dz = row->position.z - z;
        const auto distance = dx * dx + dy * dy + dz * dz;
        if (distance <= nearest) { nearest = distance; out = Copy(*row); found = true; }
    };
    if (entity > 0) {
        consider(native::CaptureHandleOf(r, entity));
        return found;
    }
    auto* list = r.Invoke(r.Method(native::kCaptureEntities, "GetAllMonsters",
        "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true));
    native::Require(list != nullptr, "Live capture targets are unavailable");
    auto* cls = r.Api().v1.il2cpp_object_get_class(list);
    const auto count = r.Value<std::int32_t>(r.Invoke(r.Method(cls, "get_Count", "System.Int32"), list));
    native::Require(count >= 0 && count <= 100000, "Live capture target count is invalid");
    complete = count <= kScanLimit;
    const auto* item = r.Method(cls, "get_Item", native::kCaptureHandle, {"System.Int32"});
    std::string firstError;
    for (std::int32_t index{}; index < count && index < kScanLimit; ++index) {
        auto* handle = r.Invoke(item, list, {&index});
        try { consider(handle); }
        catch (const std::exception& error) { if (firstError.empty()) firstError = error.what(); }
    }
    // Report a concrete metadata failure instead of quietly retrying a broken
    // reader ten times as though the chosen creature simply had not spawned.
    if (!found && !firstError.empty()) throw std::runtime_error(firstError);
    return found;
}

bool IsLoading(Runtime& r) {
    return r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.Flows.GameFlow",
        "get_inLoading", "System.Boolean", {}, true)));
}

std::uint32_t CurrentBall(Runtime& r) {
    auto* manager = native::CaptureManager(r);
    native::Require(manager != nullptr, "Capture manager is unavailable");
    auto* cls = r.Api().v1.il2cpp_object_get_class(manager);
    auto ball = r.Value<std::uint32_t>(r.Invoke(r.Method(cls,
        "GetCurrentCatchBallId", "System.UInt32"), manager));
    if (!ball) {
        if (const auto* realtime = r.TryMethod(cls, "get_RealTimeBallId", "System.UInt32"))
            ball = r.Value<std::uint32_t>(r.Invoke(realtime, manager));
    }
    native::Require(ball && ball <= INT32_MAX, "Select a capture card");
    return ball;
}

std::int32_t CurrentWorld(Runtime& r) { return native::CaptureWorldId(r); }

void Session::Begin(Runtime& r, const Live& live, std::int32_t world, std::uint32_t ball) {
    native::Require(!Owned(), "A previous capture is still finishing");
    native::Require(ball > 0, "Select a capture card");
    native::NativeCapture::Request request;
    request.token = ++token_;
    if (!request.token) request.token = ++token_;
    request.worldId = world;
    request.entityId = live.entityId;
    request.uuid = live.uuid;
    // Resolve by the already validated live entity and UUID, not a map object,
    // TDEnemyPack id or a loosely matched pet category.
    request.petId = live.petId;
    request.specialType = live.specialType;
    request.position = {live.x, live.y, live.z};
    request.radius = 25;
    request.ball = ball;  // Never reuse NativeCapture's previous prepared card.
    request.waitSeconds = 12;
    last_ = {};
    capture_.Begin(r, request);
}

State Session::Poll(Runtime& r) {
    if (!Owned()) return last_;
    const auto result = capture_.Poll(r, token_);
    using Stage = native::NativeCapture::Stage;
    State state;
    switch (result.stage) {
        case Stage::Resolving: state.stage = "travelling"; break;
        case Stage::Card: state.stage = "card"; break;
        case Stage::Pet: state.stage = "pet"; break;
        case Stage::Settlement:
        case Stage::Refund: state.stage = "over"; break;
        case Stage::Complete: state.stage = "done"; break;
        case Stage::Failed: state.stage = "failed"; break;
    }
    state.key = std::to_string(result.catchKey);
    state.success = result.success ? "true" : "false";
    state.guid = std::to_string(result.guid);
    state.uuid = std::to_string(result.target.uuid);
    state.error = result.error;
    state.terminal = result.Terminal();
    // Retry only after a definitive unsuccessful capture has settled. A timeout
    // still owns its inbox until the reply, refund or settlement is reconciled.
    state.retryable = state.terminal && !result.cancelled &&
        result.error == "capture_unsuccessful";
    if (state.retryable) { state.stage = "done"; state.error.clear(); }
    if (state.terminal) {
        native::Require(capture_.Forget(r, token_), "Capture transaction is still owned");
    }
    last_ = state;
    return state;
}

void Session::Expire() { if (Owned()) capture_.Expire(token_); }

bool Session::Stop(Runtime& r) {
    if (!Owned()) return true;
    return capture_.Stop(r);
}
}  // namespace rarityscan::petcatch

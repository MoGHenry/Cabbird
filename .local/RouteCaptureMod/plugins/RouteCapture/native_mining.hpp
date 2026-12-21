#pragma once
#include "cabbird/plugin_support/native_capture.hpp"
#include "settings.hpp"
#include <map>
#include <optional>
#include <set>
#include <vector>

// Kibo waiting-period mining, without a script runtime or another plugin.
// Selection and completion use the current map's authoritative object identity.
namespace route_capture {
class Mining final {
    using Runtime = cabbird::plugins::native::Runtime;
    using Object = cabbird::plugins::native::Object;
    using Vec3 = cabbird::plugins::native::CapturePosition;
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kMap = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr auto kService = "Azur.Gameplay.World.Service.SceneService";
    static constexpr auto kInteract = "Azur.Gameplay.World.WorldInteract.WorldInteractObject";
    struct Node { std::int32_t id{}; Vec3 position{}; };
public:
    // verified: the game had an answer for every deposit, so `found` is the real number.
    struct Next { bool scanning{}; std::optional<Vec3> position; std::size_t found{}; bool verified{}; };
    // Gone: it was mined already, or by something else.
    enum class State { Waiting, Mined, Gone };
    // `ores`: the deposits to mine, bit i = kOres[i].
    Next Advance(Runtime& r, std::int32_t city, Vec3 origin, std::uint32_t ores) {
        if (scene_ != city) { Cancel(); visited_.clear(); scene_ = city; }
        if (wanted_ != ores) { Cancel(); wanted_ = ores; }
        auto* map = Map(r);
        target_.reset();
        if (!scanning_ && candidates_.empty()) {
            auto type = r.Enum("Lens.Gameplay.Modules.Azur.EWorldObjectType", "BreakableItem");
            auto* list = r.Invoke(r.Method(kMap, "GetObjectsIdByType", "System.Collections.Generic.List<System.Int32>",
                {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"}), map, {&city, &type});
            ids_ = r.Ints(list); index_ = 0; scanning_ = true;
            asking_ = verified_ = false;
        }
        unsigned budget{};
        for (; index_ < ids_.size() && budget < 64; ++index_) {
            auto id = ids_[index_];
            // Most of the objects are no deposits; they are looked up once only.
            if (others_.contains({city, id})) continue;
            ++budget;
            if (id <= 0 || visited_.contains(id) || failed_.contains({city, id}) || !Pending(r, map, id)) continue;
            auto* row = r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmapTable", "GetData", "Azur.Gameplay.Table.TDWorldmap",
                {"System.Int32", "System.Int32"}, true), nullptr, {&id, &city});
            Vec3 position{}; std::int32_t spawner{};
            if (row && Get<std::int32_t>(r, row, "id", "System.Int32") == id &&
                Get<std::int32_t>(r, row, "cityId", "System.Int32") == city) {
                position = r.Value<Vec3>(Property(r, row, "Position", "UnityEngine.Vector3"), "UnityEngine.Vector3");
                spawner = Get<std::int32_t>(r, row, "spawnerId", "System.Int32");
            } else {
                auto* dynamic = r.Invoke(r.Method(kMap, "GetDynamicData", "Azur.Gameplay.Table.WorldMapObjCfgData",
                    {"System.Int32"}), map, {&id});
                if (!dynamic || r.Read<std::int32_t>(dynamic, "worldMapId", "System.Int32") != id ||
                    r.Read<std::int32_t>(dynamic, "mapId", "System.Int32") != city) continue;
                position = r.Value<Vec3>(r.FieldBox(dynamic, "pos", "UnityEngine.Vector3"), "UnityEngine.Vector3");
                spawner = r.Read<std::int32_t>(dynamic, "spawnerId", "System.Int32");
            }
            if (std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z) && Wanted(r, spawner))
                candidates_.push_back({id, position});
            else if (const auto ore = ores_.find(spawner); ore != ores_.end() && ore->second < 0) others_.insert({city, id});
        }
        if (index_ < ids_.size()) return {true, {}};
        if (scanning_) {
            // After a change of map the game takes a deposit it knows nothing about for one that can be mined.
            const auto now = std::chrono::steady_clock::now();
            if (!asking_) { asking_ = true; ask_at_ = now; ask_until_ = now + std::chrono::seconds(15); }
            if (now < ask_at_) return {true, {}};
            ask_at_ = now + std::chrono::milliseconds(500);
            verified_ = !Unknown(r, map);
            if (!verified_ && now < ask_until_) return {true, {}};
            std::erase_if(candidates_, [&](const Node& node) { return !Pending(r, map, node.id); });
            scanning_ = false;
        }
        const auto found = candidates_.size();
        double best = std::numeric_limits<double>::infinity();
        for (const auto& node : candidates_) {
            if (visited_.contains(node.id) || !Pending(r, map, node.id)) continue;
            const auto distance = Squared(node.position, origin);
            if (distance < best) { best = distance; target_ = node; }
        }
        if (!target_) { ids_.clear(); candidates_.clear(); return {false, {}, found, verified_}; }
        visited_.insert(target_->id); hit_at_ = {}; hit_ = false;
        return {false, target_->position, found, verified_};
    }
    State Complete(Runtime& r, std::int32_t city, Vec3 origin) {
        if (!target_ || city != scene_) { Cancel(); return State::Gone; }
        auto* map = Map(r);
        if (!Pending(r, map, target_->id)) { target_.reset(); return hit_ ? State::Mined : State::Gone; }
        const auto now = std::chrono::steady_clock::now();
        if (Squared(origin, target_->position) > 40 * 40 || now < hit_at_) return State::Waiting;
        auto* manager = r.Invoke(r.Method(kWorld, "get_InteractMgr",
            "Azur.Gameplay.World.WorldInteract.WorldInteractManager", {}, true));
        cabbird::plugins::native::Require(manager != nullptr, "World interactions are unavailable");
        const auto* get_all = r.Method("Azur.Gameplay.World.WorldInteract.WorldInteractManager", "GetAllWorldInteracts", "System.Void",
            {"System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"});
        // The game clears and fills this ref list; it does not allocate it, so a null list throws inside the game.
        Object* list = r.New(r.Api().il2cpp_class_from_type(r.Api().v1.il2cpp_method_get_param(get_all, 0)));
        r.Invoke(get_all, manager, {&list});
        r.Keep(list);
        for (auto* object : r.Items(list)) {
            auto* action = object ? r.Invoke(r.Method(kInteract, "GetAction",
                "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase"), object) : nullptr;
            if (!action || r.TypeName(action) != "Azur.Gameplay.World.WorldInteract.HitCollectionAction") continue;
            auto* host = Property(r, object, "Host", "Azur.Gameplay.World.WorldInteract.WorldInteractHost");
            auto* entity = host ? r.Invoke(r.Method("Azur.Gameplay.World.WorldInteract.WorldInteractHost", "GetWorldEntity",
                "Lens.Gameplay.Modules.BigWorld.WorldEntity"), host) : nullptr;
            const auto id = entity ? r.Value<std::int32_t>(r.Invoke(r.Method("Lens.Gameplay.Modules.BigWorld.WorldEntity",
                "GetWorldGuid", "System.Int32"), entity)) : r.Value<std::int32_t>(r.Invoke(r.Method(kInteract, "GetSID", "System.Int32"), object));
            if (id != target_->id) continue;
            auto current = id;
            auto* unit = r.Invoke(r.Method("Azur.Gameplay.World.WorldInteract.HitCollectionAction", "GetBreakableItem",
                "Azur.Gameplay.Units.World.BreakableItem", {"System.Int32"}), action, {&current});
            if (!unit) unit = r.Invoke(r.Method("Azur.Gameplay.World.WorldInteract.HitCollectionAction", "GetBreakableItemByGuid",
                "Azur.Gameplay.Units.World.BreakableItem", {"System.Int32"}), action, {&current});
            if (unit) {
                auto position = target_->position;
                r.Invoke(r.Method("Azur.Gameplay.Units.World.BreakableItem", "OnDamageToDestroy", "System.Void",
                    {"UnityEngine.Vector3"}), unit, {&position});
                hit_at_ = now + std::chrono::milliseconds(500);
                hit_ = true;
            }
            break;
        }
        return State::Waiting;
    }
    // A new stay on the map: what was mined in an earlier one may be back.
    void Begin() noexcept { visited_.clear(); }
    // The deposits are back: the ones given up on get another try.
    void Reset() noexcept { visited_.clear(); failed_.clear(); }
    // How long until the deposits are back: the game's daily refresh.
    static std::chrono::seconds UntilReset(Runtime& r) {
        const auto next = r.Value<double>(r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldFilterMarkTable",
            "GetNextDailyRefreshTime", "System.Double", {}, true)));
        const auto now = r.Value<double>(r.Invoke(r.Method("Azur.Gameplay.Core.Misc.TimeUtility",
            "get_NowServer", "System.Double", {}, true)));
        cabbird::plugins::native::Require(next > now && next - now <= 86400, "The daily refresh time is unavailable");
        return std::chrono::seconds(static_cast<std::int64_t>(next - now) + 60);
    }
    // The target was not mined in time: not tried again, also after leaving the map and coming back.
    void Fail() { if (target_) failed_.insert({scene_, target_->id}); target_.reset(); }
    // The player could not be sent to the target: Advance() gives it again.
    void Again() { if (target_) visited_.erase(target_->id); target_.reset(); }
    // The scene of the current map is loaded and its map objects can be read.
    static bool Ready(Runtime& r) {
        auto* service = r.Invoke(r.Method(kWorld, "get_service", kService, {}, true));
        if (!service || !Get<bool>(r, service, "inScene", "System.Boolean")) return false;
        auto* map = r.Ref(service, "map", kMap);
        if (!map) return false;
        const auto* prepared = r.TryMethod(kMap, "get_IsScenePrepared", "System.Boolean");
        return !prepared || r.Value<bool>(r.Invoke(prepared, map));
    }
    void Cancel() noexcept { target_.reset(); ids_.clear(); candidates_.clear(); index_ = 0; scanning_ = false; }
private:
    static double Squared(Vec3 a, Vec3 b) { const double x=a.x-b.x,y=a.y-b.y,z=a.z-b.z; return x*x+y*y+z*z; }
    static Object* Property(Runtime& r, Object* object, const char* name, const char* type) {
        return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), std::string("get_") + name, type), object);
    }
    template<class T> static T Get(Runtime& r, Object* object, const char* name, const char* type) {
        return r.Value<T>(Property(r, object, name, type), type);
    }
    static Object* Map(Runtime& r) {
        auto* service = r.Invoke(r.Method(kWorld, "get_service", kService, {}, true));
        cabbird::plugins::native::Require(service && Get<bool>(r, service, "inScene", "System.Boolean"), "World map is unavailable");
        auto* map = r.Ref(service, "map", kMap);
        cabbird::plugins::native::Require(map != nullptr, "World map is unavailable"); return map;
    }
    static bool Pending(Runtime& r, Object* map, std::int32_t id) {
        return !r.Value<bool>(r.Invoke(r.Method(kMap, "IsObjectComplete", "System.Boolean", {"System.Int32"}), map, {&id})) &&
            r.Value<bool>(r.Invoke(r.Method(kMap, "IsObjectActive", "System.Boolean", {"System.Int32"}), map, {&id}));
    }
    // Asks the server, as the big map does, about the deposits the game knows nothing about yet.
    // True while there are any.
    bool Unknown(Runtime& r, Object* map) {
        constexpr auto kServer = "Azur.Gameplay.World.Service.Map.ServerMap";
        const auto* request = r.TryMethod(kServer, "RequestObjectInfoIfNeeded", "System.Boolean", {"System.Int32"});
        auto* server = request ? r.Ref(map, "m_Server", kServer) : nullptr;
        if (!server) return true;
        bool unknown{};
        for (auto& node : candidates_) unknown |= r.Value<bool>(r.Invoke(request, server, {&node.id}));
        return unknown;
    }
    static Object* Table(Runtime& r, const char* owner, const char* type, std::int32_t id) {
        if (id <= 0) return nullptr;
        auto* row = r.Invoke(r.Method(owner, "GetData", type, {"System.Int32"}, true), nullptr, {&id});
        return row && Get<std::int32_t>(r, row, "id", "System.Int32") == id ? row : nullptr;
    }
    bool Wanted(Runtime& r, std::int32_t spawner) {
        auto found = ores_.find(spawner);
        // Kept only once the game has answered: a failed read is no answer.
        if (found == ores_.end()) found = ores_.emplace(spawner, OreOf(r, spawner)).first;
        return found->second >= 0 && (wanted_ >> found->second & 1u);
    }
    // Index into kOres (kOtherOre when not listed there), -1 when the spawner is not a pickaxe deposit.
    static int OreOf(Runtime& r, std::int32_t spawner) {
        auto* spawn = Table(r, "Azur.Gameplay.Table.TDWorldSpawnerTable", "Azur.Gameplay.Table.TDWorldSpawner", spawner);
        const auto resource = spawn ? Get<std::int32_t>(r, spawn, "resourceId", "System.Int32") : 0;
        auto* item = Table(r, "Azur.Gameplay.Table.TDWorldItemTable", "Azur.Gameplay.Table.TDWorldItem", resource);
        if (!item || !Pickaxe(r, item)) return -1;
        for (std::size_t i{}; i < kOres.size(); ++i)
            if (std::find(kOres[i].items.begin(), kOres[i].items.end(), resource) != kOres[i].items.end()) return static_cast<int>(i);
        return static_cast<int>(kOtherOre);
    }
    static bool Pickaxe(Runtime& r, Object* item) {
        auto* row = Table(r, "Azur.Gameplay.Table.TDWorldBreakableTemplateTable", "Azur.Gameplay.Table.TDWorldBreakableTemplate",
            Get<std::int32_t>(r, item, "templateId", "System.Int32"));
        if (!row) return false;
        auto tool = Get<std::int32_t>(r, row, "toolTypeID", "System.Int32");
        auto* overwrite = Table(r, "Azur.Gameplay.Table.TDWorldBreakableOverwriteTable", "Azur.Gameplay.Table.TDWorldBreakableOverwrite",
            Get<std::int32_t>(r, item, "overwriteId", "System.Int32"));
        if (overwrite) { const auto replacement = Get<std::int32_t>(r, overwrite, "toolTypeID", "System.Int32"); if (replacement) tool = replacement; }
        return tool == r.Enum("Azur.Gameplay.World.DropItems.EDropSourceToolType", "ToolPickaxe");
    }
    std::int32_t scene_{};
    std::vector<std::int32_t> ids_;
    std::vector<Node> candidates_;
    std::set<std::int32_t> visited_;
    std::set<std::pair<std::int32_t, std::int32_t>> failed_;  // map and object
    std::set<std::pair<std::int32_t, std::int32_t>> others_;  // map and object: not a deposit
    std::map<std::int32_t, int> ores_;                        // spawner -> OreOf
    std::uint32_t wanted_{kAllOres};
    std::optional<Node> target_;
    std::size_t index_{};
    bool scanning_{}, asking_{}, verified_{}, hit_{};
    std::chrono::steady_clock::time_point hit_at_{}, ask_at_{}, ask_until_{};
};
}

// Included by RouteCapture/native_route.hpp in the BossKibo build: the boss spawns as the game's map knows them.
// The catalog's boss points are the FixedEnemies objects of the map; the game tells whether their boss is there
// (killed ones wait for their respawn). The bosses of the day are the AffixBoss objects, which move every day,
// and the FixedEnemies whose spawner comes back once a day (TDWorldSpawner.spawnerReborn rule type 5).
// A boss with no kibo species (the beast 巨刺凶鸟) is missing from the catalog; it is found as a FixedEnemies
// object of the same spawner as the catalog's boss points.
class BossLive final {
    using Runtime = cabbird::plugins::native::Runtime;
    using Object = cabbird::plugins::native::Object;
    using Vec3 = cabbird::plugins::native::CapturePosition;
    static constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
    static constexpr auto kMap = "Azur.Gameplay.World.Service.Map.MapService";
    static constexpr auto kService = "Azur.Gameplay.World.Service.SceneService";
    static constexpr auto kType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
    static constexpr auto kIds = "System.Collections.Generic.List<System.Int32>";
    static constexpr int kDailyReborn = 5;  // spawnerReborn type: back once a day
    struct Fixed { std::int32_t id{}, spawner{}; Vec3 position{}; bool daily{}; };
public:
    struct Stop { Vec3 position{}; bool daily{}; };
    struct Plan { std::vector<Stop> stops; std::size_t absent{}, daily{}, extra{}; };
    // The round on `city`: the planned stops whose boss is there, the boss points the catalog lacks, then,
    // with `daily`, the bosses of the day. `known`: every boss point of the catalog on this map.
    // A stop flagged `open` has a boss of unknown species: every monster near it is a target.
    Plan Stops(Runtime& r, std::int32_t city, const std::vector<Vec3>& planned, const std::vector<Vec3>& known, bool daily, double merge) {
        auto* map = Map(r);
        if (city_ != city) Load(r, map, city);
        Plan plan;
        const auto listed = [&](Vec3 point) { return std::any_of(known.begin(), known.end(), [&](Vec3 k) { return Squared(k, point) <= 9; }); };
        std::set<std::int32_t> bosses;
        for (const auto& f : fixed_) if (f.spawner > 0 && listed(f.position)) bosses.insert(f.spawner);
        for (const auto& point : planned) {
            const auto found = std::find_if(fixed_.begin(), fixed_.end(), [&](const Fixed& f) { return Squared(f.position, point) <= 9; });
            if (found != fixed_.end() && !Present(r, map, city, found->id)) { ++plan.absent; continue; }
            plan.stops.push_back({point, false});
        }
        const auto add = [&](Vec3 point) {
            if (std::any_of(plan.stops.begin(), plan.stops.end(), [&](const Stop& s) { return Squared(s.position, point) <= merge * merge; })) return false;
            plan.stops.push_back({point, true});
            return true;
        };
        for (const auto& f : fixed_)
            if (bosses.contains(f.spawner) && !listed(f.position) && Present(r, map, city, f.id) && add(f.position)) ++plan.extra;
        if (!daily) return plan;
        // A daily boss that is a catalog point comes with the plan, or was left out of it.
        for (const auto& f : fixed_) if (f.daily && !listed(f.position) && Present(r, map, city, f.id) && add(f.position)) ++plan.daily;
        auto type = r.Enum(kType, "AffixBoss");
        auto* list = r.Invoke(r.Method(kMap, "GetObjectsIdByTypeFromRebornPos", kIds, {kType}), map, {&type});
        for (auto id : r.Ints(list)) {
            if (id <= 0 || !Present(r, map, city, id)) continue;
            auto* dynamic = r.Invoke(r.Method(kMap, "GetDynamicData", "Azur.Gameplay.Table.WorldMapObjCfgData", {"System.Int32"}), map, {&id});
            if (!dynamic || r.Read<std::int32_t>(dynamic, "mapId", "System.Int32") != city) continue;
            const auto point = r.Value<Vec3>(r.FieldBox(dynamic, "pos", "UnityEngine.Vector3"), "UnityEngine.Vector3");
            if (Finite(point) && (point.x != 0 || point.y != 0 || point.z != 0) && add(point)) ++plan.daily;
        }
        return plan;
    }
private:
    static double Squared(Vec3 a, Vec3 b) { const double x = a.x - b.x, y = a.y - b.y, z = a.z - b.z; return x * x + y * y + z * z; }
    static bool Finite(Vec3 p) { return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z); }
    static Object* Property(Runtime& r, Object* object, const char* name, const char* type) {
        return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), std::string("get_") + name, type), object);
    }
    template <class T> static T Get(Runtime& r, Object* object, const char* name, const char* type) {
        return r.Value<T>(Property(r, object, name, type), type);
    }
    static Object* Map(Runtime& r) {
        auto* service = r.Invoke(r.Method(kWorld, "get_service", kService, {}, true));
        cabbird::plugins::native::Require(service && Get<bool>(r, service, "inScene", "System.Boolean"), "World map is unavailable");
        auto* map = r.Ref(service, "map", kMap);
        cabbird::plugins::native::Require(map != nullptr, "World map is unavailable");
        return map;
    }
    // The object's monster is up: not beaten since its last respawn.
    static bool Present(Runtime& r, Object* map, std::int32_t city, std::int32_t id) {
        return !r.Value<bool>(r.Invoke(r.Method(kMap, "IsObjectComplete", "System.Boolean", {"System.Int32"}), map, {&id})) &&
            r.Value<bool>(r.Invoke(r.Method(kMap, "IsDynamicObjectActive", "System.Boolean", {"System.Int32", "System.Int32"}), map, {&city, &id}));
    }
    // The FixedEnemies of the map, read once per map: their places are static table data.
    void Load(Runtime& r, Object* map, std::int32_t city) {
        fixed_.clear();
        city_ = -1;  // set once the whole list is read: a failure in between reads it again
        auto type = r.Enum(kType, "FixedEnemies");
        auto* list = r.Invoke(r.Method(kMap, "GetObjectsIdByType", kIds, {"System.Int32", kType}), map, {&city, &type});
        for (auto id : r.Ints(list)) {
            auto* row = r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldmapTable", "GetData", "Azur.Gameplay.Table.TDWorldmap",
                {"System.Int32", "System.Int32"}, true), nullptr, {&id, &city});
            if (!row || Get<std::int32_t>(r, row, "id", "System.Int32") != id || Get<std::int32_t>(r, row, "cityId", "System.Int32") != city) continue;
            const auto point = r.Value<Vec3>(Property(r, row, "Position", "UnityEngine.Vector3"), "UnityEngine.Vector3");
            if (!Finite(point)) continue;
            const auto spawner = Get<std::int32_t>(r, row, "spawnerId", "System.Int32");
            fixed_.push_back({id, spawner, point, Daily(r, spawner)});
        }
        city_ = city;
    }
    // Cached only once read: a failed read is tried again with the next round.
    bool Daily(Runtime& r, std::int32_t spawner) {
        if (spawner <= 0) return false;
        if (const auto found = daily_.find(spawner); found != daily_.end()) return found->second;
        auto* row = r.Invoke(r.Method("Azur.Gameplay.Table.TDWorldSpawnerTable", "GetData", "Azur.Gameplay.Table.TDWorldSpawner",
            {"System.Int32"}, true), nullptr, {&spawner});
        bool daily{};
        if (row && Get<std::int32_t>(r, row, "id", "System.Int32") == spawner) {
            auto* reborn = Property(r, row, "spawnerReborn", "@ref");  // List<int>: the rule type first, "5|1|4"
            const auto rule = reborn ? r.Ints(reborn) : std::vector<std::int32_t>{};
            daily = !rule.empty() && rule.front() == kDailyReborn;
        }
        return daily_[spawner] = daily;
    }
    std::int32_t city_{-1};
    std::vector<Fixed> fixed_;
    std::map<std::int32_t, bool> daily_;
};

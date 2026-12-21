// Plugin origin: CarolBicsi.
// Source: https://github.com/CarolBcsi/Cabbird/tree/37642c8
// Behavior and interface restored from Cabbird commit 34dee29.
// RarityScan -- 只扫描指定稀有度的收集物，并给出单点传送。
//
// Derived from the Cabbird Collectibles plugin (AGPL-3.0-only, CabbirdAP/Cabbird).
// The catalogue and map-walk mechanics are reimplemented here without the
// Collectibles profile, without the reward-receipt hook and without any
// collection interaction: this plugin READS the game and MOVES the player.
//
// Why a separate plugin: Collectibles resolves a map object to a catalogue row
// through the object's spawner id, and a spawner may carry several catalogue
// rows. Collectibles refuses to guess in that case and drops the label, so every
// such target shows up as the generic "catalog collectible" row. This plugin
// keeps the candidate set, matches the rarity keywords against the localized
// category name and the localized item name, and only then keeps the target.

#include "cabbird/sdk/plugin.h"
#include "pet_catch.hpp"
#include "prescan.hpp"
#include "sweep_route.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/cpp.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/plugin_state.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/ui_resources.h"
#include "cabbird/sdk/services/unity.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace {
using namespace cabbird::sdk;
class Runtime final : public il2cpp::Context {
public:
    explicit Runtime(const CabbirdIl2CppApiV2& api) : il2cpp::Context(api.v1), extended_(api) {}
    const CabbirdIl2CppApiV2& Extended() const noexcept { return extended_; }
private:
    const CabbirdIl2CppApiV2& extended_;
};
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Field = CabbirdFieldInfoV1;
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;

struct Vector3 {
    float x{}, y{}, z{};
    bool operator==(const Vector3&) const = default;
};

// The layout of the game's monster create record.
//
// The record is a value type, so its fields sit one after the other behind
// the box of the record. The offsets are compatibility data: they live in
// the plugin profile and are read from there, and they are never written
// here. A layout that does not fit the record is not used: the scan then
// says why instead of reading the wrong bytes.
struct RecordLayout {
    // The size of the record in bytes.
    std::uint32_t size{};
    // The offset of the id of the kind.
    std::uint32_t configId{};
    // The offset of the place.
    std::uint32_t position{};
    // The offset of the rarity the monster was created with.
    std::uint32_t specialTypeParam{};
    // The offset of the colour of that rarity.
    std::uint32_t specialColorParam{};
    // The offset of the id of the star colour.
    std::uint32_t colorfulId{};
    // Whether the layout is usable.
    bool valid{};
};

const void* RecordStorage(const Runtime& runtime, const Method* method, Object* boxed,
                          const RecordLayout& layout) {
    if (!layout.valid || !method || !boxed) return nullptr;
    const auto& api = runtime.Extended();
    auto* actual = api.v1.il2cpp_object_get_class(boxed);
    const auto* declared = api.v1.il2cpp_method_get_return_type(method);
    std::uint32_t alignment{};
    if (!actual || !declared || !api.il2cpp_class_is_valuetype(actual) ||
        api.il2cpp_class_from_type(declared) != actual ||
        api.il2cpp_class_value_size(actual, &alignment) < static_cast<std::int32_t>(layout.size)) return nullptr;
    return api.v1.il2cpp_object_unbox(boxed);
}

// Reads the layout of the create record out of the profile and checks that
// the fields fit inside the record and do not overlap.
bool ReadRecordLayout(const cabbird::sdk::Profile& profile, RecordLayout& layout) {
    RecordLayout read;
    read.size = profile.Value("createMonsterDataSize", 4096, 4);
    if (read.size < 16 || read.size > 4096) return false;
    read.configId = profile.Value("configID", read.size - 4, 4);
    read.position = profile.Value("position", read.size - 12, 4);
    read.specialTypeParam = profile.Value("specialTypeParam", read.size - 4, 4);
    read.specialColorParam = profile.Value("specialColorParam", read.size - 4, 4);
    read.colorfulId = profile.Value("colorfulId", read.size - 4, 4);
    const std::array<std::pair<std::uint32_t, std::uint32_t>, 5> fields{{
        {read.configId, 4}, {read.position, 12}, {read.specialTypeParam, 4},
        {read.specialColorParam, 4}, {read.colorfulId, 4}}};
    for (std::size_t index = 0; index < fields.size(); ++index) {
        const auto [offset, width] = fields[index];
        if (offset + width > read.size) return false;
        for (std::size_t other = 0; other < index; ++other) {
            const auto [otherOffset, otherWidth] = fields[other];
            if (offset < otherOffset + otherWidth && otherOffset < offset + width) return false;
        }
    }
    read.valid = true;
    layout = read;
    return true;
}

constexpr auto kConfig = "settings";
constexpr auto kDefaultKeywords = "\xe6\x98\x9f\xe5\xbd\xa9,\xe5\xbc\x82\xe8\x89\xb2,\xe9\x97\xaa\xe5\x85\x89,\xe5\xa5\x87\xe6\xb3\xa2"; // 星彩,异色,闪光,奇波
constexpr auto kSchema = R"({"type":"object","required":["keywords"],"additionalProperties":false,"properties":{"keywords":{"type":"string","minLength":1,"maxLength":255},"page":{"type":"integer","minimum":0,"maximum":1000000},"collectibles":{"type":"integer","minimum":0,"maximum":1},"categories":{"type":"array","items":{"type":"integer","minimum":0,"maximum":5},"maxItems":16},"showTaken":{"type":"integer","minimum":0,"maximum":1},"nameFilter":{"type":"string","maxLength":128},"currentMapOnly":{"type":"integer","minimum":0,"maximum":1},"showOtherMaps":{"type":"integer","minimum":0,"maximum":1},"states":{"type":"array","items":{"type":"string","maxLength":64},"maxItems":8},"sources":{"type":"array","items":{"type":"string","maxLength":64},"maxItems":8},"maps":{"type":"array","items":{"type":"integer","minimum":0,"maximum":999},"maxItems":8},"progress":{"type":"array","items":{"type":"integer","minimum":0,"maximum":2},"maxItems":3},"preferUnowned":{"type":"integer","minimum":0,"maximum":1},"scanKey":{"type":"integer","minimum":0,"maximum":255},"prescan":{"type":"integer","minimum":0,"maximum":1}}})";

// EMonsterSpecialType has six values. The filter offers one category each.
constexpr std::int32_t kRarityCount = 6;
constexpr std::uint32_t kSweepPollFrames = 10;
// The radius one stop of the sweep covers. The game loads the creatures within
// about thirty-five metres of the player; the rest is margin.
constexpr double kSweepCoverMetres = 30.0;

CabbirdStatusV1 Status(std::uint32_t code) { return {code, 0, {nullptr, 0}}; }

CabbirdStatusV1 ReleaseOwnedHandle(const CabbirdIl2CppServiceV2* service,
                                  CabbirdIl2CppGCHandleV1& handle) {
    if (!handle) return Ok();
    if (!service || !service->release_handles) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    const auto status = service->release_handles(service->user, &handle, 1);
    if (Succeeded(status)) handle = nullptr;
    return status;
}

// ---------------------------------------------------------------------------
// Managed shapes
// ---------------------------------------------------------------------------

constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kScene = "Azur.Gameplay.World.Service.SceneService";
constexpr auto kMapService = "Azur.Gameplay.World.Service.Map.MapService";
constexpr auto kLocalMap = "Azur.Gameplay.World.Service.Map.LocalMap";
constexpr auto kServerMap = "Azur.Gameplay.World.Service.Map.ServerMap";
constexpr auto kMapManager = "Azur.Gameplay.World.WorldMapMgr";
constexpr auto kObjectType = "Lens.Gameplay.Modules.Azur.EWorldObjectType";
constexpr auto kLangString = "Lens.Gameplay.Modules.BigWorld.Config.LangString";
constexpr auto kList = "System.Collections.Generic.List<System.Int32>";
constexpr auto kMonsterList = "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr auto kEntityType = "Lens.Gameplay.Modules.BigWorld.Entity";
// The time the player is given to arrive at the place of a row, for the game
// needs a moment to travel and to load the area the pet stands in.
constexpr ULONGLONG kCatchTravelMs = 800;

// How long the answer of the server is waited for, in milliseconds.
constexpr ULONGLONG kCatchAnswerMs = 20000;

// How many times a catch is tried at the place of a row before the plugin
// gives up. A try that finds the pet asks the server for a catch, and one
// that finds no pet asks for nothing; both are counted, so a pet that never
// stands at the place of its row does not keep the player there.
constexpr std::uint32_t kCatchTries = 10;

// How long the plugin waits before it tries a catch again, in milliseconds.
constexpr ULONGLONG kCatchRetryMs = 1000;

// How far from where the player stands the pet of the row is looked for, in
// metres. The player is sent onto the pet before it is asked for, so the pet
// does not have to be within the reach of a catch to be found.
constexpr float kCatchLookMetres = 35.0f;

// How far from the pet the player may stand without being sent onto it again,
// in metres.
constexpr double kCatchOnPetMetres = 2.0;

// How long the row of a place whose pet is not there is hidden. The game fills
// a place again ten minutes after its pet is taken, so the row comes back with
// the pet and no place is lost for good.
constexpr ULONGLONG kEmptyHideMs = 10ull * 60ull * 1000ull;
constexpr ULONGLONG kBossHideMs = 60ull * 1000ull;

constexpr auto kSpecialType = "Lens.Gameplay.Modules.BigWorld.EMonsterSpecialType";
std::string SpawnDay(std::uint32_t resetHour, std::uint32_t utcOffsetMinutes) {
    using namespace std::chrono;
    SYSTEMTIME time{};
    ::GetSystemTime(&time);
    const auto utcDate = year{time.wYear} / month{time.wMonth} / day{time.wDay};
    const auto serverTime = sys_days{utcDate} + hours{time.wHour} + minutes{time.wMinute} +
        minutes{utcOffsetMinutes};
    auto date = year_month_day{floor<days>(serverTime)};
    const auto serverHour = duration_cast<hours>(serverTime - floor<days>(serverTime)).count();
    if (static_cast<std::uint32_t>(serverHour) < resetHour) date = sys_days{date} - days{1};
    char buffer[16]{};
    std::snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u",
        static_cast<int>(date.year()), static_cast<unsigned>(date.month()),
        static_cast<unsigned>(date.day()));
    return buffer;
}

// The build of this plugin.
//
// The plugin is mapped into the game by hand and it is not taken out again,
// so a new file on the disk is not a new plugin in the game: the plugin has
// to be restarted before the change shows. The stamp says which build is
// running, so that "the change is not there" can be told from "the change
// does not work".
#define RARITYSCAN_BUILD __DATE__ " " __TIME__

// The assembly the game keeps the creatures of the world in.
constexpr auto kAssembly = "Assembly-CSharp.dll";
constexpr auto kBigWorld = "Lens.Gameplay.Modules.BigWorld";
// The class of the data of a monster of the world.
constexpr auto kMonsterDataName = "Lens.Gameplay.Modules.BigWorld.MonsterData";

// Object-type enum members, as they appear in the game's metadata. The whole
// enum is walked because the pet kinds are not known ahead of time: the sync
// data of a map object tells whether it is a pet group at all.
inline const char* const kKindCandidates[] = {
    "None", "Npc", "NpcKiBo", "Item", "Environment", "BreakableItem", "PuzzleItem",
    "RepairItem", "VehicleItem", "PlatformItem", "MoveVehicleItem", "PuzzleChestItem",
    "RepairVehicleItem", "TransferPointSmall", "TransferPointSecondary", "TransferMargin",
    "STP", "Chest", "KiboEgg", "ChestWooden", "ChestSilver", "ChestIron", "ChestGold",
    "PlayableBreakableItem", "Oculus", "FixedEnemies", "RandomEnemies", "ChestEnemies",
    "AffixBoss", "CollisionAirWall", "CommonAirWall", "LocalWeatherTrigger", "AreaBuffTrigger",
    "DungeonBgmPlayer", "AudioTriggerArea", "AreaTrigger", "AutoTrigger", "AreaTriggerWorldMap",
    "Playable", "EMP", "PopperPartySkillCard", "PopperPartyBow", "PopperPartyRotatingFan",
    "PopperPartySpringPunch", "PopperPartyUpdraft", "PopperPartySpeedFlower", "PopperPartySpeedEffect",
    "PopperPartyVoltDoll", "PopperPartyStunEffect", "PopperPartyLavaArmadillo",
    "PopperPartyWildBoarBoss", "BounceItem", "PetPuzzleAttrItem", "PetPuzzleTalkItem", "Wumi",
    "GuideNavigator", "HomeTypeStart", "HomeBarrier", "HomeTerrain", "HomePet", "HomeStrollRole",
    "HomeDormRole", "HomeDormFurniture", "SystemTypeStart", "SuYaDungeonEntry", "WorkingPoint",
    "DungeonTransfer", "DungeonRewardPoint", "DungeonFallBox", "DungeonMonitorPoint",
    "StochasticTaskArea", "WeeklyBossEntrance", "FishingPoint", "WildBuffPoint", "NestCoopPoint",
    "KiboArea", "ActiveDoor", "RebornDoor",
};


enum class Call : std::size_t {
    World, WorldId, Scene, MapManager, Prepared, Objects, Position, Completion,
    MapRow, MapSpawner, MapPosition, MapExpandId, CollectId, CollectType, CollectName, CollectSpawners,
    CategoryId, CategoryName, CategoryShow, LangValue, TableReady, ServerData, GroupAppearance,
    // The creatures that are alive right now.
    AllMonsters, AllAliveEntity, HandleEntity, HandleValid, DataPosition, SpecialType,
    MonsterConfig, EnemyPetId, ColorfulId, SpecialParam, NotCanBeCatch,
    BelongUnit, UnitConfigId,
    Count
};

struct Shape {
    const char* namespaze;
    const char* klass;
    const char* method;
    const char* result;
    bool isStatic{};
    std::initializer_list<const char*> parameters;
};

// The three distances the game keeps for the area of interest.
struct AoiRanges final {
    std::int32_t visible{};      // the whole area of interest
    std::int32_t enemyVisible{}; // from where on an enemy is drawn in full
    std::int32_t enemyHidden{};  // from where on an enemy is not drawn at all
};

AoiRanges AoiRangeOf(const Runtime& runtime);

inline const Shape kShapes[] = {
    {"Lens.Gameplay.Modules.Azur", "AzurWorld", "get_Instance", kWorld, true, {}},
    {"Lens.Gameplay.Modules.Azur", "AzurWorld", "get_CurWorldId", "System.Int32", false, {}},
    {"Lens.Gameplay.Modules.Azur", "AzurWorld", "get_service", kScene, true, {}},
    {"Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldMapMgr", kMapManager, true, {}},
    {"Azur.Gameplay.World.Service.Map", "MapService", "get_IsScenePrepared", "System.Boolean", false, {}},
    {"Azur.Gameplay.World.Service.Map", "LocalMap", "GetObjectsIdByType", kList, false, {kObjectType}},
    {"Azur.Gameplay.World", "WorldMapMgr", "GetWorldMapCreatePos", "System.Boolean", false, {"System.Int32", "UnityEngine.Vector3&"}},
    {"Azur.Gameplay.World.Service.Map", "ServerMap", "GetObjectServerCompleteState", "Azur.Gameplay.World.Service.Map.EObjectServerCompleteState", false, {"System.Int32"}},
    {"Azur.Gameplay.Table", "TDWorldmapTable", "GetData", "Azur.Gameplay.Table.TDWorldmap", true, {"System.Int32", "System.Int32"}},
    {"Azur.Gameplay.Table", "TDWorldmap", "get_spawnerId", "System.Int32", false, {}},
    // The position the static map table holds for the object. It is the spot
    // the big map puts its icon on.
    {"Azur.Gameplay.Table", "TDWorldmap", "get_Position", "UnityEngine.Vector3", false, {}},
    // The id of the group's configuration, which names the pets in it.
    {"Azur.Gameplay.Table", "TDWorldmap", "get_expandId", "System.Int32", false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollecting", "get_id", "System.Int32", false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollecting", "get_type", "System.Int32", false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollecting", "get_name", kLangString, false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollecting", "get_spawnerId", kList, false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollectingType", "get_id", "System.Int32", false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollectingType", "get_name", kLangString, false, {}},
    {"Azur.Gameplay.Table", "TDWorldCollectingType", "get_show", "System.Int32", false, {}},
    {"Lens.Gameplay.Modules.BigWorld.Config", "LangString", "get_value", "System.String", false, {}},
    {"Azur.Gameplay.Core.Table", "TableMgr", "TableLoadReady", "System.Boolean", true, {}},
    // The server-authoritative state of one map object. The rarity roll of a
    // wild pet lives in the sync data this returns.
    {"Azur.Gameplay.World.Service.Map", "MapService", "GetServerData",
        "Azur.Gameplay.World.Service.Map.ObjectServerData", false, {"System.Int32"}},
    // The rare appearance of an enemy group. The game looks it up in its
    // tables, so it also answers for a group that is not in the world.
    {"Lens.Gameplay.Modules.BigWorld", "EnemyCustomizationUtility",
     "GetGroupCustomAppearanceData", "System.Boolean", true,
     {"System.Int32", "Lens.Gameplay.Modules.BigWorld.EnemyGroupCustomAppearanceData&"}},
    // The creatures that stand in the world right now. The game keeps them
    // itself, so this is the list of what is alive around the player.
    {"Lens.Gameplay.Modules.BigWorld", "EntityManager", "GetAllMonsters", kMonsterList, true, {}},
    // The creatures that are alive. The other list holds the ones that are
    // gone as well, and their data is not there any more.
    {"Lens.Gameplay.Modules.BigWorld", "EntityManager", "GetAllAliveEntity", kMonsterList, true, {}},
    {"Lens.Gameplay.Modules.BigWorld", "EntityHandle", "get_entity", kEntityType, false, {}},
    {"Lens.Gameplay.Modules.BigWorld", "EntityHandle", "IsValid", "System.Boolean", false, {}},
    // The place a creature stands, and the rarity of the individual, which
    // the game holds on the creature itself.
    {"Lens.Gameplay.Modules.BigWorld", "BaseData", "GetPosition", "UnityEngine.Vector3", false, {}},
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "get_SpecialTypeParam", kSpecialType, false, {}},
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "get_config", "Azur.Gameplay.Table.TDEnemy", false, {}},
    {"Azur.Gameplay.Table", "TDEnemy", "get_petId", "System.Int32", false, {}},
    // The other two words the game has for the form of a monster.
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "get_ColorfulId", "System.Int32", false, {}},
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "get_SpecialParam", "System.Int32", false, {}},
    // The game says of a monster that cannot be caught as a pet.
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "NotCanBePetcatchType", "System.Boolean", false, {}},
    // The unit the monster stands on. The unit knows the row of the table the
    // monster is in, and the tables of the game name the pets.
    {"Lens.Gameplay.Modules.BigWorld", "MonsterData", "get_BelongUnit",
     "Lens.Gameplay.Modules.Azur.EnemyUnit", false, {}},
    {"Lens.Gameplay.Modules.Azur", "EnemyUnit", "GetConfigId", "System.Int32", false, {}},
};
static_assert(std::size(kShapes) == static_cast<std::size_t>(Call::Count));

// ---------------------------------------------------------------------------
// IL2CPP helpers
// ---------------------------------------------------------------------------

inline bool Invoke(const Runtime& runtime, const Method* method, Object* object, void** args, Object*& result) {
    return runtime.Invoke(method, object, args, &result);
}

template <class T>
bool Value(const Runtime& runtime, const Method* method, Object* object, void** args, T& value) {
    static_assert(!std::is_pointer_v<T> && std::is_trivially_copyable_v<T>);
    Object* result{};
    if (!Invoke(runtime, method, object, args, result) || !result) return false;
    const auto& api = runtime.Extended();
    auto* cls = api.v1.il2cpp_object_get_class(result);
    std::uint32_t alignment{};
    if (!cls || !api.il2cpp_class_is_valuetype(cls) ||
        api.il2cpp_class_value_size(cls, &alignment) != sizeof(T)) return false;
    const auto* storage = runtime.Functions().il2cpp_object_unbox(result);
    if (!storage) return false;
    std::memcpy(&value, storage, sizeof(value));
    return true;
}

inline const Method* Member(const Runtime& runtime, Object* object, const char* name,
    std::initializer_list<const char*> parameters, std::string_view result = {}) {
    if (!object) return nullptr;
    const auto* method = runtime.FindMethodBySignature(runtime.Functions().il2cpp_object_get_class(object), name, parameters);
    if (!method) return nullptr;
    if (!result.empty() && runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) != result) return nullptr;
    std::uint32_t implementation{};
    return (runtime.Functions().il2cpp_method_get_flags(method, &implementation) & 0x10u) == 0 ? method : nullptr;
}

inline bool StructInvoke(const Runtime& runtime, const Method* method, Object* boxed, Object*& output) {
    auto* receiver = boxed ? runtime.Functions().il2cpp_object_unbox(boxed) : nullptr;
    return receiver && Invoke(runtime, method, reinterpret_cast<Object*>(receiver), nullptr, output);
}

// A field of an object by name, checked before it is read.
//
// The game writes as many bytes into the buffer as the field holds, so a
// field that is found by its name alone is only safe while its type is the
// one the buffer was made for. The name of the type is therefore part of
// the lookup, and so is the static flag: a field of another type, or a
// static one read out of an object, is a field that is not there. The names
// of the types are the ones the game's metadata gives them.
const Field* CheckedField(const Runtime& runtime, Object* object, const char* name, std::string_view type) {
    if (!object) return nullptr;
    const auto& api = runtime.Functions();
    auto* field = const_cast<Field*>(runtime.FindField(api.il2cpp_object_get_class(object), name));
    if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != type ||
        (api.il2cpp_field_get_flags(field) & 0x10u)) return nullptr;
    return field;
}

// Reads a field of an object into a value of the type the field was checked against.
template <class T>
bool ReadField(const Runtime& runtime, Object* object, const char* name, std::string_view type, T& out) {
    auto* field = CheckedField(runtime, object, name, type);
    if (!field) return false;
    runtime.Functions().il2cpp_field_get_value(object, const_cast<Field*>(field), &out);
    return true;
}

// A field that holds a reference, by its name.
//
// The data of an entity is a field of a generic class, and the runtime
// knows it under the type it was given, which is not the type the field was
// declared with. The name of the type is therefore not compared here: the
// value is checked by its own class where it is used.
inline bool ReadReference(const Runtime& runtime, Object* object, const char* name, Object*& out) {
    if (!object) return false;
    const auto& api = runtime.Functions();
    auto* field = const_cast<Field*>(runtime.FindField(api.il2cpp_object_get_class(object), name));
    if (!field || (api.il2cpp_field_get_flags(field) & 0x10u)) return false;
    api.il2cpp_field_get_value(object, field, &out);
    return true;
}

// The same for a static field of a class: the field has to be static here.
template <class T>
bool ReadStaticField(const Runtime& runtime, Class* klass, const char* name, std::string_view type, T& out) {
    if (!klass) return false;
    const auto& api = runtime.Functions();
    auto* field = const_cast<Field*>(runtime.FindField(klass, name));
    if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != type ||
        (api.il2cpp_field_get_flags(field) & 0x10u) == 0) return false;
    api.il2cpp_field_static_get_value(field, &out);
    return true;
}

template <class T>
bool StructValue(const Runtime& runtime, const Method* method, Object* boxed, T& output) {
    auto* receiver = boxed ? runtime.Functions().il2cpp_object_unbox(boxed) : nullptr;
    return receiver && Value(runtime, method, reinterpret_cast<Object*>(receiver), nullptr, output);
}

class Root final {
public:
    Root(const Runtime& runtime, Object* object)
        : api_(runtime.Functions()), handle_(object ? api_.il2cpp_gchandle_new(object, false) : nullptr) {}
    ~Root() { if (handle_) api_.il2cpp_gchandle_free(handle_); }
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    Object* get() const { return handle_ ? api_.il2cpp_gchandle_get_target(handle_) : nullptr; }
private:
    const CabbirdIl2CppApiV1& api_;
    CabbirdIl2CppGCHandleV1 handle_{};
};

// The API table is borrowed from the host for one game callback. Every entry
// this plugin calls is checked once, before the callback walks any object.
bool ApiUsable(const CabbirdIl2CppApiV1* api) {
    return api && api->struct_size >= sizeof(CabbirdIl2CppApiV1) && api->api_version == 1 &&
        api->il2cpp_domain_get && api->il2cpp_domain_get_assemblies &&
        api->il2cpp_assembly_get_image && api->il2cpp_image_get_name &&
        api->il2cpp_class_from_name && api->il2cpp_class_get_parent &&
        api->il2cpp_class_get_type && api->il2cpp_class_get_field_from_name &&
        api->il2cpp_class_get_method_from_name && api->il2cpp_class_is_assignable_from &&
        api->il2cpp_field_get_type && api->il2cpp_field_get_value &&
        api->il2cpp_method_get_param && api->il2cpp_type_get_name &&
        api->il2cpp_type_get_object && api->il2cpp_object_get_class &&
        api->il2cpp_runtime_invoke && api->il2cpp_object_unbox &&
        api->il2cpp_string_new && api->il2cpp_string_length &&
        api->il2cpp_string_chars && api->il2cpp_array_length &&
        api->il2cpp_array_object_header_size && api->il2cpp_gchandle_new &&
        api->il2cpp_gchandle_get_target && api->il2cpp_gchandle_free &&
        api->il2cpp_free && api->il2cpp_class_get_methods &&
        api->il2cpp_method_get_name && api->il2cpp_method_get_param_count &&
        api->il2cpp_field_static_get_value && api->il2cpp_field_get_flags &&
        api->il2cpp_method_get_return_type && api->il2cpp_method_get_flags;
}

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------

struct Settings {
    std::string keywords{kDefaultKeywords};
    std::uint32_t page{};
    // The collectible catalogue is a second, independent scan. It is off by
    // default: the pet rarity scan does not need it, and it is the expensive one.
    int collectibles{0};
    // Enabled rarity categories (EMonsterSpecialType values). Empty means
    // "every category", the same convention the Collectibles plugin uses.
    std::vector<std::int32_t> categories;
    // The pets the server has marked as taken are hidden by default: a pet
    // that was caught is not something to walk to again.
    int showTaken{0};
    // Only the pets of the map the player is standing in. The other maps have
    // their own coordinates, so their pets cannot be walked to from here.
    int currentMapOnly{1};
    // Show the pets of the other maps as well. Their coordinates are right,
    // so they can be walked to as well. This is off by default: the list is
    // about the map the player is standing in.
    int showOtherMaps{0};
    // The pets the player does not have yet are shown first, by their
    // number, so the ones that are missing can be looked for one after the
    // other.
    int preferUnowned{1};
    // The values of a column the list is cut down to. A column whose list is
    // empty shows every value of it, which is the same convention the
    // categories use: a value that is not in the list is left out.
    std::vector<std::string> states;
    std::vector<std::string> sources;
    std::vector<std::int32_t> maps;
    // The progress of a kind: zero for the ones that were never caught, one
    // for the ones that were caught but not enough, and two for the ones that
    // are done.
    std::vector<std::int32_t> progress;
    // A search over the pet names. Empty means every pet is listed.
    std::string nameFilter;
    // The key that starts a scan without the window being open. Zero means
    // that no key is bound.
    std::uint32_t scanKey{};
    // The whole-map sweep reads the map in place first, without moving the
    // player, and walks only to the groups that prescan left unread.
    int prescan{1};
    bool operator==(const Settings&) const = default;
};

void to_json(Json& j, const Settings& s) {
    j = {{"keywords", s.keywords}, {"page", s.page}, {"collectibles", s.collectibles},
        {"categories", s.categories},
        {"showTaken", s.showTaken}, {"nameFilter", s.nameFilter},
        {"currentMapOnly", s.currentMapOnly}, {"showOtherMaps", s.showOtherMaps},
        {"states", s.states}, {"sources", s.sources},
        {"maps", s.maps}, {"progress", s.progress},
        {"preferUnowned", s.preferUnowned}, {"scanKey", s.scanKey},
        {"prescan", s.prescan},
};
}
void from_json(const Json& j, Settings& s) {
    s.keywords = j.value("keywords", std::string(kDefaultKeywords));
    s.page = j.value("page", 0u);
    s.collectibles = j.value("collectibles", 0);
    s.showTaken = j.value("showTaken", 0);
    s.nameFilter = j.value("nameFilter", std::string());
    s.currentMapOnly = j.value("currentMapOnly", 1);
    s.states = j.value("states", std::vector<std::string>{});
    s.sources = j.value("sources", std::vector<std::string>{});
    s.maps = j.value("maps", std::vector<std::int32_t>{});
    s.progress = j.value("progress", std::vector<std::int32_t>{});
    // The pets of the other maps are not shown by default.
    s.showOtherMaps = j.value("showOtherMaps", 0);
    s.preferUnowned = j.value("preferUnowned", 1);
    s.scanKey = j.value("scanKey", 0u);
    s.prescan = j.value("prescan", 1);
    s.categories.clear();
    if (const auto found = j.find("categories"); found != j.end() && found->is_array())
        for (const auto& id : *found)
            if (id.is_number_integer()) {
                const auto value = id.get<std::int32_t>();
                if (value >= 0 && value < kRarityCount) s.categories.push_back(value);
            }
}
bool Valid(const Settings& s) {
    return !s.keywords.empty() && s.keywords.size() <= 255 && s.page <= 1000000 &&
        (s.collectibles == 0 || s.collectibles == 1) && s.categories.size() <= 16 &&
        (s.showTaken == 0 || s.showTaken == 1) && s.nameFilter.size() <= 128 &&
        s.states.size() <= 8 && s.sources.size() <= 8 && s.maps.size() <= 8 &&
        s.progress.size() <= 3 &&
        (s.currentMapOnly == 0 || s.currentMapOnly == 1) &&
        (s.showOtherMaps == 0 || s.showOtherMaps == 1) &&
        (s.preferUnowned == 0 || s.preferUnowned == 1) &&
        (s.prescan == 0 || s.prescan == 1) &&
        s.scanKey <= 255U;
}

// The pinyin of the characters the pet names use.
//
// The overlay does not take Chinese input on every machine, so a search in
// pinyin has to work: "xiao" finds 小浮蝶 and "xfd" finds it as well. The
// game offers no pinyin index, so the table is part of the plugin. The names
// are few and they do not change, so the table covers all of them.
struct PinyinEntry {
    const char* hanzi;
    char initial;
    const char* full;
};
inline const PinyinEntry kPinyin[] = {
    {"拉", 'l', "la"},  // i18n-data
    {"加", 'j', "jia"},  // i18n-data
    {"野", 'y', "ye"},  // i18n-data
    {"猪", 'z', "zhu"},  // i18n-data
    {"红", 'h', "hong"},  // i18n-data
    {"宝", 'b', "bao"},  // i18n-data
    {"虫", 'c', "chong"},  // i18n-data
    {"小", 'x', "xiao"},  // i18n-data
    {"雪", 'x', "xue"},  // i18n-data
    {"狼", 'l', "lang"},  // i18n-data
    {"蝎", 'x', "xie"},  // i18n-data
    {"螯", 'a', "ao"},  // i18n-data
    {"暴", 'b', "bao"},  // i18n-data
    {"徒", 't', "tu"},  // i18n-data
    {"兔", 't', "tu"},  // i18n-data
    {"耳", 'e', "er"},  // i18n-data
    {"鳐", 'y', "yao"},  // i18n-data
    {"风", 'f', "feng"},  // i18n-data
    {"剪", 'j', "jian"},  // i18n-data
    {"鹰", 'y', "ying"},  // i18n-data
    {"谜", 'm', "mi"},  // i18n-data
    {"蔓", 'm', "man"},  // i18n-data
    {"灵", 'l', "ling"},  // i18n-data
    {"偶", 'o', "ou"},  // i18n-data
    {"滚", 'g', "gun"},  // i18n-data
    {"地", 'd', "di"},  // i18n-data
    {"犰", 'q', "qiu"},  // i18n-data
    {"焰", 'y', "yan"},  // i18n-data
    {"翎", 'l', "ling"},  // i18n-data
    {"龙", 'l', "long"},  // i18n-data
    {"厄", 'e', "e"},  // i18n-data
    {"卒", 'z', "zu"},  // i18n-data
    {"杜", 'd', "du"},  // i18n-data
    {"嘟", 'd', "du"},  // i18n-data
    {"噜", 'l', "lu"},  // i18n-data
    {"尾", 'w', "wei"},  // i18n-data
    {"火", 'h', "huo"},  // i18n-data
    {"羊", 'y', "yang"},  // i18n-data
    {"冰", 'b', "bing"},  // i18n-data
    {"迅", 'x', "xun"},  // i18n-data
    {"黯", 'a', "an"},  // i18n-data
    {"铁", 't', "tie"},  // i18n-data
    {"球", 'q', "qiu"},  // i18n-data
    {"蜥", 'x', "xi"},  // i18n-data
    {"三", 's', "san"},  // i18n-data
    {"角", 'j', "jiao"},  // i18n-data
    {"斗", 'd', "dou"},  // i18n-data
    {"秋", 'q', "qiu"},  // i18n-data
    {"日", 'r', "ri"},  // i18n-data
    {"守", 's', "shou"},  // i18n-data
    {"望", 'w', "wang"},  // i18n-data
    {"者", 'z', "zhe"},  // i18n-data
    {"岩", 'y', "yan"},  // i18n-data
    {"甲", 'j', "jia"},  // i18n-data
    {"雷", 'l', "lei"},  // i18n-data
    {"冠", 'g', "guan"},  // i18n-data
    {"牦", 'm', "mao"},  // i18n-data
    {"电", 'd', "dian"},  // i18n-data
    {"音", 'y', "yin"},  // i18n-data
    {"花", 'h', "hua"},  // i18n-data
    {"嘻", 'x', "xi"},  // i18n-data
    {"哈", 'h', "ha"},  // i18n-data
    {"蝠", 'f', "fu"},  // i18n-data
    {"目", 'm', "mu"},  // i18n-data
    {"绒", 'r', "rong"},  // i18n-data
    {"森", 's', "sen"},  // i18n-data
    {"境", 'j', "jing"},  // i18n-data
    {"鹿", 'l', "lu"},  // i18n-data
    {"钻", 'z', "zuan"},  // i18n-data
    {"山", 's', "shan"},  // i18n-data
    {"环", 'h', "huan"},  // i18n-data
    {"猴", 'h', "hou"},  // i18n-data
    {"岚", 'l', "lan"},  // i18n-data
    {"暮", 'm', "mu"},  // i18n-data
    {"鸮", 'x', "xiao"},  // i18n-data
    {"浮", 'f', "fu"},  // i18n-data
    {"蝶", 'd', "die"},  // i18n-data
    {"爪", 'z', "zhua"},  // i18n-data
    {"掠", 'l', "lue"},  // i18n-data
    {"夺", 'd', "duo"},  // i18n-data
    {"烈", 'l', "lie"},  // i18n-data
    {"豹", 'b', "bao"},  // i18n-data
    {"心", 'x', "xin"},  // i18n-data
    {"布", 'b', "bu"},  // i18n-data
    {"里", 'l', "li"},  // i18n-data
    {"尼", 'n', "ni"},  // i18n-data
    {"炎", 'y', "yan"},  // i18n-data
    {"鬃", 'z', "zong"},  // i18n-data
    {"霸", 'b', "ba"},  // i18n-data
    {"主", 'z', "zhu"},  // i18n-data
    {"柯", 'k', "ke"},  // i18n-data
    {"瑞", 'r', "rui"},  // i18n-data
    {"夏", 'x', "xia"},  // i18n-data
    {"阿", 'a', "a"},  // i18n-data
    {"玛", 'm', "ma"},  // i18n-data
    {"尔", 'e', "er"},  // i18n-data
    {"蒂", 'd', "di"},  // i18n-data
    {"亚", 'y', "ya"},  // i18n-data
    {"蓝", 'l', "lan"},  // i18n-data
    {"羽", 'y', "yu"},  // i18n-data
    {"西", 'x', "xi"},  // i18n-data
    {"格", 'g', "ge"},  // i18n-data
    {"晶", 'j', "jing"},  // i18n-data
    {"刺", 'c', "ci"},  // i18n-data
    {"面", 'm', "mian"},  // i18n-data
    {"悍", 'h', "han"},  // i18n-data
    {"猎", 'l', "lie"},  // i18n-data
    {"燃", 'r', "ran"},  // i18n-data
    {"狂", 'k', "kuang"},  // i18n-data
    {"鲨", 's', "sha"},  // i18n-data
    {"利", 'l', "li"},  // i18n-data
    {"牙", 'y', "ya"},  // i18n-data
    {"虎", 'h', "hu"},  // i18n-data
    {"暗", 'a', "an"},  // i18n-data
    {"夜", 'y', "ye"},  // i18n-data
    {"彩", 'c', "cai"},  // i18n-data
    {"巨", 'j', "ju"},  // i18n-data
    {"凶", 'x', "xiong"},  // i18n-data
    {"鸟", 'n', "niao"},  // i18n-data
    {"星", 'x', "xing"},  // i18n-data
    {"云", 'y', "yun"},  // i18n-data
    {"伊", 'y', "yi"},  // i18n-data
    {"欧", 'o', "ou"},  // i18n-data
    {"宫", 'g', "gong"},  // i18n-data
    {"护", 'h', "hu"},  // i18n-data
    {"哨", 's', "shao"},  // i18n-data
    {"卫", 'w', "wei"},  // i18n-data
    {"怯", 'q', "qie"},  // i18n-data
    {"影", 'y', "ying"},  // i18n-data
    {"之", 'z', "zhi"},  // i18n-data
    {"翼", 'y', "yi"},  // i18n-data
    {"雀", 'q', "que"},  // i18n-data
    {"菇", 'g', "gu"},  // i18n-data
    {"菜", 'c', "cai"},  // i18n-data
    {"鸡", 'j', "ji"},  // i18n-data
    {"黄", 'h', "huang"},  // i18n-data
    {"比", 'b', "bi"},  // i18n-data
    {"蛙", 'w', "wa"},  // i18n-data
    {"萤", 'y', "ying"},  // i18n-data
    {"木", 'm', "mu"},  // i18n-data
    {"苞", 'b', "bao"},  // i18n-data
    {"松", 's', "song"},  // i18n-data
    {"士", 's', "shi"},  // i18n-data
    {"胆", 'd', "dan"},  // i18n-data
    {"的", 'd', "de"},  // i18n-data
    {"赤", 'c', "chi"},  // i18n-data
    {"团", 't', "tuan"},  // i18n-data
    {"成", 'c', "cheng"},  // i18n-data
    {"员", 'y', "yuan"},  // i18n-data
    {"埃", 'a', "ai"},  // i18n-data
    {"奇", 'q', "qi"},  // i18n-data
    {"奥", 'a', "ao"},  // i18n-data
    {"源", 'y', "yuan"},  // i18n-data
    {"千", 'q', "qian"},  // i18n-data
    {"代", 'd', "dai"},  // i18n-data
    {"水", 's', "shui"},  // i18n-data
    {"乐", 'l', "le"},  // i18n-data
    {"辣", 'l', "la"},  // i18n-data
    {"落", 'l', "luo"},  // i18n-data
    {"猫", 'm', "mao"},  // i18n-data
    {"苗", 'm', "miao"},  // i18n-data
    {"伶", 'l', "ling"},  // i18n-data
    {"多", 'd', "duo"},  // i18n-data
    {"朵", 'd', "duo"},  // i18n-data
    {"黑", 'h', "hei"},  // i18n-data
    {"白", 'b', "bai"},  // i18n-data
    {"飞", 'f', "fei"},  // i18n-data
    {"仔", 'z', "zai"},  // i18n-data
    {"耶", 'y', "ye"},  // i18n-data
    {"罗", 'l', "luo"},  // i18n-data
    {"达", 'd', "da"},  // i18n-data
    {"古", 'g', "gu"},  // i18n-data
    {"力", 'l', "li"},  // i18n-data
    {"穿", 'c', "chuan"},  // i18n-data
    {"柔", 'r', "rou"},  // i18n-data
    {"旋", 'x', "xuan"},  // i18n-data
    {"驮", 't', "tuo"},  // i18n-data
    {"蒜", 's', "suan"},  // i18n-data
    {"叶", 'y', "ye"},  // i18n-data
    {"驼", 't', "tuo"},  // i18n-data
    {"充", 'c', "chong"},  // i18n-data
    {"满", 'm', "man"},  // i18n-data
    {"怨", 'y', "yuan"},  // i18n-data
    {"气", 'q', "qi"},  // i18n-data
    {"爆", 'b', "bao"},  // i18n-data
    {"鼠", 's', "shu"},  // i18n-data
    {"笑", 'x', "xiao"},  // i18n-data
    {"汐", 'x', "xi"},  // i18n-data
    {"粒", 'l', "li"},  // i18n-data
    {"扎", 'z', "zha"},  // i18n-data
    {"德", 'd', "de"},  // i18n-data
    {"熔", 'r', "rong"},  // i18n-data
    {"雾", 'w', "wu"},  // i18n-data
    {"进", 'j', "jin"},  // i18n-data
    {"化", 'h', "hua"},  // i18n-data
    {"教", 'j', "jiao"},  // i18n-data
    {"派", 'p', "pai"},  // i18n-data
    {"女", 'n', "nv"},  // i18n-data
    {"祭", 'j', "ji"},  // i18n-data
    {"司", 's', "si"},  // i18n-data
    {"幻", 'h', "huan"},  // i18n-data
    {"断", 'd', "duan"},  // i18n-data
    {"兽", 's', "shou"},  // i18n-data
    {"粘", 'z', "zhan"},  // i18n-data
    {"盾", 'd', "dun"},  // i18n-data
    {"帕", 'p', "pa"},  // i18n-data
    {"莫", 'm', "mo"},  // i18n-data
    {"啵", 'b', "bo"},  // i18n-data
    {"丁", 'd', "ding"},  // i18n-data
    {"信", 'x', "xin"},  // i18n-data
    {"茸", 'r', "rong"},  // i18n-data
    {"摩", 'm', "mo"},  // i18n-data
    {"空", 'k', "kong"},  // i18n-data
    {"呼", 'h', "hu"},  // i18n-data
    {"姆", 'm', "mu"},  // i18n-data
    {"林", 'l', "lin"},  // i18n-data
    {"蓬", 'p', "peng"},  // i18n-data
    {"闪", 's', "shan"},  // i18n-data
    {"喵", 'm', "miao"},  // i18n-data
    {"棕", 'z', "zong"},  // i18n-data
    {"灼", 'z', "zhuo"},  // i18n-data
    {"兜", 'd', "dou"},  // i18n-data
    {"长", 'c', "chang"},  // i18n-data
    {"啾", 'j', "jiu"},  // i18n-data
    {"椒", 'j', "jiao"},  // i18n-data
    {"勇", 'y', "yong"},  // i18n-data
    {"重", 'z', "zhong"},  // i18n-data
    {"蹄", 't', "ti"},  // i18n-data
    {"鲁", 'l', "lu"},  // i18n-data
    {"覆", 'f', "fu"},  // i18n-data
    {"噼", 'p', "pi"},  // i18n-data
    {"啪", 'p', "pa"},  // i18n-data
    {"普", 'p', "pu"},  // i18n-data
    {"隆", 'l', "long"},  // i18n-data
    {"磐", 'p', "pan"},  // i18n-data
    {"库", 'k', "ku"},  // i18n-data
    {"克", 'k', "ke"},  // i18n-data
    {"跳", 't', "tiao"},  // i18n-data
    {"稻", 'd', "dao"},  // i18n-data
    {"草", 'c', "cao"},  // i18n-data
    {"人", 'r', "ren"},  // i18n-data
    {"芽", 'y', "ya"},  // i18n-data
    {"狐", 'h', "hu"},  // i18n-data
    {"咩", 'm', "mie"},  // i18n-data
    {"嗷", 'a', "ao"},  // i18n-data
    {"大", 'd', "da"},  // i18n-data
    {"王", 'w', "wang"},  // i18n-data
    {"咚", 'd', "dong"},  // i18n-data
    {"猛", 'm', "meng"},  // i18n-data
    {"尖", 'j', "jian"},  // i18n-data
    {"稚", 'z', "zhi"},  // i18n-data
    {"迷", 'm', "mi"},  // i18n-data
};
// The table as a map, built once.
// The table is built while the package is loaded and not on the first name
// that is looked at: the build of a function local static is not guarded
// against two threads when the compiler is told not to guard it.
const std::unordered_map<std::string, std::pair<char, std::string>> kPinyinTable = [] {
    std::unordered_map<std::string, std::pair<char, std::string>> built;
    built.reserve(sizeof(kPinyin) / sizeof(kPinyin[0]));
    for (const auto& entry : kPinyin) {
        built.emplace(std::string(entry.hanzi),
            std::make_pair(entry.initial, std::string(entry.full)));
    }
    return built;
}();

// The pinyin of a name: the whole syllables and their initials. What is not a
// Chinese character is carried over as it is.
bool PinyinOf(const std::string& name, std::string& full, std::string& initials) {
    const auto& table = kPinyinTable;
    bool found = false;
    for (std::size_t index = 0; index < name.size();) {
        const auto byte = static_cast<unsigned char>(name[index]);
        std::size_t length = 1;
        if ((byte & 0xE0u) == 0xC0u) length = 2;
        else if ((byte & 0xF0u) == 0xE0u) length = 3;
        else if ((byte & 0xF8u) == 0xF0u) length = 4;
        if (index + length > name.size()) break;
        const auto piece = name.substr(index, length);
        const auto entry = table.find(piece);
        if (entry != table.end()) {
            found = true;
            full += entry->second.second;
            initials += entry->second.first;
        } else {
            full += piece;
            initials += piece;
        }
        index += length;
    }
    return found;
}

// A search made of latin letters is a search in pinyin.
bool IsLatinSearch(const std::string& filter) {
    if (filter.empty()) return false;
    for (const auto character : filter) {
        const bool letter = (character >= 'a' && character <= 'z') ||
            (character >= 'A' && character <= 'Z');
        if (!letter) return false;
    }
    return true;
}

// A name search matches a part of the pet's name. The text is UTF-8, so the
// comparison is a byte search: a Chinese character is three bytes, and a
// partial character never matches because both sides are whole characters.
//
// A search in latin letters is also matched against the pinyin of the name:
// the whole syllables and their initials.
bool NameMatches(const std::string& filter, const std::string& name) {
    if (filter.empty()) return true;
    if (name.empty()) return false;
    if (name.find(filter) != std::string::npos) return true;
    if (!IsLatinSearch(filter)) return false;
    std::string full, initials;
    if (!PinyinOf(name, full, initials)) return false;
    return full.find(filter) != std::string::npos ||
        initials.find(filter) != std::string::npos;
}

// A category is enabled when the set is empty (every category) or when it is
// listed.
bool RarityEnabled(const Settings& settings, std::int32_t rarity) {
    if (settings.categories.empty()) return true;
    return std::find(settings.categories.begin(), settings.categories.end(), rarity) != settings.categories.end();
}

std::vector<std::string> SplitKeywords(const std::string& text) {
    std::vector<std::string> out;
    std::string current;
    const auto flush = [&] {
        while (!current.empty() && (current.back() == ' ' || current.back() == '\t')) current.pop_back();
        if (!current.empty()) out.push_back(current);
        current.clear();
    };
    for (std::size_t index = 0; index < text.size();) {
        // The full-width comma and semicolon are three UTF-8 bytes. Match the
        // whole character, not its first byte: other Chinese characters can
        // begin with the same byte.
        if (text.compare(index, 3, "，") == 0 || text.compare(index, 3, "；") == 0) {
            flush();
            index += 3;
            continue;
        }
        const char c = text[index++];
        if (c == ',' || c == ';' || c == '|' || c == '\n' || c == '\r' || c == '\t' || c == ' ') { flush(); continue; }
        current.push_back(c);
    }
    flush();
    return out;
}

bool Contains(const std::string& haystack, const std::string& needle) {
    return !needle.empty() && haystack.find(needle) != std::string::npos;
}

bool Contains(const std::string& haystack, const std::vector<std::string>& needles) {
    for (const auto& needle : needles)
        if (Contains(haystack, needle)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Catalogue
// ---------------------------------------------------------------------------

struct TypeRow {
    std::int32_t id{};
    std::int32_t show{};
    std::string name;
};

struct EntryRow {
    std::int32_t collectionId{};
    std::int32_t typeId{};
    std::string name;
    std::vector<std::int32_t> spawners;
};

struct Target {
    std::int32_t mapId{};
    std::int32_t objectId{};
    std::int32_t petId{};
    // How many of the kind of this pet the player has caught. The first five
    // of a kind give experience, so the number is what the player is after.
    std::int32_t caught{-1};
    // How many of a kind of pet give experience. The table of the game says
    // it, and it is not the same number for every kind.
    std::int32_t caughtLimit{5};
    // The number of the pet in the codex of the game, the "星临图志".
    std::int32_t iconography{};
    // The enemy of the pet: the creature itself. The object of a target is
    // the group it is in, so the enemy is the better name of a pet.
    std::int32_t enemyId{};
    std::int32_t groupId{};
    // The world this target stands in. The game has several big maps and each
    // one has its own coordinates, so a pet of another world cannot be walked
    // to from here.
    std::int32_t worldId{};
    // The point on the big map the target stands on. The game travels to a
    // point, not to a place.
    std::int32_t pointId{};
    // The rarity of the individual: normal, colour, flash, and so on. The
    // server decides it, and it tells only the ones near the player.
    std::int32_t specialType{};
    std::int32_t specialValue{};
    std::int32_t colorfulId{};
    double position[3]{};
    std::int32_t typeId{};
    std::string category;
    std::string name;
    // The bare name of the pet, without the ids that are shown next to it. It
    // is what a name search matches against.
    std::string petName;
    std::string rarity;
    std::string kind;
    // The place of this member in its group. Two members of a group can be of
    // one kind, and the row of one of them must not hide the other.
    std::int32_t memberIndex{};
    // Where the pet stands, as the window shows it.  It is made once by the
    // game domain, for the window must not make a word of its own every
    // frame.
    std::string positionText;
    std::string completion{};
    bool matchedByType{true};
    // The pet of a boss place: it is hidden for a minute after a catch.
    bool boss{};
    // The live entity behind this target, when the game has it loaded. It is
    // the address of the pet's data object, and it is only good inside the
    // frame it was read in.
    std::uint64_t entityId{};
    // Two rows are the same row when they say the same thing about the same
    // pet. The address of the live entity is not part of it: it changes with
    // every load of the game, and a list that is rebuilt for it would start
    // again on every frame.
    bool operator==(const Target& other) const {
        return mapId == other.mapId && objectId == other.objectId && petId == other.petId &&
            caught == other.caught && caughtLimit == other.caughtLimit &&
            iconography == other.iconography && enemyId == other.enemyId &&
            groupId == other.groupId && worldId == other.worldId && pointId == other.pointId &&
            specialType == other.specialType && specialValue == other.specialValue &&
            colorfulId == other.colorfulId && typeId == other.typeId &&
            position[0] == other.position[0] && position[1] == other.position[1] &&
            position[2] == other.position[2] && category == other.category &&
            name == other.name && kind == other.kind && completion == other.completion &&
            matchedByType == other.matchedByType;
    }
};

// The row a button of the list was pressed on, in a form that can cross from
// the Render domain to the Game domain without a lock or an allocation.
struct PendingRow {
    std::int32_t worldId{};
    std::int32_t objectId{};
    std::int32_t petId{};
    std::int32_t enemyId{};
    std::int32_t specialType{};
    std::int32_t memberIndex{};
    double position[3]{};
    bool entity{};
    char name[256]{};
};

PendingRow PendingFromTarget(const Target& target) {
    PendingRow row;
    row.worldId = target.worldId;
    row.objectId = target.objectId;
    row.petId = target.petId;
    row.enemyId = target.enemyId;
    row.specialType = target.specialType;
    row.memberIndex = target.memberIndex;
    std::copy(target.position, target.position + 3, row.position);
    row.entity = target.kind == "entity";
    std::snprintf(row.name, sizeof(row.name), "%s", target.name.c_str());
    return row;
}

Target TargetFromPending(const PendingRow& row) {
    Target target;
    target.worldId = row.worldId;
    target.objectId = row.objectId;
    target.petId = row.petId;
    target.enemyId = row.enemyId;
    target.specialType = row.specialType;
    target.memberIndex = row.memberIndex;
    std::copy(row.position, row.position + 3, target.position);
    target.kind = row.entity ? "entity" : "member";
    target.name = row.name;
    target.petName = row.name;
    return target;
}

// EMonsterSpecialType: Normal, Color, Flash, FlashAndColor, Colorful,
// FlashAndColorful. The names are the game's own localized strings, found
// verbatim in the metadata: 普通奇波 / 异色奇波 / 闪光奇波 / 闪光异色奇波 /
// 星彩奇波 / 闪光星彩奇波.
std::string RarityLabel(const Localizer& text, std::int32_t specialType) {
    switch (specialType) {
        case 1: return text.Text("rarity.color", "Color");
        case 2: return text.Text("rarity.flash", "Flash");
        case 3: return text.Text("rarity.flash_color", "Flash color");
        case 4: return text.Text("rarity.star", "Star");
        case 5: return text.Text("rarity.star_flash", "Star flash");
        default: return text.Text("rarity.normal", "Normal");
    }
}

// The catalogue stage walks the two game tables the Collectibles plugin reads:
//   TDWorldCollectingType  -> the rarity/category rows (id, show, localized name)
//   TDWorldCollecting      -> the item rows      (id, type, localized name, spawner ids)
// A spawner can carry several item rows, so the spawner index keeps every
// candidate instead of collapsing them: that is the difference between this
// plugin and Collectibles, which drops the label when the candidates disagree.
class Catalog final {
public:
    enum class Stage { Types, Collections, Done };

    // The handles of the walk are let go when the walk starts again and when
    // the plugin stops: a handle kept by a walk that was begun again is a
    // handle the game cannot collect.
    //
    // The runtime table is borrowed only for the current Game callback.
    void ReleaseHandles(const Runtime& runtime) {
        const auto& api = runtime.Functions();
        if (enumerator_) { api.il2cpp_gchandle_free(enumerator_); enumerator_ = nullptr; }
        if (spawnerHandle_) { api.il2cpp_gchandle_free(spawnerHandle_); spawnerHandle_ = nullptr; }
    }

    // Stop releases each handle separately and keeps ownership on failure.
    CabbirdStatusV1 ReleaseHandles(const CabbirdIl2CppServiceV2* service) {
        const auto enumerator = ReleaseOwnedHandle(service, enumerator_);
        const auto spawner = ReleaseOwnedHandle(service, spawnerHandle_);
        if (!Succeeded(enumerator)) return enumerator;
        if (!Succeeded(spawner)) return spawner;
        stage_ = Stage::Done;
        return Ok();
    }

    void Begin(const Runtime& runtime, const std::vector<std::string>& keywords) {
        ReleaseHandles(runtime);
        entries_.clear();
        types_.clear();
        matchedTypes_.clear();
        keywords_ = keywords;
        stage_ = Stage::Types;
        typeRows_ = collectionRows_ = missingNames_ = 0;
        typesReady_ = rowsReady_ = false;
        detail_.clear();
        current_ = EntryRow{};
        spawnerIndex_ = 0;
        spawnerCount_ = 0;
    }
    bool Pending() const { return stage_ != Stage::Done; }
    bool Ready() const { return rowsReady_; }
    std::size_t TypeCount() const { return types_.size(); }
    std::size_t EntryCount() const { return entries_.size(); }
    std::uint32_t TypeRows() const { return typeRows_; }
    std::uint32_t CollectionRows() const { return collectionRows_; }
    std::uint32_t MissingNames() const { return missingNames_; }
    const std::map<std::int32_t, TypeRow>& Types() const { return types_; }
    const std::map<std::int32_t, std::vector<EntryRow>>& Entries() const { return entries_; }
    std::string Detail() const { return detail_; }

    const std::vector<EntryRow>* Candidates(std::int32_t spawner) const {
        const auto found = entries_.find(spawner);
        return found == entries_.end() ? nullptr : &found->second;
    }

    void Step(const Runtime& runtime, const Method* const* methods) {
        langValue_ = methods[static_cast<std::size_t>(Call::LangValue)];
        tableReady_ = methods[static_cast<std::size_t>(Call::TableReady)];
        std::uint32_t budget = 32;
        while (budget && stage_ != Stage::Done) {
            if (spawnerHandle_) {
                auto* list = runtime.Functions().il2cpp_gchandle_get_target(spawnerHandle_);
                while (budget && spawnerIndex_ < spawnerCount_) {
                    auto index = spawnerIndex_++; --budget;
                    std::int32_t spawner{};
                    void* args[]{&index};
                    if (!Value(runtime, Member(runtime, list, "get_Item", {"System.Int32"}, "System.Int32"), list, args, spawner)) {
                        Stop(runtime, "spawner list invocation failed");
                        break;
                    }
                    if (spawner > 0) {
                        auto& bucket = entries_[spawner];
                        bucket.push_back(current_);
                    }
                }
                if (spawnerHandle_ && spawnerIndex_ == spawnerCount_) {
                    runtime.Functions().il2cpp_gchandle_free(spawnerHandle_);
                    spawnerHandle_ = nullptr;
                }
                if (!budget || spawnerHandle_) continue;
            }
            const bool typeStage = stage_ == Stage::Types;
            const auto* tableName = typeStage ? "TDWorldCollectingTypeTable" : "TDWorldCollectingTable";
            const auto* rowType = typeStage ? "Azur.Gameplay.Table.TDWorldCollectingType" : "Azur.Gameplay.Table.TDWorldCollecting";
            if (!enumerator_) {
                auto* table = PreparedTable(runtime, tableName, methods[static_cast<std::size_t>(Call::TableReady)]);
                if (!table) { Stop(runtime, std::string(tableName) + " not prepared in memory: " + prepareFailure_); continue; }
                if (!StartEnumerator(runtime, table, rowType)) { Stop(runtime, std::string(tableName) + " enumerator unavailable"); continue; }
            }
            auto* iterator = runtime.Functions().il2cpp_gchandle_get_target(enumerator_);
            bool more{};
            if (!StructValue(runtime, move_, iterator, more)) { Stop(runtime, std::string(tableName) + " MoveNext failed"); continue; }
            if (!more) {
                if (typeStage) typesReady_ = true; else rowsReady_ = true;
                runtime.Functions().il2cpp_gchandle_free(enumerator_);
                enumerator_ = nullptr;
                stage_ = typeStage ? Stage::Collections : Stage::Done;
                continue;
            }
            --budget;
            Object* pair{};
            if (!StructInvoke(runtime, currentMethod_, runtime.Functions().il2cpp_gchandle_get_target(enumerator_), pair) || !pair) {
                Stop(runtime, "catalogue get_Current failed");
                continue;
            }
            Root pairRoot(runtime, pair);
            Object* row{};
            const auto* value = Member(runtime, pairRoot.get(), "get_Value", {}, rowType);
            if (!StructInvoke(runtime, value, pairRoot.get(), row) || !row) { Stop(runtime, "catalogue pair.get_Value failed"); continue; }
            Root rowRoot(runtime, row);
            if (typeStage) {
                std::int32_t id{}, show{};
                if (!StructValue(runtime, methods[static_cast<std::size_t>(Call::CategoryId)], rowRoot.get(), id) ||
                    !StructValue(runtime, methods[static_cast<std::size_t>(Call::CategoryShow)], rowRoot.get(), show)) {
                    Stop(runtime, "TDWorldCollectingType getters failed");
                    continue;
                }
                ++typeRows_;
                TypeRow entry;
                entry.id = id;
                entry.show = show;
                // Every type row is kept, including show == 0: a rarity that the
                // game hides from its own catalogue tab must still be findable.
                entry.name = RowName(runtime, rowRoot.get(), methods[static_cast<std::size_t>(Call::CategoryName)]);
                types_[id] = std::move(entry);
                // A category whose localized name carries a keyword is a rarity
                // hit; the item walk then only needs names for those types.
                if (Contains(types_[id].name, keywords_)) matchedTypes_.insert(id);
            } else {
                EntryRow entry;
                if (!StructValue(runtime, methods[static_cast<std::size_t>(Call::CollectId)], rowRoot.get(), entry.collectionId) ||
                    !StructValue(runtime, methods[static_cast<std::size_t>(Call::CollectType)], rowRoot.get(), entry.typeId)) {
                    Stop(runtime, "TDWorldCollecting getters failed");
                    continue;
                }
                ++collectionRows_;
                // Resolving a localized item name costs a language-table lookup.
                // When a category already carries the rarity, only those items
                // need a name; when no category matched, every item name has to
                // be read because the rarity may live on the item itself.
                const bool needName = matchedTypes_.empty() || matchedTypes_.contains(entry.typeId);
                entry.name = needName ? RowName(runtime, rowRoot.get(), methods[static_cast<std::size_t>(Call::CollectName)]) : std::string{};
                Object* list{};
                if (!StructInvoke(runtime, methods[static_cast<std::size_t>(Call::CollectSpawners)], rowRoot.get(), list)) {
                    Stop(runtime, "TDWorldCollecting.get_spawnerId failed");
                    continue;
                }
                if (!list) continue;
                Root listRoot(runtime, list);
                std::int32_t count{};
                if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(), nullptr, count) || count < 0) {
                    Stop(runtime, "TDWorldCollecting spawner count failed");
                    continue;
                }
                spawnerHandle_ = runtime.Functions().il2cpp_gchandle_new(listRoot.get(), false);
                if (!spawnerHandle_) { Stop(runtime, "TDWorldCollecting spawner handle unavailable"); continue; }
                current_ = std::move(entry);
                spawnerIndex_ = 0;
                spawnerCount_ = count;
            }
        }
    }

private:
    static bool FieldObject(const Runtime& runtime, Object* object, const char* name, std::string_view type, Object*& output) {
        return ReadField(runtime, object, name, type, output);
    }

    public: static Object* ExistingInstance(const Runtime& runtime, Class* klass, std::string_view type, const char* fieldName = "s_Instance") {
        Object* instance{};
        return ReadStaticField(runtime, klass, fieldName, type, instance) ? instance : nullptr;
    }

    static bool MappedStream(const Runtime& runtime, Object* file) {
        if (!file) return false;
        const auto& api = runtime.Functions();
        if (runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(file))) != "Azur.Core.MMap.LittleEndianStream") return false;
        bool memory{};
        if (!Value(runtime, Member(runtime, file, "get_readFromMemory", {}, "System.Boolean"), file, nullptr, memory)) return false;
        if (memory) return true;
        Object* stream{};
        if (!FieldObject(runtime, file, "m_Stream", "System.IO.Stream", stream) || !stream ||
            runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(stream))) !=
                "System.IO.MemoryMappedFiles.MemoryMappedViewStream") return false;
        auto* open = runtime.FindField(api.il2cpp_object_get_class(stream), "_isOpen");
        if (!open || runtime.TypeName(api.il2cpp_field_get_type(open)) != "System.Boolean" ||
            (api.il2cpp_field_get_flags(open) & 0x10u)) return false;
        bool isOpen{};
        api.il2cpp_field_get_value(stream, open, &isOpen);
        return isOpen;
    }

    static bool MemoryReader(const Runtime& runtime, Object* reader) {
        if (!reader) return false;
        const auto& api = runtime.Functions();
        const auto type = runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(reader)));
        if (type == "Azur.Gameplay.Core.Table.DataStreamReaderXCData" || type == "Azur.Gameplay.Core.Table.DataStreamReaderTxt") return true;
        Object* file{};
        return type == "Azur.Gameplay.Core.Table.DataStreamReaderXCMMap" &&
            FieldObject(runtime, reader, "m_File", "Azur.Core.MMap.IMMapViewStream", file) && MappedStream(runtime, file);
    }

    static const Method* Static(const Runtime& runtime, Class* klass, const char* name,
        std::initializer_list<const char*> parameters, std::string_view result) {
        if (!klass) return nullptr;
        const auto* method = runtime.FindMethodBySignature(klass, name, parameters);
        std::uint32_t implementation{};
        return method && runtime.TypeName(runtime.Functions().il2cpp_method_get_return_type(method)) == result &&
            (runtime.Functions().il2cpp_method_get_flags(method, &implementation) & 0x10u) ? method : nullptr;
    }

    static Object* MappedTableReader(const Runtime& runtime, Class* manager, Object* key, bool language) {
        const auto& api = runtime.Functions();
        auto* instance = ExistingInstance(runtime, manager, "Azur.Gameplay.Core.Table.TableMgr", "p_instance");
        Object* stream{};
        if (!FieldObject(runtime, instance, "m_MMaptream", "Azur.Core.MMap.IMMapViewStream", stream) || !MappedStream(runtime, stream)) return nullptr;
        Object* languageTag{};
        if (language) {
            const auto* currentLanguage = Static(runtime,
                runtime.FindClassAnyImage("Lens.Gameplay.Managers.I18NManager", "I18NManager"),
                "get_CurLanguageTag", {}, "System.String");
            if (!Invoke(runtime, currentLanguage, nullptr, nullptr, languageTag) || !languageTag) return nullptr;
        }
        Root languageRoot(runtime, languageTag);
        Object* offset{};
        void* offsetArgs[]{key, languageRoot.get()};
        const auto* lookup = Static(runtime, manager, "GetTableOffset", {"System.String", "System.String"}, "System.Int32");
        if (!Invoke(runtime, lookup, nullptr, offsetArgs, offset) || !offset) return nullptr;
        Root offsetRoot(runtime, offset);
        const auto* value = static_cast<const std::int32_t*>(api.il2cpp_object_unbox(offsetRoot.get()));
        if (!value || *value <= 0) return nullptr;
        auto* objectClass = runtime.FindClassAnyImage("System", "Object");
        auto* readerClass = runtime.FindClassAnyImage("Azur.Gameplay.Core.Table", "DataStreamReaderXCMMap");
        if (!objectClass || !readerClass) return nullptr;
        Root objectType(runtime, api.il2cpp_type_get_object(api.il2cpp_class_get_type(objectClass)));
        Root readerType(runtime, api.il2cpp_type_get_object(api.il2cpp_class_get_type(readerClass)));
        std::int32_t length = 2;
        Object* arguments{};
        void* arrayArgs[]{objectType.get(), &length};
        const auto* createArray = Static(runtime, runtime.FindClassAnyImage("System", "Array"), "CreateInstance",
            {"System.Type", "System.Int32"}, "System.Array");
        if (!Invoke(runtime, createArray, nullptr, arrayArgs, arguments) || !arguments) return nullptr;
        Root argumentsRoot(runtime, arguments);
        const auto* set = Member(runtime, argumentsRoot.get(), "SetValue", {"System.Object", "System.Int32"}, "System.Void");
        Object* ignored{};
        std::int32_t index{};
        void* first[]{stream, &index};
        if (!Invoke(runtime, set, argumentsRoot.get(), first, ignored)) return nullptr;
        index = 1;
        void* second[]{offsetRoot.get(), &index};
        if (!Invoke(runtime, set, argumentsRoot.get(), second, ignored)) return nullptr;
        const auto* create = Static(runtime, runtime.FindClassAnyImage("System", "Activator"), "CreateInstance",
            {"System.Type", "System.Object[]"}, "System.Object");
        Object* reader{};
        void* args[]{readerType.get(), argumentsRoot.get()};
        if (!Invoke(runtime, create, nullptr, args, reader) || !reader) return nullptr;
        Root readerRoot(runtime, reader);
        return MemoryReader(runtime, readerRoot.get()) ? readerRoot.get() : nullptr;
    }

    public: static bool PreparedObject(const Runtime& runtime, Object* table, std::string_view keyType = "System.Int32", std::string* failure = nullptr) {
        const auto fail = [&](const char* reason) {
            if (failure) *failure = reason;
            return false;
        };
        Object *columns{}, *reader{}, *offsets{};
        if (!FieldObject(runtime, table, "m_ColOffsets", "System.Int32[]", columns) || !columns) return fail("m_ColOffsets unavailable");
        if (!FieldObject(runtime, table, "m_DataR", "Azur.Gameplay.Core.Table.IDataStreamReader", reader) || !MemoryReader(runtime, reader))
            return fail("m_DataR is not an open memory reader");
        bool hasIdList{};
        if (!Value(runtime, Member(runtime, reader, "get_hasIdList", {}, "System.Boolean"), reader, nullptr, hasIdList))
            return fail("IDataStreamReader.get_hasIdList failed");
        if (hasIdList) return true;
        const auto offsetType = "System.Collections.Generic.Dictionary<" + std::string(keyType) + ",System.Int32>";
        return (FieldObject(runtime, table, "m_DataOffset", offsetType, offsets) && offsets) ||
            fail("m_DataOffset unavailable for reader without ID list");
    }

    static bool CachedMemoryReader(const Runtime& runtime, const char* fieldName, Object* key) {
        if (!key) return false;
        const auto& api = runtime.Functions();
        auto* manager = runtime.FindClassAnyImage("Azur.Gameplay.Core.Table", "TableMgr");
        auto* field = manager ? runtime.FindField(manager, fieldName) : nullptr;
        if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) !=
                "System.Collections.Generic.Dictionary<System.String,Azur.Gameplay.Core.Table.IDataStreamReader>" ||
            (api.il2cpp_field_get_flags(field) & 0x10u) == 0) return false;
        Object* cache{};
        api.il2cpp_field_static_get_value(field, &cache);
        if (!cache) return false;
        Root cacheRoot(runtime, cache);
        Object* reader{};
        bool found{};
        void* args[]{key, &reader};
        const auto* lookup = Member(runtime, cacheRoot.get(), "TryGetValue",
            {"System.String", "Azur.Gameplay.Core.Table.IDataStreamReader&"}, "System.Boolean");
        if (!Value(runtime, lookup, cacheRoot.get(), args, found)) return false;
        if (found) return MemoryReader(runtime, reader);
        const bool language = std::strcmp(fieldName, "m_LangTableCacheDict") == 0;
        if (!language && std::strcmp(fieldName, "m_TableCacheDict") != 0) return false;
        reader = MappedTableReader(runtime, manager, key, language);
        if (!reader) return false;
        Root readerRoot(runtime, reader);
        Object* ignored{};
        void* addArgs[]{key, readerRoot.get()};
        return Invoke(runtime, Member(runtime, cacheRoot.get(), "Add",
            {"System.String", "Azur.Gameplay.Core.Table.IDataStreamReader"}, "System.Void"), cacheRoot.get(), addArgs, ignored);
    }

    Object* PreparedTable(const Runtime& runtime, const char* name, const Method* tableReady) {
        prepareFailure_.clear();
        const auto unavailable = [&](std::string reason) -> Object* {
            prepareFailure_ = std::move(reason);
            return nullptr;
        };
        const auto type = std::string("Azur.Gameplay.Table.") + name;
        auto* klass = runtime.FindClassAnyImage("Azur.Gameplay.Table", name);
        if (!klass) return unavailable("table class unavailable");
        auto* instance = ExistingInstance(runtime, klass, type);
        if (instance && PreparedObject(runtime, instance)) return instance;
        bool ready{};
        if (!Value(runtime, tableReady, nullptr, nullptr, ready) || !ready) return unavailable("TableMgr is not ready");
        const auto& api = runtime.Functions();
        const auto* key = std::strcmp(name, "TDWorldCollectingTypeTable") == 0 ? "world_collecting_type" : "world_collecting";
        Root keyRoot(runtime, api.il2cpp_string_new(key));
        if (!CachedMemoryReader(runtime, "m_TableCacheDict", keyRoot.get())) return unavailable("cached memory reader unavailable");
        const auto* get = runtime.FindMethodBySignature(klass, "GetInstance", {"System.Boolean"});
        std::uint32_t implementation{};
        if (!get || runtime.TypeName(api.il2cpp_method_get_return_type(get)) != type ||
            (api.il2cpp_method_get_flags(get, &implementation) & 0x10u) == 0)
            return unavailable("GetInstance shape mismatch");
        bool force{};
        void* args[]{&force};
        Object* result{};
        if (!Invoke(runtime, get, nullptr, args, result) || !result) return unavailable("GetInstance invocation failed");
        Root tableRoot(runtime, result);
        Object* iterator{};
        if (!Invoke(runtime, Member(runtime, tableRoot.get(), "GetEnumerator", {}), tableRoot.get(), nullptr, iterator) || !iterator)
            return unavailable("GetEnumerator invocation failed");
        std::string preparedFailure;
        if (!PreparedObject(runtime, tableRoot.get(), "System.Int32", &preparedFailure))
            return unavailable("cached table initialization: " + preparedFailure);
        return tableRoot.get();
    }

    bool StartEnumerator(const Runtime& runtime, Object* table, std::string_view rowType) {
        Object* object{};
        if (!Invoke(runtime, Member(runtime, table, "GetEnumerator", {}), table, nullptr, object) || !object) return false;
        Root root(runtime, object);
        const auto currentType = "System.Collections.Generic.KeyValuePair<System.Int32," + std::string(rowType) + '>';
        move_ = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
        currentMethod_ = Member(runtime, root.get(), "get_Current", {}, currentType);
        if (!move_ || !currentMethod_) return false;
        enumerator_ = runtime.Functions().il2cpp_gchandle_new(root.get(), false);
        return enumerator_ != nullptr;
    }

    std::string RowName(const Runtime& runtime, Object* row, const Method* getter) {
        Object* lang{};
        if (!getter || !StructInvoke(runtime, getter, row, lang) || !lang) { ++missingNames_; return {}; }
        Root root(runtime, lang);
        Object* group{};
        if (!FieldObject(runtime, root.get(), "group", "System.String", group) || !group) { ++missingNames_; return {}; }
        const auto name = runtime.ReadString(group, 256);
        if (!name || (!readyGroups_.contains(*name) && (absentGroups_.contains(*name) || !LanguageReady(runtime, group)))) {
            if (name) absentGroups_.insert(*name);
            ++missingNames_;
            return {};
        }
        readyGroups_.insert(*name);
        Object* text{};
        if (!Invoke(runtime, langValue_, root.get(), nullptr, text)) { ++missingNames_; return {}; }
        const auto value = runtime.ReadString(text, 1024);
        if (!value || value->empty()) { ++missingNames_; return {}; }
        return *value;
    }

    bool LanguageReady(const Runtime& runtime, Object* group) const {
        bool ready{};
        if (!Value(runtime, tableReady_, nullptr, nullptr, ready) || !ready) return false;
        auto* manager = ExistingInstance(runtime, runtime.FindClassAnyImage("Azur.Gameplay.Core.Table", "TableMgr"),
            "Azur.Gameplay.Core.Table.TableMgr", "p_instance");
        Object* tables{};
        if (!manager || !FieldObject(runtime, manager, "m_LangTables",
                "System.Collections.Generic.Dictionary<System.String,Azur.Gameplay.Table.TDLangCommonTable>", tables) || !tables)
            return false;
        Object* table{};
        bool found{};
        void* args[]{group, &table};
        const auto* lookup = Member(runtime, tables, "TryGetValue",
            {"System.String", "Azur.Gameplay.Table.TDLangCommonTable&"}, "System.Boolean");
        if (!Value(runtime, lookup, tables, args, found)) return false;
        if (!found || !table) return CachedMemoryReader(runtime, "m_LangTableCacheDict", group);
        auto* loaded = runtime.FindField(runtime.Functions().il2cpp_object_get_class(table), "m_IsLoaded");
        if (!loaded || runtime.TypeName(runtime.Functions().il2cpp_field_get_type(loaded)) != "System.Boolean" ||
            (runtime.Functions().il2cpp_field_get_flags(loaded) & 0x10u)) return false;
        bool isLoaded{};
        runtime.Functions().il2cpp_field_get_value(table, loaded, &isLoaded);
        return (isLoaded && PreparedObject(runtime, table, "System.Int64")) ||
            CachedMemoryReader(runtime, "m_LangTableCacheDict", group);
    }

    void Stop(const Runtime& runtime, std::string detail) {
        if (!detail_.empty()) detail_ += ';';
        detail_ += detail;
        if (enumerator_) { runtime.Functions().il2cpp_gchandle_free(enumerator_); enumerator_ = nullptr; }
        if (spawnerHandle_) { runtime.Functions().il2cpp_gchandle_free(spawnerHandle_); spawnerHandle_ = nullptr; }
        if (stage_ == Stage::Collections) entries_.clear();
        else types_.clear();
        stage_ = stage_ == Stage::Types ? Stage::Collections : Stage::Done;
    }

    Stage stage_{Stage::Done};
    const Method *move_{}, *currentMethod_{}, *langValue_{}, *tableReady_{};
    CabbirdIl2CppGCHandleV1 enumerator_{}, spawnerHandle_{};
    EntryRow current_;
    std::int32_t spawnerIndex_{}, spawnerCount_{};
    std::map<std::int32_t, TypeRow> types_;
    std::map<std::int32_t, std::vector<EntryRow>> entries_;
    std::unordered_set<std::int32_t> matchedTypes_;
    std::vector<std::string> keywords_;
    std::unordered_set<std::string> readyGroups_, absentGroups_;
    std::uint32_t typeRows_{}, collectionRows_{}, missingNames_{};
    bool typesReady_{}, rowsReady_{};
    std::string detail_, prepareFailure_;
};

// ---------------------------------------------------------------------------
// Context
// ---------------------------------------------------------------------------

enum class Phase { Stopped, Binding, Catalogue, Scanning, Ready, Unavailable };
enum class Completion { Unknown, Incomplete, Complete };
enum class Command { None, Scan };

struct CategoryRow {
    std::int32_t id{};
    std::string label;
    std::uint32_t count{};
    // The label with the count in it, as the window shows it.  It is made
    // once by the game domain, for the window must not make a word of its
    // own every frame.
    std::string text;
    bool operator==(const CategoryRow&) const = default;
};

// One pet name and how many of it the map holds. The names are listed so the
// player can pick one without having to type it: typing Chinese into the
// overlay is not always possible.
struct NameRow {
    std::string label;
    std::uint32_t count{};
    // The label with the count in it, as the window shows it.  It is made
    // once by the game domain, for the window must not make a word of its
    // own every frame, and there are many names.
    std::string text;
    bool operator==(const NameRow&) const = default;
};

// One area of the map. The server sends an area's objects only once, so the
// coverage of every area is what tells the player where the map is still
// unknown.
struct AreaRow {
    std::int32_t sceneId{}, type{};
    std::int64_t areaId{};
    std::string kind;
    std::uint32_t total{}, known{}, unknown{};
    Vector3 center{};
    bool hasCenter{};
    // One object of this area the server has not told us about yet. The
    // sweep goes there, because that is where the missing data is.
    std::int32_t unknownObject{};
    Vector3 unknownPosition{};
    bool hasUnknown{};
    // One object of this area that the game has placed. The sweep goes there
    // too, for a place the game has put something is a place the player can
    // be carried to, while the middle of a cell may be in the air.
    std::int32_t firstObject{};
    Vector3 firstPosition{};
    bool hasFirst{};
    bool operator==(const AreaRow&) const = default;
};

struct Model {
    Phase phase{Phase::Stopped};
    std::string failure;
    std::vector<Target> targets;
    std::vector<CategoryRow> categories;
    // The rare kinds of pet, each with its count. They are a list of their
    // own, because their numbers are not the numbers of the individual
    // rarities.
    std::vector<NameRow> names;
    // The map the player is standing in, and the maps that were scanned.
    std::int32_t worldId{};
    std::vector<std::int32_t> worldIds;
    // The name of the map the player is standing in.
    std::string worldName;
    // The day the record of the map was made, and the state of the catch that
    // is being made. They are copied here in the Game domain, so the window
    // can draw them without a lock.
    std::string cacheDay;
    std::string catchStage;
    std::string catchName;
    std::string catchError;
    std::uint32_t entities{}, matched{}, types{}, entries{};
    std::uint32_t typeRows{}, collectionRows{}, missingNames{};
    std::uint32_t remoteGroups{}, remoteRareGroups{}, storePets{}, mapIdCount{};
    std::uint32_t mapObjects{}, mapKnown{}, mapRare{};
    std::uint32_t rareTotal{}, rareTaken{};
    std::uint32_t petTotal{}, petKnown{};
    // How many groups of the map the walk has read, how many there are, and
    // how many of them hold no pet.
    std::uint32_t trackedTotal{}, trackedKnown{}, trackedEmpty{};
    // The pets the walk over the map has found.
    std::uint32_t sweepFound{};
    std::vector<AreaRow> areas{};
    // Every value the columns of the table hold, so the filter of a column can
    // say what it can be cut down to.
    std::vector<std::string> states;
    std::vector<std::string> sources;
    bool operator==(const Model&) const = default;
};

// The map's node list, indexed by the object id it marks. A node carries the
// localized name and the position of the object, which is what a rare pet
// needs to show up in the list and to be teleported to.
struct MapNode {
    std::string name;
    Vector3 position{};
    bool hasPosition{};
    // The point on the big map. The game travels to a point of the map, so
    // this is what a travel needs.
    std::int32_t pointId{};
    // The group's own appearance roll, as the map reads it.
    std::int32_t specialType{}, specialIndex{}, color{}, colorful{};
    bool hasAppearance{};
};

// The layout of the game's own group appearance record.
struct GroupAppearance {
    std::int32_t specialIndex{};
    std::int32_t specialType{};
    std::int32_t color{};
    std::int32_t colorful{};
};

bool ReadGroupAppearance(const Runtime& runtime, const Method* method, std::int32_t group,
                         GroupAppearance& appearance) {
    if (!method) return false;
    const auto& api = runtime.Extended();
    auto* outputClass = api.il2cpp_class_from_type(api.v1.il2cpp_method_get_param(method, 1));
    std::uint32_t alignment{};
    if (!outputClass || !api.il2cpp_class_is_valuetype(outputClass) ||
        api.il2cpp_class_value_size(outputClass, &alignment) != sizeof(appearance)) return false;
    void* args[]{&group, &appearance};
    bool found{};
    return Value(runtime, method, nullptr, args, found) && found;
}

// The automatic sweep: the plugin walks the map on its own, because the
// server only sends an area's objects once and the map is too big to cover by
// hand.
// Prescan: the map is read in place, without moving the player. PrescanScan:
// the scan that reads what the prescan brought in, before the walk.
enum class Sweep : std::uint8_t { Idle, Prescan, PrescanScan, Teleport, Wait, Scan };

struct SweepPoint {
    // How often this place has been walked to.
    std::uint32_t visits{};
    std::int64_t cellId{};
    double position[3]{};
    // The groups of the map that this place stands close enough to wake up.
    // The server decides the rarity of a group only when the player is near
    // it, so the place is walked to until every group of it has answered.
    std::vector<std::int32_t> groups;
    // A stop on the spawn of one group that a merged stop left unanswered.
    bool retry{};
};

// The rarities as three flags, the one shape both sides agree on.
struct RarityFlags {
    bool special{}, flash{}, color{};
};

// The rarities one pet was caught with. A pet can be caught more than once,
// with a different rarity each time, so every rarity is kept.
struct CaughtRarity {
    std::vector<RarityFlags> list;
    // The number the game itself gives the rarity of every pet it has. The
    // three flags do not say the same thing: a star coloured pet says it is
    // coloured and not special, while its number says five. The number is
    // the one that is compared.
    std::vector<std::int32_t> specials;
    bool known{};
    bool HasSpecial(std::int32_t rarity) const {
        for (const auto entry : specials)
            if (entry == rarity) return true;
        return false;
    }
    bool Has(RarityFlags want) const {
        for (const auto& entry : list)
            if (entry.special == want.special && entry.flash == want.flash && entry.color == want.color)
                return true;
        return false;
    }
};

// The places that hold nothing, though the tables say there is a rare pet
// there.
//
// The game's own tables keep a record of every group that ever was, and the
// record of a group that is resolved still says it is a star coloured one.
// The server has the last word about it, and it says the group is over.
//
// A place is left out when the server says the group of it is resolved, and
// when the place is the same as another one that was left out. The place is
// compared by its own numbers, for the same place is written twice: once by
// the walk of the map and once by the groups.
struct VoidPlace {
    double x{};
    double y{};
    double z{};
    // How near two places must be to be the same one.
    static constexpr double kReach = 1.0;
    bool Same(const VoidPlace& other) const {
        const auto dx = x - other.x;
        const auto dy = y - other.y;
        const auto dz = z - other.z;
        return dx * dx + dy * dy + dz * dz <= kReach * kReach;
    }
};

// A place the game's own data holds, that is not a real one.
//
// The table of the groups says that a star colour stands at this place, but
// nothing is there: the game puts a placeholder in its data. The player must
// not be sent there, for there is nothing to catch.
//
// Only this place is left out, and only the star colour of it. Everything
// else that stands near it is still shown, for the other places of the map
// are real.
// One member of an enemy group, as the game tells it: the kind of the
// creature, the rarity it has now, and the place it stands at.
struct GroupMember {
    // The server slot survives filtered or reordered live member lists.
    std::int32_t memberIndex{-1};
    // The pet was caught: the group has a new one in its place.
    bool caught{};
    // The group appears only at night.
    bool night{};
    // The pet of a boss place: it is hidden for a minute after a catch.
    bool boss{};
    std::int32_t configId{};
    std::int32_t rarity{};
    std::int32_t colorfulId{};
    double position[3]{};
};

// The mark of a group: what it holds and where.
//
// The game does not give a group an id that stays the same: the same group
// is told about under different ids, and the walk of the map reaches it
// again and again. The members of it are the same every time, and they are
// what says that it is the same group.
std::string GroupMark(const std::vector<GroupMember>& members) {
    std::string mark;
    for (const auto& member : members) {
        mark += std::to_string(member.configId);
        mark += '@';
        mark += std::to_string(static_cast<long long>(member.position[0] * 100.0));
        mark += ',';
        mark += std::to_string(static_cast<long long>(member.position[1] * 100.0));
        mark += ',';
        mark += std::to_string(static_cast<long long>(member.position[2] * 100.0));
        mark += ';';
    }
    return mark;
}

// The coarse mark of a group: the kinds of its members and where it stands.
//
// The mark of a group is exact: the members of it and the places they stand
// at. But the game does not always tell about a group the same way twice:
// a member that has not spawned yet is not in the list, so the exact mark
// of the group is not the same both times, and the group would be held
// twice.
//
// The coarse mark does not have that trouble: the kinds of the members and
// the place of the group are the same both times. Two groups of the same
// kinds at the same place are one group.
std::string CoarseMark(const std::vector<GroupMember>& members) {
    std::string mark;
    double x = 0.0, y = 0.0, z = 0.0;
    std::vector<std::int32_t> kinds;
    kinds.reserve(members.size());
    for (const auto& member : members) {
        kinds.push_back(member.configId);
        x += member.position[0];
        y += member.position[1];
        z += member.position[2];
    }
    if (kinds.empty()) return mark;
    x /= static_cast<double>(kinds.size());
    y /= static_cast<double>(kinds.size());
    z /= static_cast<double>(kinds.size());
    // The kinds, in the order they come, and the place of the group to the
    // nearest ten metres.
    for (const auto kind : kinds) {
        mark += std::to_string(kind);
        mark += ',';
    }
    mark += '@';
    mark += std::to_string(static_cast<long long>(x * 10.0));
    mark += ',';
    mark += std::to_string(static_cast<long long>(y * 10.0));
    mark += ',';
    mark += std::to_string(static_cast<long long>(z * 10.0));
    return mark;
}

// What a group says about its rare member: which of its members is the rare
// one, and how rare it is.
struct GroupRare {
    std::int32_t index{};
    std::int32_t rarity{};
};

struct BlockedPlace {
    double x{};
    double y{};
    double z{};
};

constexpr BlockedPlace kBlockedStarColor{
    -144.87001037597656, 167.67201232910156, -769.2100219726562};
constexpr double kBlockedReach = 1.0;

// Whether the place is the one that is blocked.
bool IsBlockedPlace(double x, double y, double z) {
    const auto dx = x - kBlockedStarColor.x;
    const auto dy = y - kBlockedStarColor.y;
    const auto dz = z - kBlockedStarColor.z;
    return dx * dx + dy * dy + dz * dz <= kBlockedReach * kBlockedReach;
}

// A creature that is alive, and the rarity the game gives it.
struct AliveCreature {
    // The name of the class of the data of the creature, for the sake of the
    // dump.
    std::string dataClass;
    // The other two words the game has for the form of the creature, and
    // whether it can be caught as a pet.
    std::int32_t specialParam{};
    bool canCatch{};
    // The row of the table the creature is in, and the pet of that row.
    std::int32_t enemyId{};
    // The id the creature has in the game. It tells one creature from
    // another of the same kind, which the name does not.
    std::int32_t entityId{};
    std::int32_t petId{};
    std::int32_t specialType{};
    std::int32_t colorfulId{};
    std::string name;
    double position[3]{};
    double distance{};
};
// A managed object the plugin keeps between frames. The runtime may move it
// when it collects, so the handle is kept and the pointer is asked for every
// time it is needed.
//
// The handle is made inside the game callback and is released outside of it,
// through the service of the host, when the plugin stops. It is never
// released here: a destructor runs on the thread that stops or unloads the
// plugin, and the table of the game is not borrowed on that thread.
struct PinnedObject final {
    PinnedObject() = default;
    PinnedObject(const PinnedObject&) = delete;
    PinnedObject& operator=(const PinnedObject&) = delete;
    CabbirdIl2CppGCHandleV1 handle{};
    Object* Get(const Runtime& runtime) const {
        return handle ? runtime.Functions().il2cpp_gchandle_get_target(handle) : nullptr;
    }
    // Called inside the game callback, where the table is borrowed.
    void Set(const Runtime& runtime, Object* object) {
        const auto& functions = runtime.Functions();
        if (handle) { functions.il2cpp_gchandle_free(handle); handle = nullptr; }
        handle = object ? functions.il2cpp_gchandle_new(object, false) : nullptr;
    }
    CabbirdStatusV1 Release(const CabbirdIl2CppServiceV2* service) {
        return ReleaseOwnedHandle(service, handle);
    }
};

// A place the plugin may send the player to. The game answers a place that is
// not a number with a fault, and the zero place is the place of a row that was
// never read.
bool UsablePlace(const double* place) {
    if (!place) return false;
    if (!std::isfinite(place[0]) || !std::isfinite(place[1]) || !std::isfinite(place[2])) return false;
    return place[0] != 0.0 || place[1] != 0.0 || place[2] != 0.0;
}

// The window the words belong to.
struct Context;

// The words of the window.
//
// The words of the window do not change while the plugin runs, and the words
// with numbers in them change seldom.  They are made once and kept, for the
// window must not make a word of its own every frame.
//
// The names are the names of the localizer of the host, for the keys of the
// words are found by their names.
struct Words final {
    // The window the words belong to.
    Context* owner{};
    // The word of a window that is not there.  It is never seen, for the
    // window is always there when it draws.
    const std::string empty_;
    [[nodiscard]] const std::string& Text(std::string_view key, std::string_view fallback) const;
    [[nodiscard]] const std::string& Format(std::string_view key, std::string_view fallback,
                                            std::span<const std::string_view> arguments = {},
                                            std::string_view suffix = {}) const;
};

// A word of the window, with the numbers that are in it.
struct CachedWord final {
    // The word itself.
    std::string text;
    // The numbers it was made of, for a word whose numbers are not the ones
    // of the word that is kept must be made again.
    std::vector<std::string> arguments;
    // What is put after the word, for the window tells the buttons of the
    // table apart by it.
    std::string suffix;
};

// The word of a button of a row of the table.
//
// The word of a button must be its own, for the window tells two buttons of
// the same word apart by it.  The row it belongs to is kept with it, for the
// word is made again when another row takes its place.
struct RowWord final {
    // The row the word belongs to.  It is the number of the row in the list.
    std::int32_t id{-1};
    std::string text;
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    const CabbirdCoreServiceV1* core{};
    // The host's state directory for this plugin. It is the right place for
    // the accumulated list, because the host owns it and keeps it across
    // sessions. The host only answers this outside the game and render
    // callbacks, so it is read once while the plugin loads.
    const CabbirdPluginStateServiceV1* state{};
    std::wstring stateDirectory_;
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdConfigServiceV1* config{};
    const CabbirdInputServiceV1* input{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 catchCleanup{};
    rarityscan::petcatch::Cache catchMetadata_;
    rarityscan::petcatch::Session catchSession_;
    std::uint64_t catchLiveUuid_{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    // The storage of the host and the scheduler of the host. The record of the
    // map is a large document: it is written through the storage of the host,
    // and the write happens in the worker domain, for the game domain must
    // not do file I/O.
    const CabbirdStorageServiceV1* storage{};
    const CabbirdSchedulerServiceV1* scheduler{};
    std::mutex cacheLock_;
    std::string cachePending_;
    bool cacheWriteScheduled_{}; // guarded by cacheLock_
    std::mutex cacheIoLock_;
    ConfigSaveQueue saves;
    // The layout of the game's create monster record, and why it could not be
    // read when it could not be read.
    RecordLayout record;
    std::string recordError_;
    // The settings as they were last given to the host, so a change
    // is told apart from a setting that is only read.
    Settings saved_{};
    // The settings of the window are owned by the Render domain. The Game
    // domain reads the immutable snapshot in options instead.
    Settings settings;
    Settings uiSettings;
    Settings uiPublishedSettings;
    std::array<char, 256> keywordBuffer{};
    // The name the player searches for.
    std::array<char, 128> nameBuffer{};
    std::atomic<std::shared_ptr<const Settings>> options;
    std::atomic<std::shared_ptr<const Model>> model;
    // The words of the window.  They do not change while the plugin runs, so
    // they are made once and kept, for the window must not make a word of
    // its own every frame.  The window is the only thread that reads them.
    std::map<std::string, CachedWord, std::less<>> words_;
    // The words of the window, made once and kept.
    Words words;
    // The words of the buttons of the rows of the table.  Every button needs
    // a word of its own, for the window tells two buttons of the same word
    // apart by it, and the rows change seldom.
    std::array<RowWord, 16> teleportWords_{};
    std::array<RowWord, 16> catchWords_{};
    // The lists of the filters of the columns.  They are made every frame and
    // kept, for the window must not make a list of its own every frame.
    std::vector<std::int32_t> filterKinds_;
    std::vector<std::int32_t> filterProgress_{0, 1, 2};
    std::vector<std::int32_t> filterWorlds_;
    std::atomic<Command> command{Command::None};
    // Set when the list has to be rebuilt because the search changed.
    std::atomic_bool publishRequested{false};
    // The names of the areas, by the scene they belong to. They tell the
    // maps apart, which the bare numbers of the world ids do not.
    std::map<std::int32_t, std::string> areaNames_;
    // The name of the map the player is in.
    std::string worldName_;
    // The row a button of the list was pressed on.
    //
    // The list is rebuilt by the scan, and the number of a row is only the
    // place of it in the list at that moment: the same number stands for
    // another pet after the list is made again. So the row itself is copied
    // when the button is pressed, and the teleport and the catch are made for
    // the row that was pressed and not for the number of it.
    std::atomic<std::shared_ptr<const PendingRow>> manualRequest_;

    // The catch of a pet of the list.  The row that is wanted is asked for
    // from the window, the player is sent to it, and the game is asked to
    // catch the one that stands there.
    std::atomic<std::shared_ptr<const PendingRow>> catchRequest_;
    // The player has not been sent to the pet yet. The place of the row is the
    // place of the group, and the pet stands a little away from it: the player
    // is put on the pet itself, for the server checks the distance to the
    // place the catch names.
    std::atomic_bool catchTravelPending_{false};
    std::atomic<std::array<double, 3>> catchPosition_{{0.0, 0.0, 0.0}};
    std::atomic_llong catchDeadline_{0};
    // The catch has been asked for, and the game is asked about it until it
    // has answered.
    std::atomic_llong catchPollUntil_{0};
    // The earliest moment the catch may be made, for the game needs a moment
    // to travel to the place of the pet.
    std::atomic_llong catchEarliest_{0};
    // How many times the catch of the row has been tried so far.
    std::atomic<std::uint32_t> catchTries_{0};
    // The catch is made once and once only.  The server gives a card for
    // every request, so a second request would ask for another card.
    std::atomic_bool catchAsked_{false};
    // The row the catch is made for. The pet of it is marked as taken when
    // the server says the catch is done, for a pet that was caught is not on
    // the map any more.
    std::atomic<std::int32_t> catchObjectId_{0};
    std::atomic<std::int32_t> catchWorldId_{0};
    // The pet of the row the catch is made for, for the ten minutes the
    // place is hidden after an ordinary pet is taken.
    std::atomic<std::int32_t> catchPetId_{0};
    std::atomic<std::int32_t> catchMemberIndex_{0};
    std::atomic_bool catchBoss_{false};
    // The monster of the row the catch is made for: the number the game gives
    // the creature itself, the row of the table it is of, and its rarity. The
    // catch takes that monster and no other.
    std::atomic<std::int32_t> catchEntityId_{0};
    std::atomic<std::int32_t> catchConfigId_{0};
    std::atomic<std::int32_t> catchRarity_{0};
    // The native transaction state published to the unchanged capture UI.
    std::mutex catchLock_;
    std::string catchStage_{"idle"};
    std::string catchName_;
    std::string catchUuid_;
    std::string catchKey_;
    std::string catchSuccess_;
    std::string catchGuid_;
    std::string catchError_;
    CabbirdGenerationHandleV1 window{};
    // The key that starts a scan. It is bound by the host, so it stays bound
    // while the window is closed and the player is in the game.
    std::atomic<CabbirdGenerationHandleV1> scanHotkey{};
    // The window is waiting for the player to press the key that starts a
    // scan. The keys that were down when the capture began are remembered, so
    // the key that was held down to click the button is not taken for it.
    bool capturingScanKey{};
    CabbirdInputSnapshotV1 captureInput{};
    bool hotkeyError{};
    // The capture is cancelled once per attempt, so the reason is written
    // down once and not on every frame.
    bool captureNoticeLogged{};
    // A notice the window leaves for the game domain, which writes the log.
    std::atomic<std::shared_ptr<const std::string>> captureNotice_;
    Catalog catalog;
    std::array<const Method*, static_cast<std::size_t>(Call::Count)> methods_{};
    Field *mapField_{}, *localField_{}, *serverField_{}, *syncField_{}, *bornPositionField_{};
    std::int32_t worldId_{};
    std::int32_t completeState_{}, incompleteState_{};
    std::vector<std::int32_t> kinds_;
    std::vector<std::string> kindNames_;
    std::map<std::int32_t, std::uint32_t> kindCounts_;
    // The kinds that can hold a rare pet. The other kinds are the town's
    // ordinary npcs and chests: the server never tracks them one by one, so
    // they would never become known and they would keep the coverage from
    // ever reaching a hundred percent.
    bool IsPetKind(std::int32_t type) const {
        const auto name = kindNameFor(type);
        return name == "FixedEnemies" || name == "RandomEnemies" || name == "ChestEnemies" ||
            name == "Npc" || name == "NpcKiBo";
    }

    // The kinds the server tracks one by one. Only these can ever become
    // known, for the server says nothing about the rest.
    bool IsTrackedKind(std::int32_t type) const {
        const auto name = kindNameFor(type);
        return name == "FixedEnemies" || name == "RandomEnemies" || name == "ChestEnemies";
    }

    // The name of an object type, by its enum value.
    std::string kindNameFor(std::int32_t type) const {
        for (std::size_t index = 0; index < kindNames_.size(); ++index)
            if (kinds_[index] == type) return kindNames_[index];
        return "object";
    }
    std::vector<std::int32_t> entityIds_;
    std::size_t kindIndex_{}, entityIndex_{};
    bool entityLoaded_{};
    std::unordered_set<std::int32_t> seen_;
    std::vector<std::string> keywords_;
    // The keyword text the Game domain last split, so a frame that changes
    // nothing does not build the list again.
    std::string keywordsText_;
    std::vector<Target> targets_;
    Phase phase_{Phase::Stopped};
    std::uint32_t entities_{};
    std::uint32_t tick_{}, stalls_{};
    // The filter the player has just asked for. The list of a column is
    // opened after the table, for a popup belongs to the window and the table
    // has an id of its own.
    // The filter popup the window wants to open. It is set and read in the
    // Render domain only.
    std::string filterWanted_;
    // When the codex of the game was read the last time. The count of the
    // catches follows the game, and the game is asked now and then.
    Clock::time_point lastCatalogRead_{};
    // When the pets the player owns were read the last time. They change
    // while the game runs, and the table is asked about once a second.
    Clock::time_point lastCaughtRead_{};
    std::uint32_t remoteGroups_{}, remoteRareGroups_{}, storePets_{}, mapIdCount_{};
    // How many rare pets the server has told about, and how often the nodes
    // have been read.
    std::uint32_t storeListCount_{}, specialReads_{};
    // The pets the walk over the map has found. They are counted apart, for
    // the same pet is seen again from the next place.
    std::set<std::int32_t> sweepPets_;
    // The rare ones the walk has found. They are counted apart, for the
    // same one is seen again from the next place.
    std::set<std::int32_t> sweepRareIds_;
    // The state of every object the server has told about. A row that comes
    // from the table of the groups does not know whether the pet of it was
    // caught, and this is where it learns it.
    std::map<std::pair<std::int32_t, std::int32_t>, std::string> objectCompletion_;
    // The nearest pet of every kind that is alive around the player. The
    // rows of the map show the place of the group, and the pets of a group
    // stand around it: when the player stands near a group, the place of the
    // pet is known, and the row is corrected with it.
    std::map<std::int32_t, AliveCreature> nearestByPet_;
    // The groups whose rare member is gone. The group says itself which of
    // its members is the rare one, and when that member is not among the
    // units it has, the rare pet of it was caught.
    // The groups whose rare pet was caught: the group says which of its
    // members is the rare one, and that member is not there any more.
    // The key carries the map.
    std::set<std::pair<std::int32_t, std::int32_t>> caughtGroupIds_;
    // The members of every group the walk has reached. The group says where
    // each of its members stands, so this is the truth about the group, and
    // the tables of the map are only what the group would hold.
    //
    // It is kept when the walk is over, for the walk is what reaches the
    // groups that are far away.
    //
    // The key is the id of the group, and the mark of it is kept beside it:
    // the game tells about the same group under different ids, and the mark
    // is what says that it is the same one. The group is then held once.
    //
    // The key of it carries the map as well: the same number stands for a
    // different group on another map, and the two are both of them.
    std::map<std::pair<std::int32_t, std::int32_t>, std::vector<GroupMember>> groupMembers_;
    // The mark of every group that is held. The key carries the map too.
    std::map<std::pair<std::int32_t, std::string>, std::pair<std::int32_t, std::int32_t>> groupMarks_;
    // The coarse mark of every group that is held: the kinds of its members
    // and where it stands.
    std::map<std::pair<std::int32_t, std::string>, std::pair<std::int32_t, std::int32_t>> coarseMarks_;
    // What every group says about its rare member. The key carries the map.
    std::map<std::pair<std::int32_t, std::int32_t>, GroupRare> groupRares_;
    // The groups the game says are created around the player, and the place
    // the player stands. A group that is near the player and is not among
    // them is a group the game has taken away, and the only thing that takes
    // a pet away is the player.
    std::set<std::int32_t> liveGroupIds_{};
    double playerPosition_[3]{};
    bool playerKnown_{};
    // The count of the creatures the last reading found, and how long it has
    // not changed.
    std::uint32_t sweepAliveLast_{}, sweepAliveStable_{};
    // The whole-map pet walk.
    std::vector<std::size_t> wholeMapKinds_;
    std::vector<std::int32_t> wholeMapIds_;
    std::set<std::int32_t> wholeMapIdsSet_;
    std::uint32_t wholeMapIdCount_{};
    std::size_t wholeMapKindIndex_{}, wholeMapIndex_{}, lastWholeMapLogIndex_{};
    bool wholeMapGathering_{true}, wholeMapDone_{};
    // How often the map was not ready in a row.  The scan waits for it, for
    // the player may be travelling to another part of it.
    std::uint32_t mapStalls_{};
    bool entitiesScanned_{}, specialScanned_{};
    // The groups of the server's cache that are already in the list.
    std::set<std::int32_t> remoteListed_;
    // The server's cache of the objects is to be read again.
    bool remoteWanted_{};
    // The pet that is to be brought to the player, named rather than pointed
    // at: a managed object does not survive between the frames, so the pet is
    // looked up again when the time comes.
    // The pets whose name could not be resolved, and why.
    std::uint32_t wholeMapScanned_{}, wholeMapWithServer_{}, wholeMapNoServer_{}, wholeMapNoSync_{},
        wholeMapWithSpecial_{}, wholeMapRare_{}, wholeMapHaveSpecial_{}, wholeMapWithResults_{},
    wholeMapRollRare_{},
        wholeMapCompleted_{}, wholeMapIncomplete_{}, wholeMapInactive_{}, wholeMapActive_{};
    // The types of the rolls that are rows of the table of the groups, and
    // the ones that are not.
    std::uint32_t wholeMapRollTypes_{}, wholeMapRollTypesUnknown_{}, wholeMapRollAsked_{};
    std::map<std::int32_t, std::uint32_t> wholeMapStates_;
    std::map<std::string, std::uint32_t> wholeMapSyncClasses_;
    std::map<std::int32_t, std::uint32_t> wholeMapResultValues_;
    // The keys of the rolls, for a key says which member of the group the
    // roll was about.
    std::map<std::uint32_t, std::uint32_t> wholeMapResultKeys_;
    std::map<std::int32_t, MapNode> nodes_;
    std::set<std::int32_t> appearanceSeen_;
    std::set<std::int32_t> rareSeen_;
    // Object ids may be reused in different worlds.
    std::set<std::pair<std::int32_t, std::int32_t>> takenIds_;
    bool petStoreProbed_{};
    bool storeProbeLogged_{};
    bool storeNamesLogged_{};
    bool storeFoundLogged_{};
    bool namesLogged_{};
    bool catalogProbeLogged_{};
    // The store of the pets the player owns, and the store of the rare pets
    // on the map. They do not change while the game runs.
    PinnedObject petStore_;
    // Every caught pet id and the feature it carries.
    std::set<std::int32_t> caughtConfigIds_;
    std::map<std::int32_t, std::uint32_t> caughtFeatures_;
    // How many caught pets carry each feature.
    std::map<std::uint32_t, std::uint32_t> featureCounts_;
    // How many caught pets carry each rarity.
    std::map<std::uint32_t, std::uint32_t> specialCounts_;
    // The rarity flags of every caught pet, by the pet's id.
    std::map<std::int32_t, CaughtRarity> caughtRarityFlags_;
    // What the codex of the game says about every kind of pet: the level it
    // has reached and the experience it has. This is the count of the
    // catches, said by the game itself.
    std::map<std::int32_t, std::pair<std::int32_t, std::int32_t>> catalogInfo_;
    // How many times a kind of pet may be reported to the codex. That is
    // the number the game counts the rewards by.
    std::map<std::int32_t, std::int32_t> petReportTimes_;
    std::set<std::int32_t> mapTargetsSeen_;
    // Every pet the server has ever told us about, kept across scans: the
    // server sends an area's objects only once, so the list of the whole map
    // is built by walking the map.
    // The pets the server has told us about. The key carries the map as well
    // as the object: the same object id stands for a different pet on another
    // map, and one must not overwrite the other.
    std::map<std::pair<std::int32_t, std::int32_t>, Target> known_;
    // How many of the known pets the server has marked as taken.
    std::uint32_t rareGone_{};
    std::vector<Target> nodeTargets_;
    // The rare pets that are alive right now. The map's nodes only carry the
    // place where a pet may be born, so the pet in front of the player is only
    // known to the game itself.
    std::vector<Target> liveTargets_;
    // The rare pets of the enemy groups of the map. The groups are known the
    // whole time, and the game keeps the rare appearance of a group in its
    // own tables.
    std::vector<Target> groupTargets_;
    std::uint32_t groupRareCount_{};
    // How far the live groups stand from the player, and how they are spread.
    // How many objects were asked for their server state, how many had one,
    // and how many of them held a rare member.
    std::uint32_t serverAsked_{};
    std::uint32_t serverHit_{};
    std::uint32_t serverRare_{};
    // The groups the server says hold nothing at all. They are not groups
    // of pets, and a row of one of them sends the player to an empty place.
    std::uint32_t emptyGroups_{};
    // The groups the walk has come to. A group it came to and found no
    // member in holds no pet, and a row of it sends the player to an empty
    // place.
    //
    // The answer is about one day only: the rare pets are new every day, so
    // a group that holds nothing today may hold one tomorrow.
    // The groups the walk has come to. The key carries the map.
    std::set<std::pair<std::int32_t, std::int32_t>> visitedGroups_;
    // The map that came with the plugin: the places of the pets of every
    // map. It is the base of the record, and the walk of the map adds to it.
    bool mapDataLoaded_{};
    // The directory the plugin is in. The host only answers it while the
    // plugin loads, so it is kept.
    std::string pluginDirectory_;
    // The groups the map of the plugin holds.
    std::uint32_t mapDataGroups_{};
    // The groups the record of the map holds. The record of the sessions is
    // wider than the map, and the walk is only after the groups of the map.
    std::set<std::pair<std::int32_t, std::int32_t>> mapDataGroupKeys_;
    // The places of the map that were found empty, and the moment the row of
    // each is shown again. The game fills a place again ten minutes after its
    // pet was taken, so a row of an empty place is hidden for that long and
    // no longer: the pet of it comes back, and a row that was lost for good
    // would be a place the player can never find again. The key is the map,
    // the object and the kind of the pet.
    std::map<std::string, ULONGLONG> emptyUntil_;
    // The objects whose pet is gone although the object still stands on the
    // map: a group whose rare member is gone, and a creature that was caught.
    // The only thing that takes a pet away is the player, so a place that was
    // read once is remembered for good. The key carries the map, and for a pet
    // of a group it carries the pet itself, so that one catch does not hide
    // the other pets of the group.
    // The day the record of the walk was made.
    std::string cacheDay_;
    std::uint32_t spawnResetHour_{4}, spawnResetUtcOffsetMinutes_{480};
    // The walk is asked to forget everything it has read, so that the map
    // can be read again from the beginning.
    std::atomic_bool clearMap_{};
    // The living pets and the enemy groups are read once per scan, because
    // they change while the player walks around.
    bool liveScanned_{};
    // The manager of the map, which answers where an object of the map stands.
    PinnedObject mapManager_;
    // How many enemy groups the game knows, and how many of them hold a rare
    // pet.
    std::uint32_t liveCount_{};
    std::uint32_t liveRareCount_{};
    std::map<std::int32_t, Vector3> positionCache_;
    // The object type of every object of the map, by its id.
    std::map<std::int32_t, std::int32_t> objectKind_;
    // Every pet object the map has revealed. The map streams in, so this grows
    // while the player moves and the count is only meaningful accumulated.
    std::set<std::int32_t> petIds_;
    std::uint32_t petTotal_{}, petKnown_{};
    // The kinds the server tracks one by one, and the ones it has told about.
    std::uint32_t trackedTotal_{}, trackedKnown_{};
    // The groups the walk has come to and found no pet in.
    std::uint32_t trackedEmpty_{};
    // How far the game shows the enemies around the player, in metres.
    std::int32_t aoiRange_{};
    // The whole area of interest, and the distance at which an enemy is not
    // drawn at all.  The one above is the distance at which an enemy is still
    // drawn in full.
    std::int32_t aoiVisibleRange_{};
    std::int32_t aoiInvisibleDist_{};
    // How many objects the table of the map could place, and how many it
    // could not.
    std::uint32_t tablePositions_{}, tableMisses_{};
    // The side of a piece of the map. It is about as wide as the piece the
    // game shows around the player at once.
    double cellSize_{50.0};
    // The index of the kind an object belongs to, or -1.
    std::int32_t kindIndexOf(std::int32_t objectId) const {
        const auto found = objectKind_.find(objectId);
        if (found == objectKind_.end()) return -1;
        for (std::size_t index = 0; index < kinds_.size(); ++index)
            if (kinds_[index] == found->second) return static_cast<std::int32_t>(index);
        return -1;
    }
    std::vector<AreaRow> areas_;
    std::vector<AreaRow> cells_;
    Sweep sweep_{Sweep::Idle};
    // The window reads the sweep and asks for its end without touching the
    // places of the walk: those belong to the game thread.
    std::atomic_bool sweepRunning_{false};
    std::atomic_bool sweepStopRequested_{false};
    std::atomic_size_t sweepTotal_{0};
    // The settings the game thread reads: the window writes the settings, and
    // the two threads must not read and write them at the same time.
    std::atomic_bool collectiblesOn_{false};
    std::mutex cacheDayMutex_;
    std::vector<SweepPoint> sweepPoints_;
    // The place the player stood when the sweep began, so the player can be
    // put back when it is over.
    std::array<double, 3> sweepOrigin_{};
    bool sweepHasOrigin_{};
    std::atomic_bool sweepStartRequested_{};
    // The walk is after the groups the map has not been read at yet.
    std::atomic_bool sweepNightRequested_{};
    // Whether the walk is only after the pets that appear at night.
    bool sweepNight_{};
    std::atomic_bool sweepGoBack_{};
        // How often every area was visited: an area that is still not covered
    // after a visit gets a second chance.
    std::map<std::int64_t, std::uint32_t> sweepVisits_;
    // The walk of a step of the sweep does not walk the map again.
    bool sweepStep_{};
    std::atomic_size_t sweepIndex_{};
    std::uint32_t sweepWaited_{}, sweepLastPollFrame_{};
    std::uint32_t sweepWait_{};
    // Whether the game has been told to write its messages into its log.
    // Whether the game is loading a new area. The game says it itself: the
    // flow of the transfer runs while the new area is loaded, and the groups
    // of that area are not there before it is over.
    bool loading_{};
    // The groups that did not say what they hold, over the whole walk.
    std::uint32_t sweepSilent_{};
    // The extra wait for them, at this place.
    std::uint32_t sweepSilentWait_{};
    std::uint32_t sweepLastKnown_{}, sweepIdle_{};
    // The groups that have answered, and the ones that are still waiting.
    std::map<std::int32_t, bool> sweepRolled_;
    // The groups the server has rolled the rarity of. The server does it only
    // when the player stands near the group, so this is what says whether a
    // walk has reached what it was after.
    std::map<std::int32_t, bool> wholeMapRolled_;
    // How many groups of the current place are still waiting.
    std::uint32_t sweepPending_{};
    // How many groups have answered, and how many places had groups that did
    // not answer in time.
    std::uint32_t sweepRolledCount_{}, sweepUnanswered_{};
    // The route of this walk: the groups skipped as already rolled, the stops
    // added for groups a merged stop left unanswered, and when it began.
    std::uint32_t sweepSkipped_{}, sweepRetries_{};
    // Ticks the start of a sweep has waited for the sampled player position.
    std::uint32_t sweepOriginWaits_{};
    // Ticks a manual teleport or a sweep step has waited for the host to
    // sample the player: the teleport answers NOT_FOUND until it has.
    std::uint32_t manualTeleportWaits_{}, sweepTeleportWaits_{};
    std::uint64_t sweepStartTick_{};
    // The in-place read of the whole map (see prescan.hpp). Game domain only;
    // null when the profile or the host leaves it unavailable.
    std::unique_ptr<rarityscan::prescan::Prescan> prescan_;
    // The window asks for a prescan without the walk after it.
    std::atomic_bool prescanOnlyRequested_{};
    // This sweep is a prescan only: the player is never moved.
    bool sweepPrescanOnly_{};
    // Groups rolled before the prescan, to tell what it brought in.
    std::uint32_t prescanRolledBefore_{};
    // The prescan progress for the window.
    std::atomic_bool prescanRunning_{};
    std::atomic_size_t prescanDone_{}, prescanTotal_{};
    std::map<std::int32_t, std::string> enemyNames_;
    // The rarity of the kind of pet, by the pet's id. It says how rare the
    // kind is in the game, so a pet of a rare kind is worth walking to even
    // when the individual itself is an ordinary one.
    std::map<std::int32_t, std::int32_t> petRare_;
    // The roll of the server for a group: the rarity it says and the species
    // of the member that has it.
    struct Roll {
        std::int32_t type{};
        std::int32_t rarity{};
    };
    std::map<std::int32_t, Roll> wholeMapRolls_;
    // What the roll of the server says about the groups it has rolled.
    // The places that hold nothing, though the tables say there is a rare pet
    // there.
    std::vector<VoidPlace> voidPlaces_;
    // The creatures that are alive around the player.
    std::vector<AliveCreature> alive_;
    // The rare pets that are alive right now. They are the ones the player
    // can walk to at once, and the game says of each of them what it is.
    std::vector<Target> aliveTargets_;
    // Whether the game has the creatures around the player now. The creatures
    // of the area the player stands in are all of them there, whatever their
    // rarity: the server sends the area, and the game keeps the ones it has.
    // So a place of the map that has no creature now has none, and the pet of
    // it was caught or killed.
    bool aliveRead_{};
    // When the creatures around the player were read the last time. The game
    // holds a few hundred of them and every one of them costs a few reads, so
    // they are read on an interval and not on every frame of the scan.
    Clock::time_point lastAliveRead_{};
    // The last line that was said about them, so that the log does not fill
    // with the same line sixty times a second.
    std::string aliveSummary_;
    // The last list of the rare creatures that are alive, for the same reason.
    std::string aliveRareSummary_;
    // The rare pets that were found while they were alive. They are kept, for
    // the walk goes on and the ones that were found are still worth having.
    // The rare pets that were found while the player walks over the map.
    //
    // The key is the kind of the pet and the rarity of it, and not the id of
    // the creature: the game gives a creature another id every time the
    // area is loaded, so the same pet would be held once for every id it
    // was told about.
    std::map<std::tuple<std::int32_t, std::int32_t, std::int32_t>, Target> liveFound_;
    std::uint32_t aliveTotal_{}, aliveRare_{}, aliveCount_{}, aliveCatchable_{};
    // How far the game keeps the creatures around the player.
    double aliveMaxDistance_{};
    // How far the game keeps the pets around the player.
    double alivePetDistance_{};
    // The pets within fifty, a hundred and two hundred metres.
    std::uint32_t alivePetsNear20_{}, alivePetsNear35_{}, alivePetsNear50_{}, alivePetsUnder100_{};
    std::map<std::int32_t, std::vector<std::int32_t>> groupEnemies_;
    std::map<std::int32_t, std::int32_t> enemyBasePet_;
    // The enemy that stands on a unit, by the unit's id.
    std::map<std::int32_t, std::int32_t> enemyUnit_;
    // The enemy an enemy pack stands for.
    std::map<std::int32_t, std::int32_t> enemyPackEnemy_;
    std::map<std::int32_t, std::string> petNames_;
    // The number of the pet in the codex of the game, the "星临图志".
    // It is the number the player sees there, and it is the one the list is
    // sorted by.
    std::map<std::int32_t, std::int32_t> petIconography_;
    // The rarity of the kind of pet, for the rare kinds.
    // The weights of the rare forms of each kind of pet, by the form.
    std::map<std::int32_t, std::map<std::int32_t, std::int32_t>> petSpecialWeight_;
    // The categories the game keeps its collectibles in, by their id.
    std::map<std::int32_t, std::string> collectingTypes_;
    bool tablesReady_{};
    bool knownLoaded_{}, areasDone_{};
    bool recheckPending_{};
    // The follow-up scan runs once per scan the player asked for.
    bool recheckUsed_{};
    // Set when the plugin asks for a scan itself, so that the follow-up is
    // not armed again.
    bool internalScan_{};
    std::uint32_t recheckWait_{};
    std::vector<std::string> wholeMapIdKinds_;
    std::string kindName_;

    std::uint32_t appearanceNodes_{};
    bool nodesReady_{};
    std::string detail_;
};
// The word of the window for a key of the catalogue.
//
// The word is made when the key is seen for the first time, and again when
// the numbers in it are not the ones of the word that is kept.  The window
// is the only thread that reads them, for they are made there and nowhere
// else.
const std::string& Word(Context& c, std::string_view key, std::string_view fallback,
                        std::span<const std::string_view> arguments = {},
                        std::string_view suffix = {}) {
    const auto found = c.words_.find(key);
    if (found != c.words_.end() && found->second.arguments.size() == arguments.size() &&
        found->second.suffix == suffix) {
        bool same = true;
        for (std::size_t index = 0; index < arguments.size(); ++index) {
            if (found->second.arguments[index] != arguments[index]) {
                same = false;
                break;
            }
        }
        if (same) return found->second.text;
    }
    CachedWord word;
    word.arguments.reserve(arguments.size());
    for (const auto argument : arguments) word.arguments.emplace_back(argument);
    word.suffix = suffix;
    word.text = c.text.Format(key, fallback, arguments);
    word.text += suffix;
    const auto inserted = c.words_.insert_or_assign(std::string(key), std::move(word));
    return inserted.first->second.text;
}

const std::string& Words::Text(std::string_view key, std::string_view fallback) const {
    if (owner == nullptr) return empty_;
    return Word(*owner, key, fallback);
}

const std::string& Words::Format(std::string_view key, std::string_view fallback,
                                 std::span<const std::string_view> arguments,
                                 std::string_view suffix) const {
    if (owner == nullptr) return empty_;
    return Word(*owner, key, fallback, arguments, suffix);
}

bool IsVoidPlace(const Context& c, double x, double y, double z) {
    for (const auto& place : c.voidPlaces_) {
        if (place.Same({x, y, z})) return true;
    }
    return false;
}

// ---------------------------------------------------------------------------
// Runtime binding
// ---------------------------------------------------------------------------

bool ResolveMethods(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    for (std::size_t i{}; i < std::size(kShapes); ++i) {
        const auto& shape = kShapes[i];
        auto* klass = runtime.FindClassAnyImage(shape.namespaze, shape.klass);
        const auto* method = klass ? runtime.FindMethodBySignature(klass, shape.method, shape.parameters) : nullptr;
        std::uint32_t implementation{};
        if (!method || runtime.TypeName(api.il2cpp_method_get_return_type(method)) != shape.result ||
            (((api.il2cpp_method_get_flags(method, &implementation) & 0x10u) != 0) != shape.isStatic)) {
            std::ostringstream detail;
            detail << shape.namespaze << '.' << shape.klass << '.' << shape.method << " shape mismatch";
            c.detail_ = detail.str();
            return false;
        }
        c.methods_[i] = method;
    }
    const auto bind = [&](const char* ns, const char* klass, const char* name, const char* type, Field*& out) {
        auto* k = runtime.FindClassAnyImage(ns, klass);
        auto* f = k ? runtime.FindField(k, name) : nullptr;
        if (!f || runtime.TypeName(api.il2cpp_field_get_type(f)) != type || (api.il2cpp_field_get_flags(f) & 0x10u)) {
            c.detail_ = std::string(ns) + '.' + klass + '.' + name + " field unavailable";
            return false;
        }
        out = f;
        return true;
    };
    return bind("Azur.Gameplay.World.Service", "SceneService", "map", kMapService, c.mapField_) &&
        bind("Azur.Gameplay.World.Service.Map", "MapService", "m_Local", kLocalMap, c.localField_) &&
        bind("Azur.Gameplay.World.Service.Map", "MapService", "m_Server", kServerMap, c.serverField_) &&
        bind("Azur.Gameplay.World.Service.Map", "ObjectServerData", "_syncData",
            "Azur.Gameplay.World.Service.Map.SyncData", c.syncField_) &&
        bind("Azur.Gameplay.World.Service.Map", "ObjectServerData", "bornPosition",
            "UnityEngine.Vector3", c.bornPositionField_);
}

// The object-type enum is probed by name: the IL2CPP surface offers
// field lookup by name but no field enumeration, and the pet kinds are not
// known ahead of time. The class-method dump below shows the real names.
bool ResolveKinds(const Runtime& runtime, Context& c) {
    auto* kind = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "EWorldObjectType");
    if (!kind) { c.detail_ = "EWorldObjectType class unavailable"; return false; }
    const auto& api = runtime.Functions();
    for (const auto* name : kKindCandidates) {
        auto* field = runtime.FindField(kind, name);
        if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != kObjectType ||
            (api.il2cpp_field_get_flags(field) & 0x40u) == 0) continue;
        std::int32_t value{};
        api.il2cpp_field_static_get_value(field, &value);
        c.kinds_.push_back(value);
        c.kindNames_.emplace_back(name);
    }
    if (c.kinds_.empty()) { c.detail_ = "EWorldObjectType has no known literal member"; return false; }
    return true;
}

bool ResolveCompletion(const Runtime& runtime, Context& c) {
    auto* state = runtime.FindClassAnyImage("Azur.Gameplay.World.Service.Map", "EObjectServerCompleteState");
    if (!state) { c.detail_ = "EObjectServerCompleteState class unavailable"; return false; }
    const auto& api = runtime.Functions();
    // The two literals are read as the enum they are; the enum is what says
    // how wide the state of an object is.
    constexpr auto kCompleteState = "Azur.Gameplay.World.Service.Map.EObjectServerCompleteState";
    auto* complete = runtime.FindField(state, "Complete");
    auto* incomplete = runtime.FindField(state, "UnComplete");
    if (!complete || !incomplete || runtime.TypeName(api.il2cpp_field_get_type(complete)) != kCompleteState ||
        runtime.TypeName(api.il2cpp_field_get_type(incomplete)) != kCompleteState ||
        (api.il2cpp_field_get_flags(complete) & 0x40u) == 0 ||
        (api.il2cpp_field_get_flags(incomplete) & 0x40u) == 0) {
        c.detail_ = "EObjectServerCompleteState literals unavailable";
        return false;
    }
    api.il2cpp_field_static_get_value(complete, &c.completeState_);
    api.il2cpp_field_static_get_value(incomplete, &c.incompleteState_);
    return true;
}

bool WorldState(const Runtime& runtime, Context& c, Object*& world, Object*& map, Object*& local, Object*& server, Object*& manager) {
    const auto& api = runtime.Functions();
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::World)], nullptr, nullptr, world) || !world) {
        c.detail_ = "AzurWorld.get_Instance unavailable";
        return false;
    }
    Object* scene{};
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Scene)], nullptr, nullptr, scene) || !scene) {
        c.detail_ = "AzurWorld.get_service unavailable";
        return false;
    }
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapManager)], nullptr, nullptr, manager) || !manager) {
        c.detail_ = "AzurWorld.get_WorldMapMgr unavailable";
        return false;
    }
    api.il2cpp_field_get_value(scene, c.mapField_, &map);
    if (!map) { c.detail_ = "SceneService.map is null"; return false; }
    bool prepared{};
    if (!Value(runtime, c.methods_[static_cast<std::size_t>(Call::Prepared)], map, nullptr, prepared) || !prepared) {
        c.detail_ = "MapService.get_IsScenePrepared is false";
        return false;
    }
    c.mapManager_.Set(runtime, manager);
    api.il2cpp_field_get_value(map, c.localField_, &local);
    if (!local) { c.detail_ = "MapService.m_Local is null"; return false; }
    api.il2cpp_field_get_value(map, c.serverField_, &server);
    if (!server) { c.detail_ = "MapService.m_Server is null"; return false; }
    return true;
}

// ---------------------------------------------------------------------------
// Map walk
// ---------------------------------------------------------------------------

bool LoadKind(const Runtime& runtime, Context& c, Object* local) {
    c.entityIds_.clear();
    c.entityIndex_ = 0;
    std::int32_t kind = c.kinds_[c.kindIndex_];
    void* args[]{&kind};
    Object* ids{};
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Objects)], local, args, ids) || !ids) {
        c.detail_ = "LocalMap.GetObjectsIdByType failed";
        return false;
    }
    Root root(runtime, ids);
    std::int32_t count{};
    if (!root.get() || !Value(runtime, Member(runtime, root.get(), "get_Count", {}, "System.Int32"), root.get(), nullptr, count) || count < 0) {
        c.detail_ = "LocalMap object list get_Count failed";
        return false;
    }
    const auto* item = Member(runtime, root.get(), "get_Item", {"System.Int32"}, "System.Int32");
    for (std::int32_t i{}; i < count; ++i) {
        std::int32_t id{};
        void* indexArgs[]{&i};
        if (!Value(runtime, item, root.get(), indexArgs, id)) break;
        if (id > 0) c.entityIds_.push_back(id);
    }
    c.entities_ += static_cast<std::uint32_t>(count);
    c.kindCounts_[kind] += static_cast<std::uint32_t>(count);
    c.entityLoaded_ = true;
    return true;
}

const TypeRow* TypeOf(const Catalog& catalog, std::int32_t typeId) {
    const auto& types = catalog.Types();
    const auto found = types.find(typeId);
    return found == types.end() ? nullptr : &found->second;
}

// Both names must refer to the same individual, even when the pet table is incomplete.
std::string PetNameOf(const Context& c, std::int32_t petId, std::int32_t enemyId = 0) {
    if (petId) {
        const auto pet = c.petNames_.find(petId);
        if (pet != c.petNames_.end() && !pet->second.empty()) return pet->second;
    }
    if (!enemyId) return {};
    const auto enemy = c.enemyNames_.find(enemyId);
    return enemy == c.enemyNames_.end() ? std::string{} : enemy->second;
}

// The walk reports three outcomes: it made progress, it hit a transient
// condition (the map is not ready yet), or it hit a fatal one. A transient
// condition is retried; a fatal one ends the run with its reason. Neither may
// stall silently -- the UI shows whatever the last published state says.
enum class Walk { Progress, Retry, Fatal };

// The rarity of a wild pet is rolled per individual and lives on the entity's
// own data object (MonsterData). The host's entity set publishes that object's
// address together with the entity's name and world position, so the rarity is
// one managed getter away -- and no map row has to be walked at all.
// The whole-map list. The game's own map UI keeps it: MapStore.m_specialPets
// holds one entry per rare wild pet on the current map, with the map object
// id, the rolled rarity type and the pet id -- no loading of the object
// needed, which is what makes it a MAP list instead of a visible-area list.
//
// The store lives in the UI store registry (StoreManager's type dictionary),
// and StoreManager is a singleton, so both are reachable by name.
template <class Key = std::int32_t, class Fn>
bool ForEachIntDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit);

Walk ScanRemoteSpecialPets(const Runtime& runtime, Context& c, Object* mapService, Object* server,
    Object* mapManager);
Walk ScanRemoteOnly(const Runtime& runtime, Context& c);
Walk ReadSpecialPetList(const Runtime& runtime, Context& c);
Walk ReadSpecialPetNodes(const Runtime& runtime, Context& c);
void BuildNameTables(const Runtime& runtime, Context& c);
std::string RarePetName(const Runtime& runtime, Context& c, std::int32_t objectId, std::int32_t specialIndex);
std::string PetName(const Runtime& runtime, Context& c, std::int32_t objectId, std::int32_t specialIndex);
std::int32_t RarePetId(const Runtime& runtime, Context& c, std::int32_t objectId, std::int32_t specialIndex,
    Json* chain);
std::int32_t ResolveRareEnemy(const Runtime& runtime, Context& c, std::int32_t objectId,
    std::int32_t specialIndex, Json* chain);
std::int32_t GroupEnemyAt(const Context& c, std::int32_t groupId, std::int32_t specialIndex, Json* chain);
RarityFlags FlagsOfMapRarity(std::int32_t rarity);
CaughtRarity RarityOf(const Context& c, std::int32_t petId);
void ProbePetStores(const Runtime& runtime, Context& c);
void ReadCaughtPets(const Runtime& runtime, Context& c);

Walk ScanSpecialPets(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *mapManager{};
    if (!WorldState(runtime, c, world, map, local, server, mapManager)) {
        c.detail_ = "map not prepared";
        return Walk::Retry;
    }
    // (2) the game's own map list of rare wild pets.
    //
    // The list is read again on every scan. The server sends it when the rare
    // pets spawn, and that is long after the first scan, so a list that is
    // read once is a list that is empty for the rest of the game.
    const auto before = c.storeListCount_;
    if (ReadSpecialPetList(runtime, c) == Walk::Fatal) {
        c.detail_ = "map store unavailable: " + c.detail_;
    }
    // (2b) the same list as map nodes: names and positions included.
    //
    // The nodes are read again when the list has grown, for the nodes are the
    // ones that carry the name and the place of a rare pet.
    if (!c.specialScanned_ || c.storeListCount_ != before || (++c.specialReads_ % 30) == 0) {
        if (ReadSpecialPetNodes(runtime, c) == Walk::Fatal) {
            c.detail_ = "map nodes unavailable: " + c.detail_;
        }
        c.specialScanned_ = true;
    }
    // (3) the map list carries ids, not positions. The map manager knows where
    // an object is created, so the position comes from there.
    for (auto& target : c.targets_) {
        if (target.position[0] != 0.0 || target.position[1] != 0.0 || target.position[2] != 0.0) continue;
        if (!target.objectId) continue;
        std::int32_t id = target.objectId;
        Vector3 position{};
        bool found{};
        void* positionArgs[]{&id, &position};
        if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], mapManager, positionArgs, found) && found &&
            std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z)) {
            target.position[0] = position.x;
            target.position[1] = position.y;
            target.position[2] = position.z;
        }
    }
    return Walk::Progress;
}

// Walk a dictionary whose keys and values are both numbers.
//
// The pair the enumerator hands out is a value with two numbers in it, and it
// comes in a box. The numbers are read from the data behind the box, at the
// place they sit in it, because a field of a value cannot be read by its own
// name here: the offset of a field counts from the head of the object, and
// the data behind the box has no head.
template <class Fn>
bool ReadIntWeights(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject) return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    for (std::uint32_t guard = 0; guard < 4096; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        Root pairRoot(runtime, pair);
        // The pair is a value of the framework: its two numbers are read by
        // its own getters, so no layout of the value is written here.
        const auto* getKey = Member(runtime, pair, "get_Key", {}, "System.Int32");
        const auto* getWeight = Member(runtime, pair, "get_Value", {}, "System.Int32");
        if (!getKey || !getWeight) break;
        std::int32_t key{};
        std::int32_t weight{};
        if (!StructValue(runtime, getKey, pair, key) || !StructValue(runtime, getWeight, pair, weight)) break;
        if (!visit(key, weight)) break;
    }
    return true;
}

// Walk a dictionary of int keys and object values.
template <class Key, class Fn>
bool ForEachIntDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject) return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        Root pairRoot(runtime, pair);
        constexpr auto keyType = std::is_same_v<Key, std::uint32_t> ? "System.UInt32" : "System.Int32";
        const auto* getKey = Member(runtime, pair, "get_Key", {}, keyType);
        const auto* getValue = Member(runtime, pair, "get_Value", {});
        if (!getKey || !getValue) break;
        Key key{};
        Object* value{};
        if (!StructValue(runtime, getKey, pair, key) || !StructInvoke(runtime, getValue, pair, value)) break;
        if (!visit(key, value)) break;
    }
    return true;
}

Walk ScanRemoteSpecialPets(const Runtime& runtime, Context& c, Object* mapService, Object* server,
    Object* mapManager) {
    const auto& api = runtime.Functions();
    // The server's cache of the objects it has told about, by the scene and
    // then by the object.
    constexpr auto kServerDataCache =
        "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.Dictionary<System.Int32,"
        "Azur.Gameplay.World.Service.Map.ObjectServerData>>";
    Object* cache{};
    if (!ReadField(runtime, mapService, "m_RemoteServerDataCache", kServerDataCache, cache)) {
        c.detail_ = "MapService.m_RemoteServerDataCache unavailable"; return Walk::Fatal;
    }
    if (!cache) { c.detail_ = "MapService.m_RemoteServerDataCache is null"; return Walk::Fatal; }

    std::uint32_t groups = 0, rareGroups = 0;
    ForEachIntDictionary(runtime, cache, [&](std::int32_t , Object* inner) -> bool {
        if (!inner) return true;
        ForEachIntDictionary(runtime, inner, [&](std::int32_t objectId, Object* serverData) -> bool {
            if (!serverData) return true;
            ++groups;
            // Whether the group is resolved. The server keeps the state of
            // every object it has told about, and a group that was resolved
            // is one whose rare pet was caught.
            //
            // The map of the world does not hold it any more: a caught pet
            // is taken off the map, so the walk over the map never comes to
            // it. The server's own cache does, and this is where the state of
            // it is read.
            {
                bool done = false;
                Object* state{};
                std::int32_t completionId = objectId;
                void* completionArgs[]{&completionId};
                const auto* completion = c.methods_[static_cast<std::size_t>(Call::Completion)];
                if (server && completion &&
                    Invoke(runtime, completion, server, completionArgs, state) && state) {
                    const auto* storage = api.il2cpp_object_unbox(state);
                    if (storage) {
                        std::int32_t raw{};
                        std::memcpy(&raw, storage, sizeof(raw));
                        if (raw == c.completeState_) done = true;
                    }
                }
                if (done) c.takenIds_.emplace(c.worldId_, objectId);
            }
            Object* sync{};
            api.il2cpp_field_get_value(serverData, c.syncField_, &sync);
            if (!sync) return true;
            auto* syncClass = const_cast<Class*>(api.il2cpp_object_get_class(sync));
            const auto* specialTypeMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialType", {});
            if (!specialTypeMethod) return true;
            std::int32_t specialType{};
            if (!Value(runtime, specialTypeMethod, sync, nullptr, specialType) || specialType == 0) return true;
            ++rareGroups;

            std::int32_t specialIndex{}, specialValue{}, colorfulId{};
            const auto* indexMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialIndex", {});
            const auto* valueMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialValue", {});
            const auto* colorfulMethod = runtime.FindMethodBySignature(syncClass, "get_ColorfulId", {});
            if (indexMethod) Value(runtime, indexMethod, sync, nullptr, specialIndex);
            if (valueMethod) Value(runtime, valueMethod, sync, nullptr, specialValue);
            if (colorfulMethod) Value(runtime, colorfulMethod, sync, nullptr, colorfulId);


            // The rare one is the group member at SpecialIndex.
            std::int32_t rareId = 0;
            const auto* allMethod = runtime.FindMethodBySignature(syncClass, "get_AllEnemies", {});
            Object* list{};
            if (allMethod && Invoke(runtime, allMethod, sync, nullptr, list) && list) {
                Root listRoot(runtime, list);
                std::int32_t count{};
                Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(), nullptr, count);
                const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
                if (item && specialIndex >= 0 && specialIndex < count) {
                    std::int32_t member{};
                    void* indexArgs[]{&specialIndex};
                    if (Value(runtime, item, listRoot.get(), indexArgs, member)) rareId = member;
                }
            }
            if (rareId <= 0) return true;
            // A group that is already in the list is left alone, for the
            // cache is read again after every walk.
            if (!c.remoteListed_.insert(objectId).second) return true;

            Vector3 position{};
            bool found{};
            void* positionArgs[]{&rareId, &position};
            if (!Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], mapManager, positionArgs, found) || !found) return true;
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) return true;

            Target target;
            target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
            target.objectId = rareId;
            target.groupId = objectId;
    target.worldId = c.worldId_;
            target.groupId = objectId;
            target.specialType = specialType;
            target.specialValue = specialValue;
            target.colorfulId = colorfulId;
            target.rarity = RarityLabel(c.text, specialType);
            target.category = target.rarity;
            target.kind = "map";
            target.position[0] = position.x;
            target.position[1] = position.y;
            target.position[2] = position.z;
            c.nodeTargets_.push_back(std::move(target));
            ++c.entities_;
            return true;
        });
        return true;
    });
    c.remoteGroups_ = groups;
    c.remoteRareGroups_ = rareGroups;
    return Walk::Progress;
}

// The reading of the server's cache of the objects it has told about.
//
// The server sends the objects of a piece of the map when the player arrives
// there, and they land in this cache. So it is read again after every walk,
// for that is where the new rolls are.
Walk ScanRemoteOnly(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *mapManager{};
    if (!WorldState(runtime, c, world, map, local, server, mapManager)) {
        c.detail_ = "map not prepared";
        return Walk::Retry;
    }
    return ScanRemoteSpecialPets(runtime, c, map, server, mapManager);
}

// Read the special-pet list into the target table. The static chain the game
// itself uses: AzurWorld.get_MapMgr() -> MapManager.GetMapStore() ->
// MapStore.m_specialPets.
Walk ReadSpecialPetList(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    auto* azurWorld = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getMapMgr = azurWorld ? runtime.FindMethodBySignature(azurWorld, "get_MapMgr", {}) : nullptr;
    Object* manager{};
    if (!getMapMgr || !Invoke(runtime, getMapMgr, nullptr, nullptr, manager) || !manager) {
        c.detail_ = "AzurWorld.get_MapMgr unavailable";
        return Walk::Fatal;
    }
    auto* managerClass = const_cast<Class*>(api.il2cpp_object_get_class(manager));
    const auto* getStore = runtime.FindMethodBySignature(managerClass, "GetMapStore", {});
    Object* mapStore{};
    if (getStore) Invoke(runtime, getStore, manager, nullptr, mapStore);
    if (!mapStore) {
        const auto* getStoreProperty = runtime.FindMethodBySignature(managerClass, "get_mapStore", {});
        if (getStoreProperty) Invoke(runtime, getStoreProperty, manager, nullptr, mapStore);
    }
    if (!mapStore) { c.detail_ = "MapManager.GetMapStore returned null"; return Walk::Fatal; }
    Object* list{};
    // The list the game keeps of the rare wild pets, and the copy of it the
    // game made before it corrected the first one.
    constexpr auto kSpecialPets = "System.Collections.Generic.List<Protocal.Cs.WorldSpecialMonster>";
    if (!ReadField(runtime, mapStore, "m_specialPets", kSpecialPets, list)) {
        c.detail_ = "MapStore.m_specialPets unavailable"; return Walk::Fatal;
    }
    if (!list && !ReadField(runtime, mapStore, "m_specialPets_sunc", kSpecialPets, list)) {
        c.detail_ = "MapStore.m_specialPets_sunc unavailable"; return Walk::Fatal;
    }
    if (!list) { c.detail_ = "MapStore.m_specialPets is null"; return Walk::Fatal; }

    Root listRoot(runtime, list);
    std::int32_t count{};
    if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(), nullptr, count) || count < 0) {
        c.detail_ = "special pet list get_Count failed";
        return Walk::Fatal;
    }
    const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "Protocal.Cs.WorldSpecialMonster");
    if (!item) { c.detail_ = "special pet list get_Item unavailable"; return Walk::Fatal; }
    c.storePets_ = count;
    c.storeListCount_ = static_cast<std::uint32_t>(count);

    for (std::int32_t index = 0; index < count; ++index) {
        Object* monster{};
        void* indexArgs[]{&index};
        if (!Invoke(runtime, item, listRoot.get(), indexArgs, monster) || !monster) continue;
        auto* monsterClass = const_cast<Class*>(api.il2cpp_object_get_class(monster));
        std::uint32_t objectId{}, specialType{}, petId{}, mapId{}, groupId{}, memberIndex{};
        const auto read = [&](const char* name, std::uint32_t& out) {
            const auto* getter = runtime.FindMethodBySignature(monsterClass, name, {});
            if (getter) Value(runtime, getter, monster, nullptr, out);
        };
        read("get_objId", objectId);
        read("get_specialType", specialType);
        read("get_petId", petId);
        read("get_mapId", mapId);
        read("get_groupId", groupId);
        read("get_index", memberIndex);
        if (!specialType) continue;

        // Every pet the server has state for is listed, ordinary ones too: the
        // rarity is what the filter is for, and the whole list is what makes
        // the rarity readable against the game.
        if (!c.mapTargetsSeen_.insert(objectId).second) continue;

        Target target;
        target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
        target.objectId = static_cast<std::int32_t>(objectId);
        target.petId = static_cast<std::int32_t>(petId);
    target.worldId = c.worldId_;
        target.petId = static_cast<std::int32_t>(petId);
        target.groupId = static_cast<std::int32_t>(groupId);
        target.specialType = static_cast<std::int32_t>(specialType);
        target.rarity = RarityLabel(c.text, static_cast<std::int32_t>(specialType));
        target.category = target.rarity;
        target.kind = "map";
        c.nodeTargets_.push_back(std::move(target));
        ++c.entities_;
    }
    return Walk::Progress;
}

// The game's own whole-map list of special pets: MapManager.GetAllSpecialPetNode
// returns the map nodes for the rare wild pets, and a map node already carries
// the localized name and the map position.
Walk ReadSpecialPetNodes(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    // The nodes are read again, so the ones of the last reading are taken
    // away first: the list is built from the beginning every time.
    if (c.entities_ >= c.nodeTargets_.size()) c.entities_ -= static_cast<std::uint32_t>(c.nodeTargets_.size());
    c.nodeTargets_.clear();
    auto* azurWorld = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    const auto* getMapMgr = azurWorld ? runtime.FindMethodBySignature(azurWorld, "get_MapMgr", {}) : nullptr;
    Object* manager{};
    if (!getMapMgr || !Invoke(runtime, getMapMgr, nullptr, nullptr, manager) || !manager) {
        c.detail_ = "AzurWorld.get_MapMgr unavailable";
        return Walk::Fatal;
    }
    auto* managerClass = const_cast<Class*>(api.il2cpp_object_get_class(manager));
    const auto* getNodes = runtime.FindMethodBySignature(managerClass, "GetAllSpecialPetNode",
        {"System.Int32", "System.Boolean"});
    if (!getNodes) { c.detail_ = "MapManager.GetAllSpecialPetNode unavailable"; return Walk::Fatal; }

    // Which map id the big map passes is a Lua-side detail. The map store's
    // own mark dictionary is keyed by map id, so its keys are the real ids.
    std::vector<std::int32_t> candidates{0};
    {
        Object *world{}, *map{}, *local{}, *server{}, *mapManager{};
        if (WorldState(runtime, c, world, map, local, server, mapManager)) {
            std::int32_t worldId{};
            if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::WorldId)], world, nullptr, worldId) && worldId > 0)
                candidates.push_back(worldId);
        }
    }
    // The map store's mark dictionary: its keys are the map ids the game knows.
    Object* mapStore{};
    {
        auto* storeWorld = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
        const auto* getStoreMgr = storeWorld ? runtime.FindMethodBySignature(storeWorld, "get_MapMgr", {}) : nullptr;
        Object* storeManager{};
        if (getStoreMgr && Invoke(runtime, getStoreMgr, nullptr, nullptr, storeManager) && storeManager) {
            auto* storeManagerClass = const_cast<Class*>(api.il2cpp_object_get_class(storeManager));
            const auto* getStore = runtime.FindMethodBySignature(storeManagerClass, "GetMapStore", {});
            if (getStore) Invoke(runtime, getStore, storeManager, nullptr, mapStore);
            if (!mapStore) {
                const auto* getStoreProperty = runtime.FindMethodBySignature(storeManagerClass, "get_mapStore", {});
                if (getStoreProperty) Invoke(runtime, getStoreProperty, storeManager, nullptr, mapStore);
            }
        }
    }
    if (mapStore) {
        // The marks of the big map, by the map and then by the point.
        Object* marks{};
        ReadField(runtime, mapStore, "m_markInfoDic",
            "System.Collections.Generic.Dictionary<System.UInt32,System.Collections.Generic.Dictionary<System.UInt32,"
            "Lens.Gameplay.UI.MapPointItem>>", marks);
        if (marks) {
            ForEachIntDictionary<std::uint32_t>(runtime, marks, [&](std::uint32_t mapId, Object*) -> bool {
                if (mapId <= INT32_MAX) candidates.push_back(static_cast<std::int32_t>(mapId));
                return true;
            });
        }
    }
    // Distinct, and capped: the mark dictionary can hold many maps.
    {
        std::sort(candidates.begin(), candidates.end());
        candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());
        if (candidates.size() > 256) candidates.resize(256);
    }
    c.mapIdCount_ = static_cast<std::uint32_t>(candidates.size());

    std::size_t total = 0;
    for (const auto candidate : candidates) {
        for (int flag = 0; flag < 2; ++flag) {
            auto mapId = candidate;
            auto showAll = flag != 0;
            void* args[]{&mapId, &showAll};
            std::int32_t specialCount = 0;
            Object* specialList{};
            {
                if (Invoke(runtime, getNodes, manager, args, specialList) && specialList) {
                    Root specialRoot(runtime, specialList);
                    Value(runtime, Member(runtime, specialRoot.get(), "get_Count", {}, "System.Int32"), specialRoot.get(), nullptr, specialCount);
                }
            }
            if (specialCount == 0) continue;
            total += static_cast<std::size_t>(specialCount);

            Root specialRoot(runtime, specialList);
            const auto* item = Member(runtime, specialRoot.get(), "get_Item", {"System.Int32"}, "Lens.Gameplay.UI.MapNodeBase");
            if (!item) continue;

            // One point of this map is enough to travel to it: the game needs

            for (std::int32_t index = 0; index < specialCount; ++index) {
                Object* node{};
                void* indexArgs[]{&index};
                if (!Invoke(runtime, item, specialRoot.get(), indexArgs, node) || !node) continue;
                auto* nodeClass = const_cast<Class*>(api.il2cpp_object_get_class(node));

                const auto readInt = [&](const char* name) -> std::int32_t {
                    auto* field = runtime.FindField(nodeClass, name);
                    if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != "System.Int32" ||
                        (api.il2cpp_field_get_flags(field) & 0x10u)) return 0;
                    std::int32_t value{};
                    api.il2cpp_field_get_value(node, field, &value);
                    return value;
                };
                const auto readText = [&](const char* name) -> std::string {
                    auto* field = runtime.FindField(nodeClass, name);
                    if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != "System.String" ||
                        (api.il2cpp_field_get_flags(field) & 0x10u)) return {};
                    Object* text{};
                    api.il2cpp_field_get_value(node, field, &text);
                    if (!text) return {};
                    const auto value = runtime.ReadString(text, 256);
                    return value ? *value : std::string{};
                };
                const auto readVector = [&](const char* name, Vector3& out) -> bool {
                    auto* field = runtime.FindField(nodeClass, name);
                    if (!field || runtime.TypeName(api.il2cpp_field_get_type(field)) != "UnityEngine.Vector3" ||
                        (api.il2cpp_field_get_flags(field) & 0x10u)) return false;
                    api.il2cpp_field_get_value(node, field, &out);
                    return true;
                };

                Target target;
                target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
                target.objectId = readInt("id");
                target.petId = readInt("param");
    target.worldId = c.worldId_;
                target.petId = readInt("param");
                target.specialType = readInt("type");
                target.groupId = readInt("sceneId");
                target.rarity = RarityLabel(c.text, target.specialType);
                target.category = target.rarity;
                target.kind = "node";
                target.name = readText("name");
                if (target.name.empty()) target.name = readText("desc");
                Vector3 position{};
                if (readVector("configPos", position) && std::isfinite(position.x)) {
                    target.position[0] = position.x;
                    target.position[1] = position.y;
                    target.position[2] = position.z;
                }
                c.nodeTargets_.push_back(std::move(target));
                ++c.entities_;
            }
        }
    }
    c.storePets_ = static_cast<std::uint32_t>(total);
    return Walk::Progress;
}


// The map's node list, indexed by the object id it marks. A node carries the
// localized name and the position of the object, which is what a rare pet
// needs to show up in the list and to be teleported to.
// The pets that are alive around the player.
//
// The host publishes an entity set, but its reader looks for a field the game
// does not have in this build, so the set stays empty. The game keeps its own
// list of the pets that are alive, and that list is read here instead.
//
//   EntityManager.p_instance -> m_kiBoEntityList -> EntityHandle

// The map's node list, indexed by the object id it marks. A node carries the
// localized name and the position of the object, which is what a rare pet
// needs to show up in the list and to be teleported to.
bool BuildNodeIndex(const Runtime& runtime, Context& c, Object* mapManager, std::int32_t mapId) {
    if (c.nodesReady_) return true;
    std::vector<Object*> nodeLists;
    std::vector<std::unique_ptr<Root>> nodeRoots;
    // The method is found on the runtime class of the instance: the namespace
    // in the metadata dump does not always match the running build.
    const auto& api = runtime.Functions();
    auto* managerClass = api.il2cpp_object_get_class(mapManager);
    // Every node of the map, grouped by the kind the map shows it as. This is
    // the only place that holds the icon position of an object.
    const auto* getDict = runtime.FindMethodBySignature(managerClass, "GetMapNodeDic",
        {"System.Int32", "System.Boolean"});
    if (!getDict) { c.detail_ = "MapManager.GetMapNodeDic unavailable"; return false; }
    Object* dict{};
    bool showAll = false;
    void* args[]{&mapId, &showAll};
    if (!Invoke(runtime, getDict, mapManager, args, dict) || !dict) {
        showAll = true;
        void* other[]{&mapId, &showAll};
        if (!Invoke(runtime, getDict, mapManager, other, dict) || !dict) {
            // The grouped dictionary is not always available; the per-kind
            // node lists still carry the same nodes.
            for (const auto* listName : {"GetAllNpcNode", "GetAllSpecialPetNode", "GetAllMythicalPetNode",
                     "GetAllCollectionNode"}) {
                const auto* getList = runtime.FindMethodBySignature(managerClass, listName,
                    {"System.Int32", "System.Boolean"});
                if (!getList) continue;
                Object* list{};
                void* listArgs[]{&mapId, &showAll};
                if (Invoke(runtime, getList, mapManager, listArgs, list) && list) {
                    nodeLists.push_back(list);
                    nodeRoots.push_back(std::make_unique<Root>(runtime, list));
                    Root listRoot(runtime, list);
                    std::int32_t count{};
                    Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"),
                        listRoot.get(), nullptr, count);
                }
            }
            if (nodeLists.empty()) { c.detail_ = "MapManager.GetMapNodeDic returned null"; return false; }
        }
    }


    const auto readNodes = [&](Object* list) {
        if (!list) return;
        Root listRoot(runtime, list);
        std::int32_t count{};
        if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(),
                nullptr, count) || count <= 0) return;
        const auto* listItem = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"},
            "Lens.Gameplay.UI.MapNodeBase");
        if (!listItem) return;
        for (std::int32_t index = 0; index < count; ++index) {
            Object* node{};
            void* indexArgs[]{&index};
            if (!Invoke(runtime, listItem, listRoot.get(), indexArgs, node) || !node) continue;
            auto* nodeClass = const_cast<Class*>(api.il2cpp_object_get_class(node));
            MapNode entry;
            auto* nameField = runtime.FindField(nodeClass, "name");
            if (nameField && runtime.TypeName(api.il2cpp_field_get_type(nameField)) == "System.String" &&
                !(api.il2cpp_field_get_flags(nameField) & 0x10u)) {
                Object* text{};
                api.il2cpp_field_get_value(node, nameField, &text);
                if (text) {
                    const auto value = runtime.ReadString(text, 256);
                    if (value) entry.name = *value;
                }
            }
            auto* posField = runtime.FindField(nodeClass, "configPos");
            if (posField && runtime.TypeName(api.il2cpp_field_get_type(posField)) == "UnityEngine.Vector3" &&
                !(api.il2cpp_field_get_flags(posField) & 0x10u)) {
                api.il2cpp_field_get_value(node, posField, &entry.position);
                entry.hasPosition = std::isfinite(entry.position.x) && std::isfinite(entry.position.y) &&
                    std::isfinite(entry.position.z);
            }
            // The node's own id is the point on the big map. It is kept apart
            // from the ids the node is reachable under.
            {
                auto* ownField = runtime.FindField(nodeClass, "id");
                if (ownField && runtime.TypeName(api.il2cpp_field_get_type(ownField)) == "System.Int32" &&
                    !(api.il2cpp_field_get_flags(ownField) & 0x10u)) {
                    std::int32_t own{};
                    api.il2cpp_field_get_value(node, ownField, &own);
                    entry.pointId = own;
                }
            }
            // A node is reachable under several ids: its own, the object it
            // marks, and the scene it belongs to.
            for (const auto* name : {"id", "param", "entityId"}) {
                auto* idField = runtime.FindField(nodeClass, name);
                if (!idField || runtime.TypeName(api.il2cpp_field_get_type(idField)) != "System.Int32" ||
                    (api.il2cpp_field_get_flags(idField) & 0x10u)) continue;
                std::int32_t id{};
                api.il2cpp_field_get_value(node, idField, &id);
                if (id <= 0) continue;
                auto& slot = c.nodes_[id];
                if (slot.name.empty()) slot.name = entry.name;
                if (!slot.hasPosition && entry.hasPosition) {
                    slot.position = entry.position;
                    slot.hasPosition = true;
                }
                if (!slot.pointId && entry.pointId) slot.pointId = entry.pointId;
            }
        }
    };

    // The dictionary maps a map kind to the node list of that kind.
    if (dict) {
        ForEachIntDictionary(runtime, dict, [&](std::int32_t, Object* value) -> bool {
            readNodes(value);
            return true;
        });
    }
    for (auto* list : nodeLists) readNodes(list);

    // The map decides a group's icon by asking the game for the group's own
    // appearance record. The same call says which group holds a rare pet, and
    // it works for the whole map, not only for the loaded area.
    const auto* getAppearance = c.methods_[static_cast<std::size_t>(Call::GroupAppearance)];
    if (getAppearance) {
        for (auto& entry : c.nodes_) {
            GroupAppearance appearance{};
            if (!ReadGroupAppearance(runtime, getAppearance, entry.first, appearance)) continue;
            entry.second.hasAppearance = true;
            entry.second.specialType = appearance.specialType;
            entry.second.specialIndex = appearance.specialIndex;
            entry.second.color = appearance.color;
            entry.second.colorful = appearance.colorful;
            ++c.appearanceNodes_;
        }
    } else {
    }
    c.nodesReady_ = true;
    return true;
}

enum class SpecialSlot { Unknown, Present, Missing };

// VisibleEnemies holds slot numbers, not a dense array indexed by SpecialIndex.
// An unreadable or uninitialised list is not evidence that a pet was taken.
template <class Read>
SpecialSlot FindSpecialSlot(std::int32_t count, std::int32_t index, Read read) {
    if (index < 0 || count <= 0 || count > 64) return SpecialSlot::Unknown;
    for (std::int32_t i = 0; i < count; ++i) {
        std::int32_t slot{};
        if (!read(i, slot) || slot < 0) return SpecialSlot::Unknown;
        if (slot == index) return SpecialSlot::Present;
    }
    return SpecialSlot::Missing;
}

// The whole-map pet scan.
//
// The map object list is the same source the Collectibles plugin walks: the
// local map holds every object of the scene, grouped by object type. A wild
// pet is an enemy group; the group's server state carries the rolled rarity
// (SpecialType), which member of the group is the rare one (SpecialIndex),
// the group's members (AllEnemies) and the star colour (ColorfulId).
//
// The position comes from the server data's own born position, which is where
// the object sits on the map.
Walk ScanWholeMapPets(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *manager{};
    if (!WorldState(runtime, c, world, map, local, server, manager)) {
        c.detail_ = "map not prepared";
        return Walk::Retry;
    }
    const auto& api = runtime.Functions();

    // The current world id, needed to look the object's map row up. The game
    // has several big maps and each one has its own coordinates, so the walk
    // starts over when the player changes map.
    {
        std::int32_t worldId{};
        if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::WorldId)], world, nullptr, worldId) &&
            worldId > 0 && worldId != c.worldId_) {
            const auto before = c.worldId_;
            c.worldId_ = worldId;
            if (c.core && c.core->log) {
                const std::string detail = "RarityScanFast: the map changed, " + std::to_string(before) +
                    " -> " + std::to_string(worldId);
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
            // Another map: the ids that were gathered belong to the old one.
            c.wholeMapIds_.clear();
            c.wholeMapIdsSet_.clear();
            c.wholeMapKinds_.clear();
            c.wholeMapGathering_ = true;
            c.wholeMapDone_ = false;
            c.wholeMapIndex_ = 0;
            c.wholeMapKindIndex_ = 0;
            c.wholeMapIdCount_ = 0;
            c.wholeMapWithServer_ = 0;
            c.wholeMapRare_ = 0;
            // The marks of the rolls are of this walk alone.
            c.wholeMapRolled_.clear();
        }
    }

    // The tables that name the pets.
    BuildNameTables(runtime, c);

    // The player's caught pets, and the game's own rare pet list.
    ProbePetStores(runtime, c);

    // The enemy-group object types. A pet can also stand in the world as a
    // plain npc, so those kinds are walked too.
    static const char* const kPetKinds[] = {
        "FixedEnemies", "RandomEnemies", "ChestEnemies", "Npc", "NpcKiBo"};
    if (c.wholeMapKinds_.empty()) {
        for (std::size_t index = 0; index < c.kindNames_.size(); ++index) {
            for (const auto* wanted : kPetKinds) {
                if (c.kindNames_[index] == wanted) { c.wholeMapKinds_.push_back(index); break; }
            }
        }
        if (c.wholeMapKinds_.empty()) {
            c.detail_ = "no enemy-group object type found";
            return Walk::Fatal;
        }
    }

    // The map's node list, so a rare pet gets its name. The node lists live on
    // the big-map manager, which is a different object from the world map
    // manager that answers the position query.
    std::int32_t worldId{};
    if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::WorldId)], world, nullptr, worldId) && worldId > 0) {
        auto* azurWorld = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
        const auto* getMapMgr = azurWorld ? runtime.FindMethodBySignature(azurWorld, "get_MapMgr", {}) : nullptr;
        Object* mapMgr{};
        if (getMapMgr && Invoke(runtime, getMapMgr, nullptr, nullptr, mapMgr) && mapMgr)
            BuildNodeIndex(runtime, c, mapMgr, worldId);
    }

    // The map's own answer: every node whose group carries a rare member.
    // This is the whole-map list the game itself draws on the big map.
    for (const auto& entry : c.nodes_) {
        if (!entry.second.hasAppearance || !entry.second.specialType) continue;
        const auto& node = entry.second;
        if (c.appearanceSeen_.count(entry.first)) continue;
        c.appearanceSeen_.insert(entry.first);
        Target target;
        target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
        target.objectId = entry.first;
        target.petId = node.specialIndex;
    target.worldId = c.worldId_;
        target.petId = node.specialIndex;
        target.groupId = node.specialIndex;
        target.specialType = node.specialType;
        target.colorfulId = node.colorful;
        target.specialValue = node.color;
        target.rarity = RarityLabel(c.text, node.specialType);
        target.category = target.rarity;
        target.kind = "node";
        // The name is the name the game put on the node. The ids of the node
        // are not a name and are not shown.
        target.name = node.name;
        target.position[0] = node.position.x;
        target.position[1] = node.position.y;
        target.position[2] = node.position.z;
        c.nodeTargets_.push_back(std::move(target));
        ++c.entities_;
    }

    // The object ids of every pet kind, gathered first.
    if (c.wholeMapGathering_) {
        const auto kindIndex = c.wholeMapKindIndex_ < c.wholeMapKinds_.size() ? c.wholeMapKinds_[c.wholeMapKindIndex_] : 0;
        std::int32_t kind = kindIndex < c.kinds_.size() ? c.kinds_[kindIndex] : 0;
        void* args[]{&kind};
        Object* ids{};
        if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Objects)], local, args, ids) && ids) {
            Root idsRoot(runtime, ids);
            std::int32_t count{};
            if (Value(runtime, Member(runtime, idsRoot.get(), "get_Count", {}, "System.Int32"), idsRoot.get(), nullptr, count) && count > 0) {
                const auto* item = Member(runtime, idsRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
                if (item) {
                    for (std::int32_t index = 0; index < count; ++index) {
                        std::int32_t id{};
                        void* indexArgs[]{&index};
                        // An object can be listed under more than one kind, so
                        // the ids are unique: a pet listed twice must not show
                        // up twice in the result.
                        if (Value(runtime, item, idsRoot.get(), indexArgs, id) && id > 0 &&
                            c.wholeMapIdsSet_.insert(id).second) {
                            c.wholeMapIds_.push_back(id);
                            c.wholeMapIdKinds_.push_back(kindIndex < c.kindNames_.size()
                                ? c.kindNames_[kindIndex] : std::string("pet"));
                            c.objectKind_[id] = kind;
                            ++c.wholeMapIdCount_;
                        }
                    }
                }
            }
        }
        ++c.wholeMapKindIndex_;
        if (c.wholeMapKindIndex_ >= c.wholeMapKinds_.size()) {
            c.wholeMapGathering_ = false;
            c.wholeMapIndex_ = 0;
        }
        return Walk::Progress;
    }

    // The whole-map walk.
    //
    // The counts of the walk are of this walk alone, for they say what the
    // server has told right now. They are reset when the walk starts over.
    if (c.wholeMapIndex_ == 0) {
        c.wholeMapWithServer_ = 0;
        c.wholeMapNoServer_ = 0;
        c.wholeMapNoSync_ = 0;
        c.wholeMapWithSpecial_ = 0;
        c.wholeMapRare_ = 0;
        c.wholeMapHaveSpecial_ = 0;
        c.wholeMapWithResults_ = 0;
        c.wholeMapRolled_.clear();
        c.wholeMapResultValues_.clear();
    }
    std::uint32_t budget = 1500;
    while (budget && c.wholeMapIndex_ < c.wholeMapIds_.size()) {
        --budget;
        const auto objectId = c.wholeMapIds_[c.wholeMapIndex_++];
        const auto groupKey = std::make_pair(c.worldId_, objectId);
        if (c.core && c.core->log && (c.wholeMapIndex_ % 500 == 0)) {
            const std::string detail = "RarityScanFast: walking object " +
                std::to_string(c.wholeMapIndex_) + " of " + std::to_string(c.wholeMapIds_.size());
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        c.kindName_ = c.wholeMapIndex_ <= c.wholeMapIdKinds_.size() ? c.wholeMapIdKinds_[c.wholeMapIndex_ - 1]
            : std::string("pet");
        ++c.wholeMapScanned_;
        std::int32_t id = objectId;
        void* serverArgs[]{&id};
        Object* serverData{};
        if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::ServerData)], map, serverArgs, serverData) || !serverData) {
            ++c.wholeMapNoServer_;
            continue;
        }
        Root serverDataRoot(runtime, serverData);
        ++c.wholeMapWithServer_;
        // The server marks a group complete once it is resolved: the pets were
        // caught, or the encounter is over. Such a group is not on the map any
        // more, so it must not be listed. The accumulated list has to forget
        // it as well: a pet that was caught must disappear from the list.
        {
            bool done = false;
            Object* state{};
            std::int32_t completionId = objectId;
            void* completionArgs[]{&completionId};
            if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Completion)], server, completionArgs, state) && state) {
                const auto* storage = api.il2cpp_object_unbox(state);
                if (storage) {
                    std::int32_t raw{};
                    std::memcpy(&raw, storage, sizeof(raw));
                    c.wholeMapStates_[raw]++;
                    if (raw == c.completeState_) { ++c.wholeMapCompleted_; done = true; }
                    if (raw == c.incompleteState_) ++c.wholeMapIncomplete_;
                }
            }
            if (!done) {
                // The object data carries its own flag; it is the one that
                // turns true the moment the pet is caught.
                auto* completeField = runtime.FindField(api.il2cpp_object_get_class(serverData), "complete");
                if (completeField && runtime.TypeName(api.il2cpp_field_get_type(completeField)) == "System.Boolean" &&
                    !(api.il2cpp_field_get_flags(completeField) & 0x10u)) {
                    bool complete{false};
                    api.il2cpp_field_get_value(serverData, completeField, &complete);
                    if (complete) { ++c.wholeMapCompleted_; done = true; }
                }
            }
            if (done) {
                // The server says this group is resolved, so it is not on the
                // map. It is remembered as gone, for the group of the tables
                // still holds it and would show it as a place to walk to.
                // The place of the group is remembered, so the rare pets of
                // this place are not listed again.
                {
                    Vector3 place{};
                    bool found{};
                    std::int32_t placeId = objectId;
                    void* placeArgs[]{&placeId, &place};
                    const auto* positionMethod = c.methods_[static_cast<std::size_t>(Call::Position)];
                    if (positionMethod && Value(runtime, positionMethod, c.mapManager_.Get(runtime), placeArgs, found) &&
                            found && std::isfinite(place.x) && std::isfinite(place.y) &&
                            std::isfinite(place.z)) {
                        const VoidPlace voidPlace{place.x, place.y, place.z};
                        if (!IsVoidPlace(c, place.x, place.y, place.z))
                            c.voidPlaces_.push_back(voidPlace);
                    }
                }
                // The pet is gone, but the record of it stays: the list has to
                // show that a rare pet was here and that it is taken. The
                // rarity itself is read further down, so the object is kept
                // and only marked.
                //
                // The server's flag is about the group, not about one pet
                // inside it. Only a rare pet can be gone because of it: an
                // ordinary pet in a settled group is simply wild, and marking
                // it as taken would hide it from the list.
                ++c.rareGone_;
                const auto known = c.known_.find(groupKey);
                if (known != c.known_.end()) {
                    known->second.completion = c.text.Text("state.caught", "Caught");
                }
                c.takenIds_.insert(groupKey);
            } else {
                c.takenIds_.erase(groupKey);
            }
        }
        // A group the server holds as inactive is not in the world either, but
        // that is also true of every group far from the player, so it is only
        // counted: the completion state is the one that means "gone".
        {
            auto* activeField = runtime.FindField(api.il2cpp_object_get_class(serverData), "active");
            if (activeField && runtime.TypeName(api.il2cpp_field_get_type(activeField)) == "System.Boolean" &&
                !(api.il2cpp_field_get_flags(activeField) & 0x10u)) {
                bool active{true};
                api.il2cpp_field_get_value(serverData, activeField, &active);
                if (!active) ++c.wholeMapInactive_; else ++c.wholeMapActive_;
            }
        }
        Object* sync{};
        api.il2cpp_field_get_value(serverData, c.syncField_, &sync);
        if (!sync) { ++c.wholeMapNoSync_; continue; }
        auto* syncClass = api.il2cpp_object_get_class(sync);
        const auto className = runtime.TypeName(api.il2cpp_class_get_type(syncClass));
        ++c.wholeMapSyncClasses_[className];

        const auto* specialTypeMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialType", {});
        const auto* haveSpecialMethod = runtime.FindMethodBySignature(syncClass, "get_HaveSpecial", {});
        bool haveSpecial{};
        const bool presenceKnown = haveSpecialMethod && Value(runtime, haveSpecialMethod, sync, nullptr, haveSpecial);
        if (presenceKnown && haveSpecial) ++c.wholeMapHaveSpecial_;
        // The roll of the server.
        //
        // It is the list of the groups of the random group, and the type of
        // each of them: the key is the number of the group and the value is
        // the type. The type is a row of the table of the random appearance
        // of the world, and that table is what says what the group is. The
        // rarity is not in the roll itself.
        std::int32_t rollType = 0;
        bool singleRoll = false;
        const auto* randomResults = runtime.FindMethodBySignature(syncClass, "get_RandomResults", {});
        if (randomResults) {
            Object* results{};
            if (Invoke(runtime, randomResults, sync, nullptr, results) && results) {
                Root resultsRoot(runtime, results);
                std::int32_t count{};
                if (Value(runtime, Member(runtime, resultsRoot.get(), "get_Count", {}, "System.Int32"),
                        resultsRoot.get(), nullptr, count) && count > 0) {
                    ++c.wholeMapWithResults_;
                    singleRoll = count == 1;
                    // The group has answered: the server has rolled its rarity.
                    // The mark is only for a group that really holds a roll,
                    // for a group that holds none has not answered at all.
                    c.wholeMapRolled_[objectId] = true;

                    const auto* enumerator = Member(runtime, resultsRoot.get(), "GetEnumerator", {});
                    Object* enumeratorObject{};
                    if (enumerator && Invoke(runtime, enumerator, resultsRoot.get(), nullptr, enumeratorObject) &&
                        enumeratorObject) {
                        Root enumeratorRoot(runtime, enumeratorObject);
                        const auto* moveNext = Member(runtime, enumeratorRoot.get(), "MoveNext", {}, "System.Boolean");
                        const auto* current = Member(runtime, enumeratorRoot.get(), "get_Current", {});
                        for (std::int32_t guard = 0; guard < 64 && moveNext && current; ++guard) {
                            bool more{};
                            if (!StructValue(runtime, moveNext, enumeratorRoot.get(), more) || !more) break;
                            Object* entry{};
                            if (!StructInvoke(runtime, current, enumeratorRoot.get(), entry) || !entry) break;
                            Root entryRoot(runtime, entry);
                            // The entry is a pair of a key and a value. The
                            // field's place is counted from the head of an
                            // object, and the box of a value has no head, so
                            // the pair is read by its own place.
                            const auto* getKey = Member(runtime, entry, "get_Key", {}, "System.UInt32");
                            const auto* getValue = Member(runtime, entry, "get_Value", {}, "System.Int32");
                            if (!getKey || !getValue) continue;
                            std::uint32_t key{};
                            std::int32_t value{};
                            if (!StructValue(runtime, getKey, entry, key) ||
                                !StructValue(runtime, getValue, entry, value)) continue;
                            ++c.wholeMapResultValues_[value];
                            ++c.wholeMapResultKeys_[key];
                            if (!rollType) {
                                rollType = value;
                            }
                        }
                    }
                }
            }
        }
        if (!specialTypeMethod) continue;
        ++c.wholeMapWithSpecial_;
        std::int32_t specialType{};
        if (!Value(runtime, specialTypeMethod, sync, nullptr, specialType)) continue;
        // The roll names the type of the group, and the type is a row of the
        // table of the groups of the world. That row says which monsters are
        // in the group and what the group looks like, so the game is asked
        // about the type and not about the object.
        GroupAppearance rollAppearance{};
        std::int32_t rollRarity = 0;
        if (rollType > 0) {
            if (ReadGroupAppearance(runtime, c.methods_[static_cast<std::size_t>(Call::GroupAppearance)],
                    rollType, rollAppearance)) {
                ++c.wholeMapRollAsked_;
                rollRarity = rollAppearance.specialType;
            }
            if (c.groupEnemies_.count(rollType)) ++c.wholeMapRollTypes_;
            else ++c.wholeMapRollTypesUnknown_;
            if (rollRarity > 0) {
                ++c.wholeMapRollRare_;
                c.wholeMapRolls_[objectId] = {rollType, rollRarity};
            }
        }
        // The rare member of the group.
        std::int32_t specialIndex{}, colorfulId{}, specialValue{};
        const auto* indexMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialIndex", {});
        const auto* valueMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialValue", {});
        const auto* colorfulMethod = runtime.FindMethodBySignature(syncClass, "get_ColorfulId", {});
        const bool slotKnown = indexMethod && Value(runtime, indexMethod, sync, nullptr, specialIndex) &&
            specialIndex >= 0;
        if (valueMethod) Value(runtime, valueMethod, sync, nullptr, specialValue);
        if (colorfulMethod) Value(runtime, colorfulMethod, sync, nullptr, colorfulId);

        c.groupRares_[groupKey] = {slotKnown ? specialIndex : -1, specialType};

        // The group members: the visible ones and the whole group.
        //
        // The number of the members is kept as well: a group the server
        // says holds no member at all is not a group of pets, and a row of
        // it sends the player to a place where no pet stands. A number that
        // could not be read is not a number of zero.
        std::int32_t memberId = 0;
        std::int32_t allCount = -1;
        std::int32_t visibleCount = -1;
        // SpecialType and its colour may outlive the individual.
        auto visibility = SpecialSlot::Unknown;
        const bool checkVisible = specialType > 0 && presenceKnown && !haveSpecial && slotKnown;
        const auto memberAt = [&](const char* listName, std::int32_t& count, bool checkSlots) -> std::int32_t {
            const auto* allMethod = runtime.FindMethodBySignature(syncClass, listName, {});
            Object* list{};
            if (!allMethod || !Invoke(runtime, allMethod, sync, nullptr, list) || !list) return 0;
            Root listRoot(runtime, list);
            std::int32_t read{};
            if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"),
                    listRoot.get(), nullptr, read)) return 0;
            count = read;
            const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
            if (!item || read <= 0) return 0;
            if (checkSlots) {
                visibility = FindSpecialSlot(read, specialIndex, [&](std::int32_t i, std::int32_t& slot) {
                    void* args[]{&i};
                    return Value(runtime, item, listRoot.get(), args, slot);
                });
            }
            auto index = specialIndex;
            if (index < 0 || index >= read) index = 0;
            std::int32_t member{};
            void* indexArgs[]{&index};
            if (Value(runtime, item, listRoot.get(), indexArgs, member)) return member;
            return 0;
        };
        memberId = memberAt("get_AllEnemies", allCount, false);
        if (!memberId || checkVisible) {
            const auto visible = memberAt("get_VisibleEnemies", visibleCount, checkVisible);
            if (!memberId) memberId = visible;
        }
        if (visibility == SpecialSlot::Missing) c.takenIds_.insert(groupKey);
        if (specialType > 0 && !c.takenIds_.count(groupKey)) ++c.wholeMapRare_;
        // The server says the group holds nothing at all.
        if (allCount == 0 && visibleCount == 0) {
            ++c.emptyGroups_;
            continue;
        }
        // The walk has come to this group and found no member in it: the
        // group holds no pet. A row of it sends the player to a place where
        // nothing stands.
        if (c.visitedGroups_.count(groupKey) && !c.groupMembers_.count(groupKey)) {
            ++c.emptyGroups_;
            continue;
        }
        if (!memberId) {
            // Record what the lists hold, so an empty list is visible in the
            // dump instead of being indistinguishable from a failed read.
            std::string sample;
            for (const auto* listName : {"get_AllEnemies", "get_VisibleEnemies"}) {
                const auto* allMethod = runtime.FindMethodBySignature(syncClass, listName, {});
                Object* list{};
                if (!allMethod || !Invoke(runtime, allMethod, sync, nullptr, list) || !list) continue;
                Root listRoot(runtime, list);
                std::int32_t count{};
                Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(), nullptr, count);
                sample += std::string(listName) + "=" + std::to_string(count) + " ";
                const auto* listItem = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
                if (!listItem) continue;
                for (std::int32_t index = 0; index < count && index < 6; ++index) {
                    std::int32_t value{};
                    void* indexArgs[]{&index};
                    if (Value(runtime, listItem, listRoot.get(), indexArgs, value))
                        sample += std::to_string(value) + ",";
                }
            }
        }

        // The position. The server data's born position is only set for the
        // objects near the player, so the map's own spawn position is the
        // fallback that works for the whole map.
        Vector3 position{};
        std::string positionSource;
        api.il2cpp_field_get_value(serverData, c.bornPositionField_, &position);
        if (std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z) &&
            (position.x != 0.0 || position.y != 0.0 || position.z != 0.0)) {
            positionSource = "born";
        } else {
            position = Vector3{};
            // The place the group really stands at. The manager knows it.
            //
            // The static map table is only the second choice: it holds the
            // place the big map draws its icon on, and that is not always the
            // place the group stands at. A row that says the place of the
            // icon sends the player to a spot with the wrong monsters on it.
            for (const auto candidateValue : {memberId, objectId}) {
                auto candidate = candidateValue;
                if (!candidate) continue;
                bool found{};
                Vector3 spawn{};
                void* positionArgs[]{&candidate, &spawn};
                if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager, positionArgs, found) &&
                    found && std::isfinite(spawn.x) && std::isfinite(spawn.y) && std::isfinite(spawn.z)) {
                    position = spawn;
                    positionSource = "spawn";
                    break;
                }
            }
            if (positionSource.empty()) {
                // The static map table knows where the object stands; this is
                // the spot the big map draws its icon on.
                //
                // The table holds more than the groups of enemies: it holds
                // everything that stands on the map. The manager of the
                // groups knows the groups of enemies and nothing else, so an
                // object it does not know is not a group of enemies, and a
                // row of it sends the player to a place where nothing
                // stands.
                bool known = false;
                {
                    auto candidate = objectId;
                    bool found{};
                    Vector3 spawn{};
                    void* positionArgs[]{&candidate, &spawn};
                    if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager, positionArgs, found) &&
                        found && std::isfinite(spawn.x) && std::isfinite(spawn.y) &&
                        std::isfinite(spawn.z)) {
                        known = true;
                    }
                }
                if (!known) continue;
                Object* row{};
                std::int32_t rowId = objectId;
                std::int32_t rowWorld = c.worldId_;
                void* rowArgs[]{&rowId, &rowWorld};
                if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapRow)], nullptr, rowArgs, row) && row) {
                    Root rowRoot(runtime, row);
                    Vector3 mapped{};
                    if (StructValue(runtime, c.methods_[static_cast<std::size_t>(Call::MapPosition)], rowRoot.get(), mapped) &&
                        std::isfinite(mapped.x) && (mapped.x != 0.0 || mapped.y != 0.0 || mapped.z != 0.0)) {
                        position = mapped;
                        positionSource = "table";
                    }
                }
            }
        }

        // The point on the big map the target stands on. The game travels to
        // a point of the map, so this is what a travel needs. The map's nodes
        // know it.
        std::int32_t pointId = 0;
        for (const auto candidateId : {objectId, memberId}) {
            if (!candidateId) continue;
            const auto found = c.nodes_.find(candidateId);
            if (found == c.nodes_.end()) continue;
            if (found->second.pointId) {
                pointId = found->second.pointId;
                break;
            }
        }

        // SpecialIndex addresses the actual spawn group. A random spawner's
        // expandId is a pool, so resolve it only when there is a single roll.
        const bool randomRare = c.kindName_ == "RandomEnemies" && specialType > 0;
        std::int32_t specialEnemy{};
        if (specialType > 0 && slotKnown) {
            if (!randomRare) specialEnemy = ResolveRareEnemy(runtime, c, objectId, specialIndex, nullptr);
            else if (singleRoll) specialEnemy = GroupEnemyAt(c, rollType, specialIndex, nullptr);
        }
        const auto specialPet = c.enemyBasePet_.find(specialEnemy);
        const auto petId = specialType > 0
            ? (specialPet != c.enemyBasePet_.end() ? specialPet->second : 0)
            : RarePetId(runtime, c, objectId, specialIndex, nullptr);

        // The map node knows the name and the position of the object.
        std::string petName;
        {
            const auto found = c.nodes_.find(objectId);
            if (found != c.nodes_.end()) {
                if (!found->second.name.empty()) petName = found->second.name;
                if (positionSource.empty() && found->second.hasPosition) {
                    position = found->second.position;
                    positionSource = "node";
                }
            }
        }
        // PetName can fall back to slot zero, which need not be the rare member.
        if (specialType > 0) petName = PetNameOf(c, petId, specialEnemy);
        else if (petName.empty()) petName = PetName(runtime, c, objectId, specialIndex);
        // The type of the group is a row of the table of the groups, and that
        // row holds the monsters of the group.
        if (!specialType && petName.empty() && rollType > 0) {
            const auto group = c.groupEnemies_.find(rollType);
            if (group != c.groupEnemies_.end()) {
                for (const auto enemy : group->second) {
                    const auto named = c.enemyNames_.find(enemy);
                    if (named == c.enemyNames_.end()) continue;
                    petName = named->second;
                    break;
                }
            }
        }

        // The place of this object holds nothing, though the table says there
        // is a rare pet there. The server says the group of it is resolved.
        if (IsVoidPlace(c, position.x, position.y, position.z)) continue;
        // The one place the game fills with a placeholder. Only the star
        // colour of it is left out.
        if ((specialType == 4 || specialType == 5) &&
            IsBlockedPlace(position.x, position.y, position.z)) continue;
        Target target;
        target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
        target.objectId = objectId;
        target.petId = (specialType > 0 || petId) ? petId : memberId;
        target.enemyId = specialType > 0 ? specialEnemy : memberId;
        target.groupId = specialIndex;
        // The map this pet stands in. A pet of another map cannot be walked
        // to from here: every map has its own coordinates.
        target.worldId = c.worldId_;
        target.pointId = pointId;
        target.specialType = specialType;
        target.specialValue = specialValue;
        target.colorfulId = colorfulId;
        target.rarity = RarityLabel(c.text, specialType);
        target.category = target.rarity;
        target.kind = c.kindName_;
        target.completion = c.text.Text("state.unknown", "Unknown");
        // The name is the name of the pet. A pet whose name is not known
        // shows none: the ids of the object are not a name.
        target.name = petName;
        target.petName = petName;
        target.position[0] = position.x;
        target.position[1] = position.y;
        target.position[2] = position.z;
        // The list accumulates: a scan adds what the server has told us since
        // the last one and never removes what it told us before.
        {
            auto& slot = c.known_[groupKey];
            // A rare pet that was caught keeps its state, but everything else
            // about it is refreshed: the name and the pet id are learned over
            // time. An ordinary pet never keeps a taken state: the server's
            // flag is about the group, not about one pet in it.
            const auto wasTaken = slot.completion == c.text.Text("state.caught", "Caught") && target.specialType != 0;
            slot = target;
            // Per-spawn evidence wins over the collection, which may contain
            // another individual with the same species and rarity.
            if (specialType != 0 && c.takenIds_.count(groupKey)) {
                slot.completion = c.text.Text("state.caught", "Caught");
            } else if (specialType != 0 && ((presenceKnown && haveSpecial) || visibility == SpecialSlot::Present)) {
                slot.completion = c.text.Text("state.unknown", "Unknown");
            } else if (specialType != 0 && !randomRare && !presenceKnown && petId && c.caughtConfigIds_.count(petId)) {
                const auto caught = RarityOf(c, petId);
                if (caught.known) {
                    // The map's numbering and the client's one differ, so both
                    // are brought to the same three flags before they are
                    // compared.
                    const auto want = FlagsOfMapRarity(specialType);
                    slot.completion = caught.Has(want) ? c.text.Text("state.caught", "Caught")
                                                  : c.text.Text("state.unknown", "Unknown");
                } else {
                    slot.completion = wasTaken ? c.text.Text("state.caught", "Caught")
                                              : c.text.Text("state.unknown", "Unknown");
                }
            } else if (specialType) {
                // A settled group covers the whole group, so it is only used
                // for the rare pets, where it means the rare one is gone.
                // An ordinary pet in a settled group is simply wild.
                //
                // A pet that was caught keeps its state: the server only knows
                // the groups that are near the player, so the flag of a group
                // of another map says nothing, and the state that was found
                // before is the one that holds.
                slot.completion = wasTaken
                    ? c.text.Text("state.caught", "Caught")
                    : c.text.Text("state.unknown", "Unknown");
            } else {
                slot.completion = c.text.Text("state.unknown", "Unknown");
            }
        }
        ++c.entities_;
    }
    if (c.wholeMapIndex_ >= c.wholeMapIds_.size()) c.wholeMapDone_ = true;
    return Walk::Progress;
}

// Walk a dictionary of 64-bit keys and object values.
template <class Fn>
bool ForEachLongDictionary(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* enumerator = Member(runtime, dictionary, "GetEnumerator", {});
    if (!enumerator) return false;
    Object* enumeratorObject{};
    if (!Invoke(runtime, enumerator, dictionary, nullptr, enumeratorObject) || !enumeratorObject) return false;
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        Root pairRoot(runtime, pair);
        const auto* getKey = Member(runtime, pair, "get_Key", {}, "System.Int64");
        const auto* getValue = Member(runtime, pair, "get_Value", {});
        if (!getKey || !getValue) break;
        std::int64_t key{};
        Object* value{};
        if (!StructValue(runtime, getKey, pair, key) || !StructInvoke(runtime, getValue, pair, value)) break;
        if (!visit(key, value)) break;
    }
    return true;
}

// The area map. The server groups the objects of the map by area, and the
// areas are what has to be walked for the whole map to become known.
// The names of the areas, by the scene they belong to.
std::map<std::int32_t, std::string> BuildAreaNames(const Runtime& runtime, Context& c);

// ---------------------------------------------------------------------------
// The pets that are alive right now
// ---------------------------------------------------------------------------

// The pets that are alive in the world of the player.
//
// The map of the game knows where a pet may be born, and that is not where the
// pet stands. The pet itself is a unit of the game, and the game knows its
// rarity and where it stands. So the live pets are read from the units, and
// the map only tells which of them are worth walking to.
Walk ScanLivePets(const Runtime& runtime, Context& c) {
    const auto& api = runtime.Functions();
    // The groups the game has created around the player. A group that is
    // near the player and is not among them is a group the game has taken
    // away.
    c.liveGroupIds_.clear();
    c.caughtGroupIds_.clear();
    // The manager of the enemy groups. Every enemy of the world belongs to one
    // of its groups.
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!worldClass) {
        c.detail_ = "AzurWorld unavailable";
        return Walk::Fatal;
    }
    const auto* getGroups = runtime.FindMethodBySignature(worldClass, "get_EnemyGroupMgr", {});
    Object* manager{};
    if (!getGroups || !Invoke(runtime, getGroups, nullptr, nullptr, manager) || !manager) {
        // The world is not there yet, so there is no live pet either.
        c.detail_ = "the enemy groups of the game are not there";
        return Walk::Retry;
    }
    auto* managerClass = api.il2cpp_object_get_class(manager);
    const auto* getAll = runtime.FindMethodBySignature(managerClass, "GetAllCreateEnemyGroupUnits", {});
    Object* groups{};
    if (!getAll || !Invoke(runtime, getAll, manager, nullptr, groups) || !groups) {
        c.detail_ = "the enemy groups cannot be read";
        return Walk::Retry;
    }
    // The groups are a collection of the values of a dictionary.
    Root groupsRoot(runtime, groups);
    const auto* enumerator = Member(runtime, groupsRoot.get(), "GetEnumerator", {});
    Object* walker{};
    if (!enumerator || !Invoke(runtime, enumerator, groupsRoot.get(), nullptr, walker) || !walker) {
        c.detail_ = "the enemy groups cannot be walked";
        return Walk::Retry;
    }
    Root walkerRoot(runtime, walker);
    // The enumerator of a collection is a value, so its methods are called on
    // the data behind the box and not on the box itself.
    const auto* moveNext = Member(runtime, walkerRoot.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, walkerRoot.get(), "get_Current", {});
    if (!moveNext || !current) {
        c.detail_ = "the enemy groups cannot be walked";
        return Walk::Retry;
    }
    std::uint32_t groupCount{};
    std::uint32_t rareCount{};
    while (groupCount < 4096) {
        ++groupCount;
        bool hasNext{};
        if (!StructValue(runtime, moveNext, walkerRoot.get(), hasNext) || !hasNext) break;
        Object* group{};
        if (!StructInvoke(runtime, current, walkerRoot.get(), group) || !group) continue;
        Root groupRoot(runtime, group);
        auto* groupClass = api.il2cpp_object_get_class(group);
        // The id of the group, which is the id the server knows it by. It is
        // the same id the map of the objects of the world uses.
        std::int32_t groupObjectId = 0;
        {
            const auto* objectIdMethod = runtime.FindMethodBySignature(groupClass, "get_ObjID", {});
            if (objectIdMethod) Value(runtime, objectIdMethod, group, nullptr, groupObjectId);
        }
        // The place the group stands, so the distance to the player can be
        // told. The game keeps the centre of the group.
        Vector3 groupCenter{};
        bool haveCenter = false;
        // The game keeps the centre of the group as a Vector3.
        haveCenter = ReadField(runtime, group, "<GroupCenter>k__BackingField", "UnityEngine.Vector3", groupCenter) &&
            std::isfinite(groupCenter.x) && std::isfinite(groupCenter.y) && std::isfinite(groupCenter.z);
        // The group says itself which of its members is the rare one, and
        // how rare it is. That is what tells a rare pet that is still there
        // from one that was caught: the group keeps the slot, and the unit
        // of the slot is gone.
        std::int32_t groupSpecialIndex{};
        std::int32_t groupSpecialType{};
        ReadField(runtime, group, "m_SpecialIndex", "System.Int32", groupSpecialIndex);
        ReadField(runtime, group, "m_SpecialTypeParam", "System.Int32", groupSpecialType);
        const auto* getUnits = runtime.FindMethodBySignature(groupClass, "GetEnemyUnitList", {});
            Object* units{};
            if (!getUnits || !Invoke(runtime, getUnits, group, nullptr, units) || !units) continue;
            Root unitsRoot(runtime, units);
        std::int32_t unitCount{};
        if (!Value(runtime, Member(runtime, unitsRoot.get(), "get_Count", {}, "System.Int32"),
                unitsRoot.get(), nullptr, unitCount)) continue;
        const auto* item = Member(runtime, unitsRoot.get(), "get_Item", {"System.Int32"});
        if (!item) continue;
        // The rarities the units of the group have right now.
        std::vector<std::int32_t> unitRarities;
        unitRarities.reserve(static_cast<std::size_t>(unitCount > 0 ? unitCount : 0));
        // The members of the group, with the places they stand at.
        std::vector<GroupMember> members;
        members.reserve(static_cast<std::size_t>(unitCount > 0 ? unitCount : 0));
        for (std::int32_t index = 0; index < unitCount; ++index) {
            void* indexArgs[]{&index};
            // The item of the list is the enemy itself.
            Object* unit{};
            if (!Invoke(runtime, item, unitsRoot.get(), indexArgs, unit) || !unit) continue;
            Root unitRoot(runtime, unit);
            auto* unitClass = api.il2cpp_object_get_class(unit);
            // The enemy itself holds the rarity, the place it stands and the
            // id of its kind. The game puts all three into one record.
            std::int32_t rarity{};
            std::int32_t specialValue{};
            std::int32_t colorfulId{};
            Vector3 position{};
            std::int32_t configId{};
            // The rarity the enemy has NOW is asked of the enemy itself.
            // The record below only holds the rarity the enemy was CREATED
            // with, so the two can differ when the server changes the
            // rarity of a living enemy.
            const auto* getSpecial = runtime.FindMethodBySignature(unitClass,
                "get_SpecialTypeParam", {});
            bool haveRarity = false;
            if (getSpecial) {
                std::int32_t value{};
                if (Value(runtime, getSpecial, unit, nullptr, value)) {
                    rarity = value;
                    haveRarity = true;
                }
            }
            const auto* getData = runtime.FindMethodBySignature(unitClass, "GetMonsterCreateData", {});
            Object* boxed{};
            // The profile layout is validated while the plugin loads; an
            // unavailable or invalid layout must not be read with guessed bytes.
            const bool returned = c.record.valid && getData && Invoke(runtime, getData, unit, nullptr, boxed) && boxed;
            const auto* storage = returned ? RecordStorage(runtime, getData, boxed, c.record) : nullptr;
            const bool read = storage != nullptr;
            if (read) {
                // The record is a value, so its data sits behind the box. Its
                // fields are counted from the first one: the id of the kind,
                // the place, the rarity it was created with, the colour of that
                // rarity and the id of the star colour. The offsets are the
                // plugin profile's, not this file's.
                if (storage) {
                    const auto* base = static_cast<const char*>(storage);
                    std::memcpy(&configId, base + c.record.configId, sizeof(configId));
                    std::memcpy(&position, base + c.record.position, sizeof(position));
                    // The rarity the enemy was created with. The method above gives
                    // the rarity it has now, and the server sets that one a moment
                    // after the group is created: a group that was just reached has
                    // the rarity of its record only.
                    std::int32_t created{};
                    std::memcpy(&created, base + c.record.specialTypeParam, sizeof(created));
                    if (created > rarity) rarity = created;
                    std::memcpy(&specialValue, base + c.record.specialColorParam,
                        sizeof(specialValue));
                    std::memcpy(&colorfulId, base + c.record.colorfulId, sizeof(colorfulId));
                }
            }
            // The rarities of the units of the group, so the rare member can
            // be looked for among them.
            unitRarities.push_back(rarity);
            // Every member of the group is remembered, the ordinary ones
            // too. The group says where each of them stands, and that is
            // the truth about the place of the pets.
            if (read && std::isfinite(position.x) && std::isfinite(position.y) &&
                std::isfinite(position.z)) {
                // The list of a group holds the members of other groups now
                // and then: the game keeps a reference to a member that is
                // gone, and the place of it is where it stood. A member that
                // stands far from the centre of the group is not one of it.
                if (haveCenter) {
                    const auto dx = position.x - groupCenter.x;
                    const auto dy = position.y - groupCenter.y;
                    const auto dz = position.z - groupCenter.z;
                    if (dx * dx + dy * dy + dz * dz > 40.0 * 40.0) continue;
                }
                GroupMember member;
                member.memberIndex = index;
                Value(runtime, Member(runtime, unit, "get_ObjIndex", {}, "System.Int32"),
                    unit, nullptr, member.memberIndex);
                member.configId = configId;
                member.rarity = rarity;
                member.colorfulId = colorfulId;
                member.position[0] = position.x;
                member.position[1] = position.y;
                member.position[2] = position.z;
                members.push_back(member);
            }
            if (!read) continue;
            if (rarity <= 0) continue;
            ++rareCount;
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
                continue;
            Target target;
            target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
            // The object of the group, which is the id the server knows the
            // group by. The kind of the pet is kept beside it, for the kind
            // is not one pet.
            target.objectId = groupObjectId;
            target.enemyId = configId;
            target.groupId = configId;
            // The map this pet stands in. A row without it cannot be matched
            // with the row of the same group of the map.
            target.worldId = c.worldId_;
            // The group of the pet is one the game has created: the pet of it
            // is alive.
            c.liveGroupIds_.insert(groupObjectId);
            // The pet of the kind, for the name of the pet is what says that
            // two rows are one pet.
            {
                const auto pet = c.enemyBasePet_.find(configId);
                if (pet != c.enemyBasePet_.end()) target.petId = pet->second;
            }
            target.specialType = rarity;
            target.specialValue = specialValue;
            target.colorfulId = colorfulId;
            // The pet of this group is alive: the game has the group among
            // the ones it has created, and this row is its rare member.
            //
            // A rare pet is not in the list of the living creatures of the
            // game, so this row is the only place where it is said that the
            // pet is alive.
            target.completion = c.text.Text("state.alive", "Alive");
            target.rarity = RarityLabel(c.text, rarity);
            target.category = target.rarity;
            target.kind = "live";
            // The name of the pet. A row that says only an id is of no use to
            // the player: the name is what tells the pets apart.
            {
                std::string label;
                const auto base = c.enemyBasePet_.find(configId);
                if (base != c.enemyBasePet_.end()) {
                    target.petId = base->second;
                    const auto pet = c.petNames_.find(base->second);
                    if (pet != c.petNames_.end()) label = pet->second;
                }
                if (label.empty()) {
                    const auto enemy = c.enemyNames_.find(configId);
                    if (enemy != c.enemyNames_.end()) label = enemy->second;
                }
                if (!label.empty()) {
                    target.petName = label;
                    target.name = label;
                }
            }
            target.position[0] = position.x;
            target.position[1] = position.y;
            target.position[2] = position.z;
            c.liveTargets_.push_back(std::move(target));
        }
        // The group has been come to. What it holds is known now, even when
        // it holds nothing.
        if (groupObjectId) c.visitedGroups_.insert(std::make_pair(c.worldId_, groupObjectId));
        // The members of the group are kept: they are the truth about the
        // place of the pets of it. The walk reaches the groups that are far
        // away one after the other, and what it has reached is kept.
        //
        // The game tells about the same group under different ids, so the
        // group is held once: the mark of it says that it is the same one.
        if (!members.empty()) {
            // The mark of the group is the mark of the members it holds now.
            //
            // It does not carry the members that were caught: the group fills
            // the place with a new one, and the mark of the group must not
            // change because of it, for the group is still the same group.
            const auto mark = std::make_pair(c.worldId_, GroupMark(members));
            const auto key = std::make_pair(c.worldId_, groupObjectId);
            // The group the game has told about before.
            //
            // The game tells about the same group under different ids, and
            // the mark of it is what says that it is the same one.
            auto keyOfGroup = key;
            const auto held = c.groupMarks_.find(mark);
            if (held != c.groupMarks_.end()) {
                keyOfGroup = held->second;
            } else {
                // The exact mark of the group is new: a member of it has
                // spawned or gone. The coarse mark says whether it is the
                // same group as one that is held.
                const auto coarse = std::make_pair(c.worldId_, CoarseMark(members));
                const auto known = c.coarseMarks_.find(coarse);
                if (known != c.coarseMarks_.end()) keyOfGroup = known->second;
                // The id of the group is the same as the one it had before:
                // the group is the same one, and the mark of it is new
                // because one of its members was caught.
                const auto same = c.groupMembers_.find(key);
                if (same != c.groupMembers_.end()) keyOfGroup = key;
            }
            // The members the group held before and the ones it holds now.
            //
            // A rare member that is not among them any more was caught: the
            // group fills the place with a new one, and the rare one is gone
            // for good. Its row is kept, for the list has to say that a rare
            // pet was there and that it is taken.
            const auto previous = c.groupMembers_.find(keyOfGroup);
            // A group the record of the map marks as a night group stays a
            // night group when the game reports its members again.
            bool nightGroup = false;
            bool bossGroup = false;
            if (previous != c.groupMembers_.end()) {
                for (const auto& old : previous->second) {
                    if (old.night) nightGroup = true;
                    if (old.boss) bossGroup = true;
                }
            }
            if (previous != c.groupMembers_.end()) {
                for (const auto& old : previous->second) {
                    // A member that was caught already is kept as it is.
                    if (old.caught) {
                        members.push_back(old);
                        continue;
                    }
                    if (old.rarity <= 0) continue;
                    bool there = false;
                    for (const auto& now : members) {
                        if (now.configId != old.configId) continue;
                        const auto dx = now.position[0] - old.position[0];
                        const auto dy = now.position[1] - old.position[1];
                        const auto dz = now.position[2] - old.position[2];
                        if (dx * dx + dy * dy + dz * dz <= 9.0) { there = true; break; }
                    }
                    if (there) continue;
                    GroupMember gone = old;
                    gone.caught = true;
                    members.push_back(gone);
                }
            }
            // The mark of the group now points at the group it is.
            const bool knownGroup = c.groupMembers_.count(keyOfGroup) != 0;
            c.groupMarks_[mark] = keyOfGroup;
            c.coarseMarks_[std::make_pair(c.worldId_, CoarseMark(members))] = keyOfGroup;
            for (auto& member : members) {
                member.night = nightGroup;
                member.boss = bossGroup;
            }
            c.groupMembers_[keyOfGroup] = members;
            // What a group that the record of the map does not hold keeps. It
            // is said once, when the group is first seen: the id of the kind of
            // every member is only known while the group is in the world, and
            // the record of the map is written from these lines.
            if (!knownGroup && c.core && c.core->log && groupObjectId) {
                std::string listed;
                std::string rare;
                for (const auto& member : members) {
                    listed += (listed.empty() ? "" : " ") + std::to_string(member.configId) +
                        ":" + std::to_string(static_cast<long long>(member.position[0] * 100.0)) +
                        "," + std::to_string(static_cast<long long>(member.position[1] * 100.0)) +
                        "," + std::to_string(static_cast<long long>(member.position[2] * 100.0));
                    // The rare member of the group is named here, once with
                    // the group, and not on every scan of the live pets.
                    if (member.rarity > 0)
                        rare += (rare.empty() ? "" : " ") + std::to_string(member.configId) +
                            "=" + std::to_string(member.rarity);
                }
                const std::string detail = "RarityScanFast: group " +
                    std::to_string(c.worldId_) + ":" + std::to_string(groupObjectId) +
                    " holds " + listed + (rare.empty() ? std::string{} : "; rare " + rare +
                        " (the group names the slot " + std::to_string(groupSpecialIndex) +
                        " with the type " + std::to_string(groupSpecialType) + ")");
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        if (groupSpecialType > 0)
            c.groupRares_[std::make_pair(c.worldId_, groupObjectId)] = {groupSpecialIndex, groupSpecialType};
        // The group said which of its members is the rare one, and no unit
        // of that rarity is there any more: the rare pet of the group was
        // caught. The group itself is still there, for it fills the place
        // with a new one.
        if (groupSpecialType > 0 && !unitRarities.empty()) {
            bool found = false;
            for (const auto value : unitRarities)
                if (value == groupSpecialType) { found = true; break; }
            if (!found) {
                c.caughtGroupIds_.insert(std::make_pair(c.worldId_, groupObjectId));
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: the rare pet of the group " +
                        std::to_string(groupObjectId) + " is gone, the group says the rare one is the slot " +
                        std::to_string(groupSpecialIndex) + " with the type " +
                        std::to_string(groupSpecialType) + ", it has " + std::to_string(unitCount) +
                        " units and none of them is that rare";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            }
        }
    }
    c.liveCount_ = groupCount;
    c.liveRareCount_ = rareCount;
    return Walk::Progress;
}

// ---------------------------------------------------------------------------
// The rare pets of every enemy group of the map
// ---------------------------------------------------------------------------

// The rare pets of every enemy group of the map.
//
// The game spawns its enemies around the player and takes them away again
// when the player walks off, so a list of the living pets only reaches as far
// as the player can see. The enemy groups of the map are known the whole time,
// and the game keeps the rare appearance of a group in its own tables, so the
// rare pets of the whole map can be told from those tables.
Walk ScanGroupRarePets(const Runtime& runtime, Context& c, Object* local) {
    // The enemy groups of the map, by the kind of enemies they hold.
    for (const auto* kindName : {"FixedEnemies", "RandomEnemies", "ChestEnemies"}) {
        std::int32_t kind{};
        auto* kindClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "EWorldObjectType");
        // The value of a static field lives in the class itself, so it is
        // read with the static reader of the game, and only when the field
        // is the enum the kinds are read as.
        if (!ReadStaticField(runtime, kindClass, kindName, kObjectType, kind)) continue;
        void* args[]{&kind};
        Object* ids{};
        const bool got = Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Objects)], local, args, ids);
        if (c.core && c.core->log) {
            const std::string detail = "RarityScanFast: the " + std::string(kindName) + " of the map are " +
                std::string(got ? "read" : "not read") + ", the kind is " + std::to_string(kind);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        if (!got || !ids) continue;
        Root idsRoot(runtime, ids);
        std::int32_t count{};
        if (!Value(runtime, Member(runtime, idsRoot.get(), "get_Count", {}, "System.Int32"),
                idsRoot.get(), nullptr, count)) continue;
        const auto* item = Member(runtime, idsRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
        if (!item) {
            if (c.core && c.core->log) {
                const std::string detail = "RarityScanFast: the " + std::string(kindName) +
                    " of the map have no item that can be read";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
            continue;
        }
        // The ids of the kind are told, so the search can be followed.
        if (c.core && c.core->log) {
            std::string idList;
            for (std::int32_t index = 0; index < count && index < 8; ++index) {
                std::int32_t id{};
                void* indexArgs[]{&index};
                if (!Value(runtime, item, idsRoot.get(), indexArgs, id)) continue;
                idList += (idList.empty() ? "" : ", ") + std::to_string(id);
            }
            const std::string detail = "RarityScanFast: the " + std::string(kindName) + " of the map are " +
                std::to_string(count) + " groups: " + idList;
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        for (std::int32_t index = 0; index < count; ++index) {
            std::int32_t objectId{};
            void* indexArgs[]{&index};
            if (!Value(runtime, item, idsRoot.get(), indexArgs, objectId)) continue;
            // The id of the group of the object. The map row of the object
            // names the group it belongs to, and that is the id the tables of
            // the game know the group by.
            Object* row{};
            std::int32_t rowId = objectId;
            std::int32_t world = c.worldId_;
            void* rowArgs[]{&rowId, &world};
            if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapRow)], nullptr, rowArgs, row) || !row)
                continue;
            Root rowRoot(runtime, row);
            std::int32_t groupId{};
            if (!StructValue(runtime, c.methods_[static_cast<std::size_t>(Call::MapExpandId)], rowRoot.get(),
                    groupId)) continue;
            if (!groupId) continue;
            // The rare appearance of the group. The game answers from its
            // tables, so this also works for a group that is not in the world.
            GroupAppearance appearance{};
            const bool found = ReadGroupAppearance(runtime,
                c.methods_[static_cast<std::size_t>(Call::GroupAppearance)], groupId, appearance);
            if (c.core && c.core->log && index < 4) {
                const std::string detail = "RarityScanFast: the object " + std::to_string(objectId) +
                    " is in the group " + std::to_string(groupId) +
                    ", found=" + std::to_string(found) + ", the rare type " + std::to_string(appearance.specialType);
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
            // The rarity of the kind of pet of the group. The game keeps the
            // rare kinds in its own table, so a rare kind is rare wherever it
            // stands. This says nothing about the individual: the kind may
            // well be an ordinary one.
            std::int32_t speciesRarity = 0;
            std::int32_t rarePetId = 0;
            {
                const auto groupFound = c.groupEnemies_.find(groupId);
                if (groupFound != c.groupEnemies_.end()) {
                    for (const auto enemy : groupFound->second) {
                        const auto pet = c.enemyBasePet_.find(enemy);
                        if (pet == c.enemyBasePet_.end()) continue;
                        const auto rare = c.petRare_.find(pet->second);
                        if (rare == c.petRare_.end()) continue;
                        if (rare->second > speciesRarity) {
                            speciesRarity = rare->second;
                            rarePetId = pet->second;
                        }
                    }
                }
            }
            // The rarity of the individual, which only the server knows, and
            // only for what is near the player.
            const auto rarity = found ? appearance.specialType : 0;
            // A pet of a rare kind is kept even when the individual is an
            // ordinary one, for the name of it is what the search needs.
            if (rarity <= 0 && speciesRarity <= 0) continue;
            // The server says this group is resolved: the pet was caught, or
            // the encounter is over. It is not on the map, and the table of
            // the groups still holds it, so it is left out here.
            // The place the group stands. The map answers it, and the answer
            // is the place the big map draws its icon on.
            const auto* positionMethod = c.methods_[static_cast<std::size_t>(Call::Position)];
            if (!positionMethod) continue;
            Vector3 position{};
            bool foundPosition{};
            void* positionArgs[]{&objectId, &position};
            if (!Value(runtime, positionMethod, c.mapManager_.Get(runtime), positionArgs, foundPosition) || !foundPosition)
                continue;
            if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z))
                continue;
            // The place of this group holds nothing, though the table says
            // there is a rare pet there.
            if (IsVoidPlace(c, position.x, position.y, position.z)) continue;
            // The one place the game fills with a placeholder. Only the star
            // colour of it is left out.
            if ((rarity == 4 || rarity == 5 || speciesRarity == 4 || speciesRarity == 5) &&
                IsBlockedPlace(position.x, position.y, position.z)) continue;
            Target target;
            target.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
            target.objectId = objectId;
            target.groupId = groupId;
            target.specialType = rarity;
            target.specialValue = appearance.color;
            target.colorfulId = appearance.colorful;
            // The name of the rarity is the name of the individual when the
            // server has told about it, and the name of the kind otherwise.
            target.rarity = RarityLabel(c.text, rarity);
            target.category = target.rarity;
            target.kind = "group";
            // The map this pet stands in. A row without it cannot be matched
            // with the row of the same group of the map.
            target.worldId = c.worldId_;
            target.petId = rarePetId;
            // The name is the name of the pet when the game's tables give
            // one; the ids of the group are not a name.
            target.name = PetNameOf(c, rarePetId);
            target.petName = target.name;
            target.position[0] = position.x;
            target.position[1] = position.y;
            target.position[2] = position.z;
            c.groupTargets_.push_back(std::move(target));
            ++c.groupRareCount_;
        }
    }
    return Walk::Progress;
}

// ---------------------------------------------------------------------------
// The places the player can be carried to
// ---------------------------------------------------------------------------

// The places the player can be carried to.
//
// The server tells the client about the objects of the map only when they
// are near the player, so the rarity of a pet is only known where the player
// has been. The places the game itself offers for travelling are the way
// over the whole map: the player is carried to each of them in turn, and the
// server tells about that piece of the map.
//
// The list is read from the table of the game, so it is the game's own list of
// places and not one of the plugin's making.
Walk ScanAreas(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *manager{};
    if (!WorldState(runtime, c, world, map, local, server, manager)) {
        c.detail_ = "map not prepared";
        return Walk::Retry;
    }
    // The objects of the map by scene, kind and area. It is walked, not read
    // as a whole, so only its shape is checked here.
    Object* cache{};
    if (!ReadField(runtime, map, "m_SceneTypeAreaObjectCache",
            "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.Dictionary<"
            "Lens.Gameplay.Modules.Azur.EWorldObjectType,System.Collections.Generic.Dictionary<System.Int64,"
            "System.Collections.Generic.List<System.Int32>>>>", cache) || !cache) {
        c.detail_ = "MapService.m_SceneTypeAreaObjectCache unavailable";
        return Walk::Fatal;
    }
    // The names of the areas, so the map can be named.
    if (c.areaNames_.empty()) c.areaNames_ = BuildAreaNames(runtime, c);

    ForEachIntDictionary(runtime, cache, [&](std::int32_t sceneId, Object* byType) -> bool {
        // The name of the map this scene belongs to. The names of the areas
        // tell the maps apart.
        if (c.worldName_.empty()) {
            const auto found = c.areaNames_.find(sceneId);
            if (found != c.areaNames_.end() && !found->second.empty()) {
                c.worldName_ = found->second;
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: the map is " + c.worldName_ +
                        " (world " + std::to_string(c.worldId_) + ")";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            }
        }
        ForEachIntDictionary(runtime, byType, [&](std::int32_t type, Object* byArea) -> bool {
            ForEachLongDictionary(runtime, byArea, [&](std::int64_t areaId, Object* ids) -> bool {
                if (!ids) return true;
                Root idsRoot(runtime, ids);
                std::int32_t count{};
                if (!Value(runtime, Member(runtime, idsRoot.get(), "get_Count", {}, "System.Int32"),
                        idsRoot.get(), nullptr, count) || count <= 0) return true;
                const auto* item = Member(runtime, idsRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
                if (!item) return true;
                AreaRow row;
                row.sceneId = sceneId;
                row.type = type;
                row.areaId = areaId;
                row.kind = c.kindNameFor(type);
                Vector3 sum{};
                std::uint32_t sampled = 0;
                for (std::int32_t index = 0; index < count; ++index) {
                    std::int32_t id{};
                    void* indexArgs[]{&index};
                    if (!Value(runtime, item, idsRoot.get(), indexArgs, id)) continue;
                    ++row.total;
                    const auto known = c.known_.find(std::make_pair(c.worldId_, id));
                    if (known != c.known_.end()) {
                        ++row.known;
                        continue;
                    }
                    ++row.unknown;
                    // The centre of the area comes from a few of its objects.
                    if (sampled >= 6) continue;
                    bool found{};
                    Vector3 position{};
                    void* positionArgs[]{&id, &position};
                    if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager,
                            positionArgs, found) && found && std::isfinite(position.x)) {
                        sum.x += position.x;
                        sum.y += position.y;
                        sum.z += position.z;
                        ++sampled;
                    }
                }
                if (sampled) {
                    row.center = {sum.x / sampled, sum.y / sampled, sum.z / sampled};
                    row.hasCenter = true;
                }
                c.areas_.push_back(std::move(row));
                return true;
            });
            return true;
        });
        return true;
    });
    std::sort(c.areas_.begin(), c.areas_.end(), [](const AreaRow& left, const AreaRow& right) {
        if (left.unknown != right.unknown) return left.unknown > right.unknown;
        return left.areaId < right.areaId;
    });
    return Walk::Progress;
}

// The coverage of the map, as a grid over the object's positions.
//
// The server sends an area's objects only once, so the map becomes known by
// walking it. The grid does not depend on the game's own area bookkeeping: it
// is built from the position of every object the map holds, and it says which
// parts of the map the server has not told us about yet.
Walk ScanCoverage(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *manager{};
    if (!WorldState(runtime, c, world, map, local, server, manager)) {
        c.detail_ = "map not prepared";
        return Walk::Retry;
    }
    // The side of a cell of the map. A cell is one piece of the map that the
    // player is carried to, so it is about as wide as the piece the game
    // shows around the player at once.
    constexpr double kCell = 50.0;
    struct Cell {
        std::int32_t x{}, z{};
        std::uint32_t total{}, known{}, unknown{};
        Vector3 sum{};
        std::int32_t unknownObject{};
        Vector3 unknownPosition{};
        bool hasUnknown{};
        std::int32_t firstObject{};
        Vector3 firstPosition{};
        bool hasFirst{};
    };
    // The pets of the map are counted first, for the count is the one that
    // says how much of the map is still to be walked over. It does not depend
    // on where the objects stand, so it is right even where the place of an
    // object cannot be read.
    c.petIds_.clear();
    for (const auto objectId : c.wholeMapIds_) {
        const auto kindIndex = c.kindIndexOf(objectId);
        if (kindIndex < 0 || !c.IsPetKind(c.kinds_[kindIndex])) continue;
        c.petIds_.insert(objectId);
    }
    std::map<std::pair<std::int32_t, std::int32_t>, Cell> cells;
    for (const auto objectId : c.wholeMapIds_) {
        auto id = objectId;
        // The position of an object does not change, so it is read once and
        // kept: a sweep scans many times, and this is the expensive part.
        Vector3 position{};
        bool found = false;
        const auto cached = c.positionCache_.find(objectId);
        if (cached != c.positionCache_.end()) {
            position = cached->second;
            found = true;
        } else {
            void* positionArgs[]{&id, &position};
            if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager, positionArgs, found) &&
                found && std::isfinite(position.x))
                c.positionCache_[objectId] = position;
            else
                found = false;
        }
        if (!found) {
            // The server only tells about the objects near the player, so most
            // of the map has no place to read yet. The table of the map holds
            // the place of every object of it, so the whole map can be laid
            // out and the objects the server has not told about can be
            // pointed at.
            Object* row{};
            std::int32_t rowId = objectId;
            std::int32_t rowWorld = c.worldId_;
            void* rowArgs[]{&rowId, &rowWorld};
            if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapRow)], nullptr, rowArgs, row) && row) {
                Root rowRoot(runtime, row);
                if (StructValue(runtime, c.methods_[static_cast<std::size_t>(Call::MapPosition)], rowRoot.get(),
                        position) && std::isfinite(position.x)) {
                    found = true;
                    c.positionCache_[objectId] = position;
                    ++c.tablePositions_;
                }
            } else {
                ++c.tableMisses_;
            }
        }
        if (!found) continue;
        const auto kindIndex = c.kindIndexOf(objectId);
        const bool pet = kindIndex >= 0 && c.IsPetKind(c.kinds_[kindIndex]);
        // The piece of the map is as wide as the piece the game shows around
        // the player, for the player is carried to one piece at a time and
        // the whole of it has to be shown at once.
        const auto cellWidth = c.cellSize_ > 1.0 ? c.cellSize_ : kCell;
        const auto cellX = static_cast<std::int32_t>(std::floor(position.x / cellWidth));
        const auto cellZ = static_cast<std::int32_t>(std::floor(position.z / cellWidth));
        auto& cell = cells[{cellX, cellZ}];
        cell.x = cellX;
        cell.z = cellZ;
        cell.sum.x += position.x;
        cell.sum.y += position.y;
        cell.sum.z += position.z;
        // The first object of the cell is where the sweep goes when the
        // server has told about all of them.
        if (!cell.hasFirst) {
            cell.hasFirst = true;
            cell.firstObject = objectId;
            cell.firstPosition = position;
        }
        // Only the pet groups are counted: the town's ordinary npcs are never
        // known, and counting them would keep the coverage from ever being
        // complete.
        if (!pet) continue;
        ++cell.total;
        if (c.known_.count(std::make_pair(c.worldId_, objectId))) {
            ++cell.known;
        } else {
            ++cell.unknown;
            // The first unknown object of the area is where the sweep goes.
            if (!cell.hasUnknown) {
                cell.hasUnknown = true;
                cell.unknownObject = objectId;
                cell.unknownPosition = position;
            }
        }
    }
    c.cells_.clear();
    for (const auto& entry : cells) {
        const auto& cell = entry.second;
        if (!cell.total) continue;   // nothing of interest in this part of the map
        AreaRow row;
        row.areaId = static_cast<std::int64_t>(cell.x) * 100000 + cell.z;
        row.sceneId = cell.x;
        row.type = cell.z;
        row.kind = "grid";
        row.total = cell.total;
        row.known = cell.known;
        row.unknown = cell.unknown;
        row.center = {cell.sum.x / cell.total, cell.sum.y / cell.total, cell.sum.z / cell.total};
        row.hasCenter = true;
        row.unknownObject = cell.unknownObject;
        row.unknownPosition = cell.unknownPosition;
        row.hasUnknown = cell.hasUnknown;
        row.firstObject = cell.firstObject;
        row.firstPosition = cell.firstPosition;
        row.hasFirst = cell.hasFirst;
        c.cells_.push_back(std::move(row));
    }
    std::sort(c.cells_.begin(), c.cells_.end(), [](const AreaRow& left, const AreaRow& right) {
        if (left.unknown != right.unknown) return left.unknown > right.unknown;
        return left.areaId < right.areaId;
    });
    // The coverage of the map.
    //
    // The two numbers are kept apart. The first is the pets the map holds:
    // every object of the map that may hold a pet is one of them, whether the
    // server has told about it or not. The second is the pets the server has
    // told about, which are the ones whose rarity is known. The coverage is
    // the second against the first, so it says how much of the map is still
    // to be walked over.
    c.petTotal_ = static_cast<std::uint32_t>(c.petIds_.size());
    c.petKnown_ = 0;
    for (const auto id : c.petIds_) if (c.known_.count(std::make_pair(c.worldId_, id))) ++c.petKnown_;
    // The kinds the server tracks one by one are the ones that can ever
    // become known, so they are counted apart: they are the ones the walk
    // over the map can finish.
    c.trackedTotal_ = 0;
    c.trackedKnown_ = 0;
    c.trackedEmpty_ = 0;
    for (const auto objectId : c.wholeMapIds_) {
        const auto kindIndex = c.kindIndexOf(objectId);
        if (kindIndex < 0 || !c.IsTrackedKind(c.kinds_[kindIndex])) continue;
        ++c.trackedTotal_;
        // The group is known when the walk has read it: the members of it
        // and the places they stand at are then known.
        if (c.groupMembers_.count(std::make_pair(c.worldId_, objectId))) ++c.trackedKnown_;
        // A group the walk has come to and found no member in holds no pet.
        // It is read all the same, for the walk did come to it.
        else if (c.visitedGroups_.count(std::make_pair(c.worldId_, objectId))) ++c.trackedEmpty_;
    }
    // How far the game shows the enemies around the player. The piece of the
    // map is as wide as that, for the player is carried to one piece at a
    // time and the whole of it has to be shown at once.
    const AoiRanges ranges = AoiRangeOf(runtime);
    c.aoiRange_ = ranges.enemyVisible;
    c.aoiVisibleRange_ = ranges.visible;
    c.aoiInvisibleDist_ = ranges.enemyHidden;
    // The step of the walk is the range the game shows the enemies in: a
    // piece as wide as the range that keeps the enemies alive leaves the
    // groups at its edge unread, so the step is the smaller range.
    const auto stepRange = c.aoiRange_ > 0 ? c.aoiRange_ : c.aoiVisibleRange_;
    if (stepRange > 0) c.cellSize_ = static_cast<double>(stepRange);
    return Walk::Progress;
}


// The name of a pet or an enemy, read from the row's localized name.
std::string LocalizedName(const Runtime& runtime, Context& c, Object* row, const Method* getter) {
    Object* lang{};
    if (!getter || !StructInvoke(runtime, getter, row, lang) || !lang) return {};
    Root root(runtime, lang);
    Object* text{};
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::LangValue)], root.get(), nullptr, text) ||
        !text) return {};
    const auto value = runtime.ReadString(text, 256);
    return value ? *value : std::string{};
}
template <class Fn>
bool WalkTable(const Runtime& runtime, Context& , const char* tableName, const char* rowType,
    Fn&& visit, std::string* failure = nullptr) {
    const auto fail = [&](const char* reason) {
        if (failure) *failure = reason;
        return false;
    };
    auto* klass = runtime.FindClassAnyImage("Azur.Gameplay.Table", tableName);
    if (!klass) return fail("table class unavailable");
    const auto& api = runtime.Functions();
    const std::string type = std::string("Azur.Gameplay.Table.") + tableName;
    // The game's own instance, when it has already loaded the table.
    Object* table = Catalog::ExistingInstance(runtime, klass, type);
    if (!table) {
        const auto* get = runtime.FindMethodBySignature(klass, "GetInstance", {"System.Boolean"});
        if (!get) return fail("GetInstance unavailable");
        bool force{};
        void* args[]{&force};
        if (!Invoke(runtime, get, nullptr, args, table) || !table) return fail("GetInstance failed");
    }
    Root tableRoot(runtime, table);
    if (!Catalog::PreparedObject(runtime, tableRoot.get(), "System.Int32")) return fail("table data not loaded");
    Object* enumeratorObject{};
    if (!Invoke(runtime, Member(runtime, tableRoot.get(), "GetEnumerator", {}), tableRoot.get(), nullptr,
            enumeratorObject) || !enumeratorObject) return fail("GetEnumerator failed");
    Root root(runtime, enumeratorObject);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {},
        std::string("System.Collections.Generic.KeyValuePair<System.Int32,") + rowType + '>');
    if (!moveNext) return fail("MoveNext unavailable");
    if (!current) return fail("get_Current unavailable");
    std::uint32_t rows = 0;
    for (std::uint32_t guard = 0; guard < 100000; ++guard) {
        bool more{};
        if (!StructValue(runtime, moveNext, root.get(), more) || !more) break;
        Object* pair{};
        if (!StructInvoke(runtime, current, root.get(), pair) || !pair) break;
        // The value lives on the key-value pair itself.
        Root pairRoot(runtime, pair);
        const auto* value = Member(runtime, pairRoot.get(), "get_Value", {}, rowType);
        if (!value) return fail("pair get_Value unavailable");
        Object* row{};
        if (!StructInvoke(runtime, value, pairRoot.get(), row) || !row) break;
        ++rows;
        const auto* idGetter = runtime.FindMethodBySignature(
            api.il2cpp_object_get_class(row), "get_id", {});
        std::int32_t id{};
        if (!idGetter || !StructValue(runtime, idGetter, row, id)) continue;
        if (!visit(id, row)) break;
    }
    if (failure) *failure = "rows=" + std::to_string(rows);
    return rows > 0;
}


// ---------------------------------------------------------------------------
// The places the player can be carried to
// ---------------------------------------------------------------------------

// The places the player can be carried to.
//
// The server tells the client about the objects of the map only when they
// are near the player, so the rarity of a pet is only known where the player
// has been. The places the game itself offers for travelling are the way
// over the whole map: the player is carried to each of them in turn, and the
// server tells about that piece of the map.
//
// The list is read from the table of the game, so it is the game's own list of
// places and not one of the plugin's making. The places are better landing
// spots than the middle of an area, because the game guarantees that a place
// of travel can be reached.
// ---------------------------------------------------------------------------
// The places to walk to
// ---------------------------------------------------------------------------

// The fixed group positions to walk to, and the group each point wakes up.
// The server reveals a group's current state when the player is nearby, so
// the walk visits every recorded group position once.
// The groups of this map that the walk still has to read: the groups of the
// record (the night ones only on a night walk) the server has not rolled yet.
std::vector<rarityscan::route::Site> SweepSites(Context& c) {
    std::vector<rarityscan::route::Site> sites;
    c.sweepSkipped_ = 0;
    if (c.groupMembers_.empty()) return sites;

    // The places the walk goes to: one for every group of the record of the
    // map, at the place its members stand. The members of one group stand at
    // one place in the record, and a group is read when the player stands at
    // its place: the creatures of it are loaded around the player.
    struct Place {
        double position[3]{};
        std::int32_t group{};
    };
    std::vector<Place> places;
    places.reserve(c.groupMembers_.size() + 256);
    // The groups of the record of the map.
    for (const auto& entry : c.groupMembers_) {
        if (entry.first.first != c.worldId_) continue;
        if (!c.mapDataGroupKeys_.count(entry.first)) continue;
        if (entry.second.empty()) continue;
        if (c.sweepNight_) {
            bool night = false;
            for (const auto& member : entry.second) {
                if (member.night) { night = true; break; }
            }
            if (!night) continue;
        }
        const auto& first = entry.second.front().position;
        if (!std::isfinite(first[0]) || !std::isfinite(first[1]) || !std::isfinite(first[2])) continue;
        Place place;
        place.position[0] = first[0];
        place.position[1] = first[1];
        place.position[2] = first[2];
        place.group = entry.first.second;
        places.push_back(place);
    }
    // A group the server has already rolled is known: no stop is spent on it.
    sites.reserve(places.size());
    for (const auto& place : places) {
        if (!place.group) continue;
        const auto rolled = c.wholeMapRolled_.find(place.group);
        if (rolled != c.wholeMapRolled_.end() && rolled->second) { ++c.sweepSkipped_; continue; }
        rarityscan::route::Site site;
        site.position[0] = place.position[0];
        site.position[1] = place.position[1];
        site.position[2] = place.position[2];
        site.group = place.group;
        sites.push_back(site);
    }
    return sites;
}

void BuildSweepPlaces(Context& c) {
    c.sweepPoints_.clear();
    const auto sites = SweepSites(c);
    if (sites.empty()) return;
    // One stop wakes every group within reach of it, and the stops are walked
    // in the order that keeps the jumps short, from where the player stands.
    auto stops = rarityscan::route::Cover(sites, kSweepCoverMetres);
    const double* start = c.sweepHasOrigin_ ? c.sweepOrigin_.data() : sites.front().position;
    rarityscan::route::Order(stops, start, std::chrono::milliseconds(20));
    c.sweepPoints_.reserve(stops.size());
    for (auto& stop : stops) {
        SweepPoint point;
        point.cellId = -1;
        point.position[0] = stop.position[0];
        point.position[1] = stop.position[1];
        point.position[2] = stop.position[2];
        point.groups = std::move(stop.groups);
        c.sweepPoints_.push_back(std::move(point));
    }
}

// The prescan areas: the same groups the walk would visit, covered by as few
// areas of the prescan radius as possible, in the order that keeps the jumps
// short from where the player stands.
std::vector<rarityscan::prescan::Point> PrescanAreas(Context& c) {
    std::vector<rarityscan::prescan::Point> areas;
    const auto sites = SweepSites(c);
    if (sites.empty() || !c.prescan_) return areas;
    auto stops = rarityscan::route::Cover(sites, c.prescan_->Radius());
    const double* start = c.sweepHasOrigin_ ? c.sweepOrigin_.data() : sites.front().position;
    rarityscan::route::Order(stops, start, std::chrono::milliseconds(20));
    areas.reserve(stops.size());
    for (const auto& stop : stops) {
        areas.push_back({static_cast<float>(stop.position[0]), static_cast<float>(stop.position[1]),
            static_cast<float>(stop.position[2])});
    }
    return areas;
}

// How many object data entries the server has sent so far. The count grows
// when the server answers a position report, so the prescan leaves an area
// once it stops growing.
std::size_t ServerAnswers(const Runtime& runtime, Context& c) {
    const auto detail = c.detail_;
    std::size_t total = 0;
    Object *world{}, *map{}, *local{}, *server{}, *manager{};
    if (WorldState(runtime, c, world, map, local, server, manager)) {
        Object* cache{};
        if (ReadField(runtime, map, "m_RemoteServerDataCache",
                "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.Dictionary<System.Int32,"
                "Azur.Gameplay.World.Service.Map.ObjectServerData>>", cache) && cache) {
            ForEachIntDictionary(runtime, cache, [&](std::int32_t, Object* inner) -> bool {
                std::int32_t count{};
                if (inner && Value(runtime, Member(runtime, inner, "get_Count", {}, "System.Int32"), inner, nullptr, count) &&
                    count > 0) total += static_cast<std::size_t>(count);
                return true;
            });
        }
    }
    // The prescan is not the scan: it leaves the scan's own detail alone.
    c.detail_ = detail;
    return total;
}

CabbirdStatusV1 CABBIRD_CALL PrescanStartWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const Runtime runtime(*api);
        auto areas = PrescanAreas(c);
        return !areas.empty() && c.prescan_->Start(runtime, std::move(areas)) ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL PrescanTickWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    try {
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const Runtime runtime(*api);
        c.prescan_->Tick(runtime, ServerAnswers(runtime, c));
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL PrescanCancelWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    const Runtime runtime(*api);
    c.prescan_->Cancel(runtime);
    return Ok();
}

std::uint32_t RolledCount(const Context& c) {
    std::uint32_t count = 0;
    for (const auto& entry : c.wholeMapRolled_) if (entry.second) ++count;
    return count;
}

// The walk proper: the places of the groups still unread, from where the
// player stands.
void BeginWalk(Context& c) {
    BuildSweepPlaces(c);
    c.sweepIndex_.store(0, std::memory_order_release);
    c.sweepLastKnown_ = c.petKnown_;
    c.sweepIdle_ = 0;
    c.sweep_ = c.sweepPoints_.empty() ? Sweep::Idle : Sweep::Teleport;
    if (c.core && c.core->log) {
        const std::string detail = std::string("RarityScanFast: the sweep begins with ") +
            std::to_string(c.sweepPoints_.size()) + " places to walk to, " +
            std::to_string(c.sweepSkipped_) + " groups already rolled" +
            (c.sweepNight_ ? ", and it is after the night pets" : "");
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
}


// The name of the class of an object.
//
// The read of the metadata is the one read that can fault on an object that
// is not the one it was meant for, so it is done in a function of its own: a
// function that needs no unwinding can be guarded.
const char* RawClassName(const CabbirdIl2CppApiV1* api, Object* object) noexcept {
    if (!api || !object) return nullptr;
    Class* klass = nullptr;
    __try {
        klass = api->il2cpp_object_get_class(object);
        if (!klass) return nullptr;
        const auto* type = api->il2cpp_class_get_type(klass);
        if (!type) return nullptr;
        return api->il2cpp_type_get_name(type);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return nullptr;
    }
}

// The name of the class of an object.
std::string ClassName(const Runtime& runtime, Object* object) {
    const char* name = RawClassName(&runtime.Functions(), object);
    struct OwnedName final {
        const CabbirdIl2CppApiV1& api;
        const char* value;
        ~OwnedName() { if (value) api.il2cpp_free(const_cast<char*>(value)); }
    } owned{runtime.Functions(), name};
    return name ? std::string(name) : std::string();
}

// ---------------------------------------------------------------------------
// The creatures that are alive right now
// ---------------------------------------------------------------------------


// The creatures that are alive around the player, with the rarity of each.
//
// The game keeps the creatures that are alive itself, so this list is its own:
// every monster that has been spawned and is still in the world. The rarity
// of the individual is on the creature itself, which is the one place where
// the game says what this one creature is.
//
// How many of them there are depends on how far the game shows them, and the
// game has that in its own settings.
void ReadAliveCreatures(const Runtime& runtime, Context& c) {
    c.alive_.clear();

    CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
    if (!c.player || !c.player->snapshot ||
        !Succeeded(c.player->snapshot(c.player->user, &player)) ||
        (player.flags & CABBIRD_UNITY_PLAYER_V1_VALID) == 0) return;
    c.playerPosition_[0] = player.position[0];
    c.playerPosition_[1] = player.position[1];
    c.playerPosition_[2] = player.position[2];
    c.playerKnown_ = true;
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: the player is at " +
            std::to_string(player.position[0]) + ", " + std::to_string(player.position[1]) + ", " +
            std::to_string(player.position[2]);
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }

    std::uint32_t noList{}, noCount{}, noItem{}, noData{}, noPlace{};
    // The creatures that are alive. The other list of the game holds the ones
    // that are gone as well, and the data of those is not there any more.
    Object* list{};
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::AllAliveEntity)], nullptr, nullptr, list) ||
        !list) {
        ++noList;
    } else {
    Root listRoot(runtime, list);
    std::int32_t count{};
    if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"),
            listRoot.get(), nullptr, count) || count <= 0) {
        ++noCount;
    } else {
    const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"});
    if (!item) {
        ++noItem;
    } else {
    c.aliveCount_ = count;

    // The data of a creature. A monster of the world is a WorldEntity, and
    // its data is the worldData of it, not the data of the plain entity.

    // The classes the data of a creature can have. They are found once, for
    // the walk is over many of them.
    // The classes are found in the assembly the game keeps them in, for the
    // same class in another assembly is another class, and the pointer of it
    // is another one.
    auto* monsterClass = runtime.FindClass(kAssembly, kBigWorld, "MonsterData");


    // The id a creature has in the game. It tells one creature from another
    // of the same kind, which the name does not. The method is asked for
    // here and not in the table of the methods, for a build that has not it
    // is still good without it.
    const auto* entityIdMethod = monsterClass
        ? runtime.FindMethodBySignature(monsterClass, "get_entityId", {}) : nullptr;

    for (std::int32_t index = 0; index < count && index < 4096; ++index) {
        auto position = index;
        void* indexArgs[]{&position};
        // The item of the list is a handle, and a handle is an object. The
        // runtime gives the object itself for such a thing, and the box of a
        // value is not the thing here.
        Object* handle{};
        if (!Invoke(runtime, item, listRoot.get(), indexArgs, handle) || !handle) continue;
        // A handle that is not valid any more stands for a creature that is
        // gone, and its data is not there any more.
        {
            bool valid{};
            if (!Value(runtime, c.methods_[static_cast<std::size_t>(Call::HandleValid)], handle, nullptr,
                    valid)) continue;
            if (!valid) continue;
        }
        Object* entity{};
        if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::HandleEntity)], handle, nullptr,
                entity) || !entity) continue;
        Object* data{};
        // The world data of a monster is the one that carries its rarity.
        // The data is a field of a generic class, and the runtime knows it
        // under the type it was given, which is not the type the field was
        // declared with. It is read by its name, and what it is, is checked
        // by the class of the value further down.
        if (!ReadReference(runtime, entity, "worldData", data) || !data) {
            data = nullptr;
            ReadReference(runtime, entity, "data", data);
        }
        if (!data) { ++noData; continue; }

        AliveCreature creature;
        // The name of the class of the data of the creature, for the dump can
        // say what it was.
        creature.dataClass = ClassName(runtime, data);
        // The place the creature stands. The data of a creature does not
        // always know it, so the movement of it is asked as well.
        Vector3 place{};
        if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::DataPosition)], data, nullptr, place) &&
                std::isfinite(place.x) && std::isfinite(place.y) && std::isfinite(place.z)) {
            creature.position[0] = place.x;
            creature.position[1] = place.y;
            creature.position[2] = place.z;
            const double dx = place.x - player.position[0];
            const double dy = place.y - player.position[1];
            const double dz = place.z - player.position[2];
            creature.distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        } else {
            ++noPlace;
            creature.distance = -1.0;
        }

        // The rarity of this one creature. The game says it here, and this is
        // the only place where it says it for a single creature.
        //
        // Only a monster has it. The others have no such word, and asking for
        // it on them would read a place that is not there.
        if (creature.dataClass == kMonsterDataName) {
            Value(runtime, c.methods_[static_cast<std::size_t>(Call::SpecialType)], data, nullptr,
                creature.specialType);
            Value(runtime, c.methods_[static_cast<std::size_t>(Call::ColorfulId)], data, nullptr,
                creature.colorfulId);
            Value(runtime, c.methods_[static_cast<std::size_t>(Call::SpecialParam)], data, nullptr,
                creature.specialParam);
            bool notCatch{};
            Value(runtime, c.methods_[static_cast<std::size_t>(Call::NotCanBeCatch)], data, nullptr,
                notCatch);
            creature.canCatch = !notCatch;
            if (entityIdMethod) {
                Value(runtime, entityIdMethod, data, nullptr, creature.entityId);
            }

            // The name of the creature, and the pet it is. The tables of the
            // game know the names, and the row of the table is found through
            // the unit the creature stands on.
            Object* unit{};
            if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::BelongUnit)], data, nullptr,
                    unit) && unit) {
                std::int32_t configId{};
                if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::UnitConfigId)], unit, nullptr,
                        configId) && configId) {
                    creature.enemyId = configId;
                    const auto base = c.enemyBasePet_.find(configId);
                    if (base != c.enemyBasePet_.end()) creature.petId = base->second;
                    const auto enemy = c.enemyNames_.find(configId);
                    if (enemy != c.enemyNames_.end()) creature.name = enemy->second;
                }
            }
            // The pet of the creature, from the table of its own.
            if (!creature.petId) {
                Object* config{};
                if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MonsterConfig)], data, nullptr,
                        config) && config) {
                    Value(runtime, c.methods_[static_cast<std::size_t>(Call::EnemyPetId)], config, nullptr,
                        creature.petId);
                }
            }
            if (creature.name.empty()) {
                const auto pet = c.petNames_.find(creature.petId);
                if (pet != c.petNames_.end()) creature.name = pet->second;
            }
        }

        c.alive_.push_back(std::move(creature));
    }
    }
    }
    }
    // The nearest pet of every kind that is alive. The rows of the map show
    // the place of the group, and the pets of a group stand around it: when
    // the player stands near a group, the place of the pet is known, and the
    // row is corrected with it.
    c.nearestByPet_.clear();
    for (const auto& creature : c.alive_) {
        if (!creature.canCatch) continue;
        if (!creature.petId) continue;
        if (creature.distance < 0.0) continue;
        const auto found = c.nearestByPet_.find(creature.petId);
        if (found == c.nearestByPet_.end() || creature.distance < found->second.distance) {
            c.nearestByPet_[creature.petId] = creature;
        }
    }
    // The nearest ones come first, for the list is read by the eye.
    std::sort(c.alive_.begin(), c.alive_.end(),
        [](const AliveCreature& a, const AliveCreature& b) { return a.distance < b.distance; });
    {
        const std::string detail = "RarityScanFast: the alive creatures: " +
            std::to_string(c.aliveCount_) + " in the list, " +
            std::to_string(c.alive_.size()) + " read, " +
            std::to_string(c.aliveCatchable_) + " pets, " +
            std::to_string(c.aliveRare_) + " rare, " +
            std::to_string(c.alivePetsNear20_) + "/" + std::to_string(c.alivePetsNear35_) + "/" +
            std::to_string(c.alivePetsNear50_) + "/" + std::to_string(c.alivePetsUnder100_) +
            " by distance, " +
            std::to_string(noList) + " no list, " + std::to_string(noCount) + " no count, " +
            std::to_string(noItem) + " no item, " + std::to_string(noData) + " no data, " +
            std::to_string(noPlace) + " no place";
        // The line is said when it says something new. The creatures are read
        // on an interval, and the log is for the man, not for the machine.
        if (detail != c.aliveSummary_) {
            c.aliveSummary_ = detail;
            if (c.core && c.core->log) {
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
    }
    // The rare ones that are alive. The game says of each of them what it
    // is, and that is the truth about the one creature. The creatures are
    // read on an interval, so the list is said once for every list that is
    // not the one said before, and not on every reading. A creature walks
    // about, so its place is kept to ten metres: a list that differs only
    // in the steps of the creatures says nothing new.
    {
        const auto tenMetres = [](double value) {
            return std::to_string(static_cast<long long>(std::round(value / 10.0) * 10.0));
        };
        std::string listed;
        for (const auto& creature : c.alive_) {
            if (creature.specialType <= 0) continue;
            listed += (listed.empty() ? "" : "; ") + creature.name +
                " rarity " + std::to_string(creature.specialType) +
                " near " + tenMetres(creature.position[0]) + ", " + tenMetres(creature.position[1]) +
                ", " + tenMetres(creature.position[2]);
        }
        if (listed != c.aliveRareSummary_) {
            c.aliveRareSummary_ = listed;
            if (!listed.empty() && c.core && c.core->log) {
                const std::string detail = "RarityScanFast: rare creatures are alive: " + listed;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
    }
    // How many of them there are, and how many of them are of a rare form.
    c.aliveTotal_ = 0;
    c.aliveRare_ = 0;
    c.aliveCatchable_ = 0;
    c.aliveMaxDistance_ = 0.0;
    c.alivePetsNear20_ = 0;
    c.alivePetsNear35_ = 0;
    c.alivePetsNear50_ = 0;
    c.alivePetsUnder100_ = 0;
    for (const auto& creature : c.alive_) {
        ++c.aliveTotal_;
        if (creature.specialType > 0) ++c.aliveRare_;
        if (creature.canCatch) {
            ++c.aliveCatchable_;
            // How far the game keeps the pets. The one that is the farthest
            // away says how wide the range is in truth.
            if (creature.distance > c.alivePetDistance_) c.alivePetDistance_ = creature.distance;
            // The pets are counted by how far they are, for the range the
            // game keeps them in is what the walk has to be built around.
            // A pet of another scene is far away and is not of this one.
            if (creature.distance >= 0.0 && creature.distance < 20.0) ++c.alivePetsNear20_;
            else if (creature.distance < 35.0) ++c.alivePetsNear35_;
            else if (creature.distance < 50.0) ++c.alivePetsNear50_;
            else if (creature.distance < 100.0) ++c.alivePetsUnder100_;
            // The pets the walk has found. They are counted apart, for the
            // same pet is seen again from the next place.
            if (creature.entityId) c.sweepPets_.insert(creature.entityId);
            // A rare one is what the walk is for.
            if (creature.specialType > 0 && creature.entityId) c.sweepRareIds_.insert(creature.entityId);
        }
        // How far the game keeps them. The one that is the farthest away says
        // how wide the range of the AOI is in truth.
        if (creature.distance > c.aliveMaxDistance_) c.aliveMaxDistance_ = creature.distance;
    }
    // The rare pets that are alive are kept, for they are found while the
    // player walks over the map and the walk goes on.
    for (const auto& creature : c.alive_) {
        if (!creature.canCatch) continue;
        if (creature.specialType <= 0) continue;
        if (creature.name.empty()) continue;
        if (!creature.entityId) continue;
        const auto key = std::make_tuple(c.worldId_, creature.petId, creature.specialType);
        const auto found = c.liveFound_.find(key);
        if (found != c.liveFound_.end()) {
            // The place of the creature is kept up to date, for it walks about.
            for (std::size_t axis = 0; axis < 3; ++axis)
                found->second.position[axis] = creature.position[axis];
            // The id of the creature is the newest one, for the old one is
            // of an area that is gone.
            found->second.objectId = creature.entityId;
            found->second.name = creature.name;
            continue;
        }
        Target target;
        target.enemyId = creature.enemyId;
        target.name = creature.name;
        target.petName = creature.name;
        target.category = RarityLabel(c.text, creature.specialType);
        target.rarity = target.category;
        target.kind = "entity";
        target.completion = c.text.Text("state.alive", "Alive");
        target.specialType = creature.specialType;
        target.colorfulId = creature.colorfulId;
        target.specialValue = creature.specialParam;
        target.petId = creature.petId;
        target.worldId = c.worldId_;
        target.objectId = creature.entityId;
        for (std::size_t axis = 0; axis < 3; ++axis) target.position[axis] = creature.position[axis];
        c.liveFound_.emplace(key, std::move(target));
    }

    // The pets that are alive become rows of the list. The game says of each
    // of them what it is, and where it stands, so these rows need nothing
    // from the tables of the map.
    c.aliveTargets_.clear();
    c.aliveRead_ = true;
    for (const auto& creature : c.alive_) {
        // Only the ones that can be caught are pets. The others are the
        // player, the pets of the player, the men of the world and the
        // things that lie on the ground.
        if (!creature.canCatch) continue;
        if (creature.name.empty()) continue;
        Target target;
        target.enemyId = creature.enemyId;
        target.objectId = creature.entityId;
        target.name = creature.name;
        target.petName = creature.name;
        target.category = RarityLabel(c.text, creature.specialType);
        target.rarity = target.category;
        target.kind = "entity";
        target.completion = c.text.Text("state.alive", "Alive");
        target.specialType = creature.specialType;
        target.colorfulId = creature.colorfulId;
        target.specialValue = creature.specialParam;
        target.petId = creature.petId;
        target.worldId = c.worldId_;
        for (std::size_t axis = 0; axis < 3; ++axis) target.position[axis] = creature.position[axis];
        c.aliveTargets_.push_back(std::move(target));
    }
}

// ---------------------------------------------------------------------------
// How far the game shows the world around the player
// ---------------------------------------------------------------------------

// How far the game shows the enemies around the player.
//
// The game keeps the world in pieces and shows the ones near the player, so
// an enemy stands only within a certain distance of the player. The distance
// is kept by the game and depends on the quality that is set, so it is read
// from the game rather than written down here.
// The distances the game keeps for the area of interest.
//
// The area of interest is GRADED: an entity that is far away is still kept,
// it is only drawn with less detail.  So the distance at which an enemy
// stops being drawn in full is NOT the distance at which the game stops
// knowing about it.
//
// Three distances are kept and all three are read here, because one of them
// on its own says little:
//   visible      -- the whole area of interest, how far the game keeps entities
//   enemyVisible -- from where on an enemy is drawn in full
//   enemyHidden  -- from where on an enemy is not drawn at all
// The three distances, read from the one that holds them.
//
// The area of interest is GRADED: an entity that is far away is still kept,
// it is only drawn with less detail.  So the distance at which an enemy
// stops being drawn in full is NOT the distance at which the game stops
// knowing about it.
//
// The three distances the game keeps, and all three are read here, because one
// of them on its own says little:
//   visible      -- the whole area of interest, how far the game keeps entities
//   enemyVisible -- from where on an enemy is drawn in full
//   enemyHidden  -- from where on an enemy is not drawn at all
AoiRanges AoiRangeOf(const Runtime& runtime) {
    AoiRanges ranges{};
    const auto& api = runtime.Functions();
    // The manager of the pieces of the world.
    auto* worldClass = runtime.FindClassAnyImage("Lens.Gameplay.Modules.Azur", "AzurWorld");
    if (!worldClass) return ranges;
    const auto* getAoi = runtime.FindMethodBySignature(worldClass, "get_AOI", {});
    Object* manager{};
    if (!getAoi || !Invoke(runtime, getAoi, nullptr, nullptr, manager) || !manager) return ranges;
    // The one that holds the distances.
    const auto* getGetter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(manager),
        "get_RangeGetter", {});
    Object* getter{};
    if (!getGetter || !Invoke(runtime, getGetter, manager, nullptr, getter) || !getter) {
        return ranges;
    }
    auto* klass = api.il2cpp_object_get_class(getter);
    const auto read = [&](const char* name, std::int32_t& out) {
        const auto* method = runtime.FindMethodBySignature(klass, name, {});
        std::int32_t value{};
        if (method && Value(runtime, method, getter, nullptr, value) && value > 0) out = value;
    };
    read("GetAOIVisibleRange", ranges.visible);
    read("GetEnemyVisibleRange", ranges.enemyVisible);
    read("GetEnemyInvisibleDist", ranges.enemyHidden);
    return ranges;
}



// The names of the big maps.
//
// The game keeps three of them apart, and each one has its own coordinates.
// The names are the game's own, so the list says which map a pet stands in.
std::string_view WorldName(Context& c, std::int32_t worldId) {
    switch (worldId) {
        case 100: return c.words.Text("map.100", "Verdant Valley");
        case 101: return c.words.Text("map.101", "Flis City");
        case 200: return c.words.Text("map.200", "Xialulu Village");
        default: return {};
    }
}

// The word of a source of a row.
//
// The source of a row is the name the plugin keeps a row under: where the
// row was read from. The name is what the setting of the filter stores, so
// it stays as it is; the window shows the word of it in the language of the
// player. A source the plugin has no word for is shown as it is named.
const std::string& SourceLabel(Context& c, const std::string& source) {
    if (source == "entity") return c.words.Text("source.live", "Nearby");
    if (source == "member") return c.words.Text("source.member", "Group member");
    if (source == "map") return c.words.Text("source.map", "Server map list");
    if (source == "catalog") return c.words.Text("source.catalog", "Collectible catalogue");
    if (source == "group") return c.words.Text("source.group", "Enemy group");
    if (source == "node") return c.words.Text("source.node", "Map node");
    if (source == "FixedEnemies" || source == "RandomEnemies" || source == "ChestEnemies")
        return c.words.Text("source.enemies", "Enemy group object");
    if (source == "Npc") return c.words.Text("source.npc", "NPC");
    if (source == "NpcKiBo") return c.words.Text("source.npc_kibo", "NPC kibo");
    return source;
}

// The names of the areas of every map.
//
// The game keeps its big maps apart, and each of them holds areas with a
// Chinese name of their own. The names tell the maps apart, which the bare
// numbers of the world ids do not.
std::map<std::int32_t, std::string> BuildAreaNames(const Runtime& runtime, Context& c) {
    std::map<std::int32_t, std::string> names;
    std::string failure;
    WalkTable(runtime, c, "TDWorldAreaTable", "Azur.Gameplay.Table.TDWorldArea",
        [&](std::int32_t , Object* row) -> bool {
            const auto& api = runtime.Functions();
            auto* rowClass = api.il2cpp_object_get_class(row);
            const auto* sceneGetter = runtime.FindMethodBySignature(rowClass, "get_sceneId", {});
            std::int32_t sceneId{};
            if (!sceneGetter || !StructValue(runtime, sceneGetter, row, sceneId) || !sceneId) return true;
            // The name of the area, and the name of the city it belongs to.
            std::string name;
            const auto* nameGetter = runtime.FindMethodBySignature(rowClass, "get_name", {});
            name = LocalizedName(runtime, c, row, nameGetter);
            std::string city;
            const auto* cityGetter = runtime.FindMethodBySignature(rowClass, "get_multiPlayerCityName", {});
            if (cityGetter) city = LocalizedName(runtime, c, row, cityGetter);
            if (!city.empty()) {
                names[sceneId] = city;
            } else if (name.empty() || names.count(sceneId)) {
                if (!name.empty() && !names.count(sceneId)) names[sceneId] = name;
            } else {
                names[sceneId] = name;
            }
            return true;
        }, &failure);
    return names;
}

void BuildNameTables(const Runtime& runtime, Context& c) {
    if (c.tablesReady_) return;
    const auto& api = runtime.Functions();
    std::string enemyFailure, groupFailure, petFailure, collectingFailure;
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: reading the enemy table";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
    WalkTable(runtime, c, "TDEnemyTable", "Azur.Gameplay.Table.TDEnemy", [&](std::int32_t id, Object* row) -> bool {
        const auto* getter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), "get_name", {});
        const auto name = LocalizedName(runtime, c, row, getter);
        if (!name.empty()) c.enemyNames_[id] = name;
        // The pet this enemy is: the caught pets are listed by that id.
        const auto* base = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
            "GetBasePetId", {});
        std::int32_t petId{};
        if (base && StructValue(runtime, base, row, petId) && petId) c.enemyBasePet_[id] = petId;
        // The unit the enemy stands on. The group's list holds ids of that
        // kind, so the enemy is found through it as well.
        const auto* unit = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
            "get_unitId", {});
        std::int32_t unitId{};
        if (unit && StructValue(runtime, unit, row, unitId) && unitId) {
            c.enemyUnit_[unitId] = id;
            if (!name.empty()) c.enemyNames_[unitId] = name;
            if (petId) c.enemyBasePet_[unitId] = petId;
        }
        return true;
    }, &enemyFailure);
    WalkTable(runtime, c, "TDWorldEnemyGroupTable", "Azur.Gameplay.Table.TDWorldEnemyGroup",
        [&](std::int32_t id, Object* row) -> bool {
            const auto* getter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
                "GetEnemyList", {});
            Object* list{};
            if (!getter || !StructInvoke(runtime, getter, row, list) || !list) return true;
            Root listRoot(runtime, list);
            std::int32_t count{};
            if (!Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"),
                    listRoot.get(), nullptr, count) || count <= 0) return true;
            const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
            if (!item) return true;
            std::vector<std::int32_t> enemies;
            for (std::int32_t index = 0; index < count; ++index) {
                std::int32_t enemy{};
                void* indexArgs[]{&index};
                if (Value(runtime, item, listRoot.get(), indexArgs, enemy)) enemies.push_back(enemy);
            }
            c.groupEnemies_[id] = std::move(enemies);
            return true;
        }, &groupFailure);

    // The group's enemy list holds ids of their own kind. The enemy pack
    // table links them to the enemy they stand for.
    std::string packFailure;
    WalkTable(runtime, c, "TDEnemyPackTable", "Azur.Gameplay.Table.TDEnemyPack",
        [&](std::int32_t id, Object* row) -> bool {
            const auto* getter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
                "get_enemyId", {});
            std::int32_t enemyId{};
            if (getter && StructValue(runtime, getter, row, enemyId) && enemyId)
                c.enemyPackEnemy_[id] = enemyId;
            return true;
        }, &packFailure);

    // The pet table: the pets by their own id, so a caught pet can be matched.
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: reading the pet table";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
    // The categories the game keeps its collectibles in. Their names are the
    // names the game itself gives the rarities, so the rare kinds of pet can
    // be named the way the game names them.
    WalkTable(runtime, c, "TDWorldCollectingTypeTable", "Azur.Gameplay.Table.TDWorldCollectingType",
        [&](std::int32_t id, Object* row) -> bool {
            const auto* getter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), "get_name", {});
            const auto name = LocalizedName(runtime, c, row, getter);
            if (!name.empty()) c.collectingTypes_[id] = name;
            return true;
        }, &collectingFailure);
    WalkTable(runtime, c, "TDPetTable", "Azur.Gameplay.Table.TDPet", [&](std::int32_t id, Object* row) -> bool {
        const auto* getter = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row), "get_name", {});
        const auto name = LocalizedName(runtime, c, row, getter);
        if (!name.empty()) c.petNames_[id] = name;
        // The number of the pet in the codex of the game.
        {
            const auto* number = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
                "get_iconographyNum", {});
            std::int32_t value{};
            if (number && StructValue(runtime, number, row, value)) c.petIconography_[id] = value;
        }
        // How many times a pet of this kind may be reported to the codex,
        // and how many rewards that gives.
        {
            const auto* times = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
                "get_iconographyreporttimes", {});
            std::int32_t value{};
            if (times && StructValue(runtime, times, row, value)) c.petReportTimes_[id] = value;
        }
        // The rarity of the kind of pet. A rare kind is rare wherever it
        // stands, so this holds for the whole map and not only for what the
        // server has told about.
        const auto* rare = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
            "get_petrare", {});
        std::int32_t rarity{};
        if (rare && StructValue(runtime, rare, row, rarity) && rarity > 0) c.petRare_[id] = rarity;
        // The weights of the rare forms of this kind of pet. They say how
        // likely each form is, so a place can be judged by it.
        const auto* weights = runtime.FindMethodBySignature(api.il2cpp_object_get_class(row),
            "get_petSpecialWeight", {});
        Object* table{};
        // The method belongs to the row, which is a value, so it is called on
        // the data behind the box.
        if (weights && StructInvoke(runtime, weights, row, table) && table) {
            ReadIntWeights(runtime, table, [&](std::int32_t key, std::int32_t weight) {
                c.petSpecialWeight_[id][key] = weight;
                return true;
            });
        }
        return true;
    }, &petFailure);
    // The tables are taken as ready only when the names are there: a walk that
    // ran before the game had made its tables must be tried again, or the
    // codex would stay empty for the whole session.
    if (!c.petNames_.empty()) {
        c.tablesReady_ = true;
        if (!c.namesLogged_ && c.core && c.core->log) {
            c.namesLogged_ = true;
            const std::string detail = "RarityScanFast: the name tables hold " +
                std::to_string(c.petNames_.size()) + " pets";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
    }
}

// The enemy of the rare member of a group, by the enemy's own id.
//
// The group's enemy list holds ids of their own kind, so a group entry is
// resolved in two steps: the list gives the pack, and the pack names the
// enemy. The chain that led there is kept, so a step that fails is visible.
std::int32_t GroupEnemyAt(const Context& c, std::int32_t groupId, std::int32_t specialIndex, Json* chain) {
    const auto fail = [&](const char* where) {
        if (chain) (*chain)["enemyFail"] = where;
        return std::int32_t{0};
    };
    const auto group = c.groupEnemies_.find(groupId);
    if (group == c.groupEnemies_.end()) return fail("group not in table");
    if (chain) (*chain)["groupEnemies"] = static_cast<std::int32_t>(group->second.size());
    if (group->second.empty()) return fail("group has no enemies");
    if (specialIndex < 0 || specialIndex >= static_cast<std::int32_t>(group->second.size()))
        return fail("member index out of range");
    const auto listed = group->second[static_cast<std::size_t>(specialIndex)];
    if (chain) (*chain)["listedId"] = listed;
    // The listed id is the pack's id, so the enemy is one step further.
    const auto pack = c.enemyPackEnemy_.find(listed);
    if (pack != c.enemyPackEnemy_.end()) {
        if (chain) (*chain)["packEnemy"] = pack->second;
        // The pack names the enemy's unit; the unit names the enemy.
        const auto unit = c.enemyUnit_.find(pack->second);
        if (unit != c.enemyUnit_.end()) {
            if (chain) (*chain)["unitEnemy"] = unit->second;
            return unit->second;
        }
        return pack->second;
    }
    // It may be the enemy's own id, or its unit's.
    if (c.enemyNames_.count(listed) || c.enemyBasePet_.count(listed)) return listed;
    const auto unit = c.enemyUnit_.find(listed);
    if (unit != c.enemyUnit_.end()) {
        if (chain) (*chain)["unitEnemy"] = unit->second;
        return unit->second;
    }
    return fail("pack not in table");
}

std::int32_t ResolveRareEnemy(const Runtime& runtime, Context& c, std::int32_t objectId,
    std::int32_t specialIndex, Json* chain) {
    const auto fail = [&](const char* where) {
        if (chain) (*chain)["enemyFail"] = where;
        return std::int32_t{0};
    };
    if (!c.worldId_) return fail("no world id");
    Object* row{};
    std::int32_t rowId = objectId;
    std::int32_t world = c.worldId_;
    void* rowArgs[]{&rowId, &world};
    if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapRow)], nullptr, rowArgs, row) || !row)
        return fail("no map row");
    Root rowRoot(runtime, row);
    std::int32_t expandId{};
    if (!StructValue(runtime, c.methods_[static_cast<std::size_t>(Call::MapExpandId)], rowRoot.get(), expandId))
        return fail("no expand id");
    if (chain) (*chain)["expandId"] = expandId;
    if (!expandId) return fail("expand id is zero");
    return GroupEnemyAt(c, expandId, specialIndex, chain);
}

// The name of the rare pet of a group, from the group's configuration.
std::string RarePetName(const Runtime& runtime, Context& c, std::int32_t objectId,
    std::int32_t specialIndex) {
    const auto enemyId = ResolveRareEnemy(runtime, c, objectId, specialIndex, nullptr);
    if (!enemyId) return {};
    const auto enemy = c.enemyNames_.find(enemyId);
    if (enemy == c.enemyNames_.end()) return {};
    return enemy->second;
}

// The pet of the rare member of a group, by the pet's own id. The caught pets
// are listed by that id, so this is what tells a caught pet from a free one.
std::int32_t RarePetId(const Runtime& runtime, Context& c, std::int32_t objectId,
    std::int32_t specialIndex, Json* chain) {
    const auto enemyId = ResolveRareEnemy(runtime, c, objectId, specialIndex, chain);
    if (!enemyId) return {};
    const auto base = c.enemyBasePet_.find(enemyId);
    if (base == c.enemyBasePet_.end()) {
        if (chain) (*chain)["petIdFail"] = "enemy has no base pet";
        return {};
    }
    if (chain) (*chain)["basePet"] = base->second;
    return base->second;
}

// The name of any pet of a group: the rare one at the special index, or the
// first one of the group.
std::string PetName(const Runtime& runtime, Context& c, std::int32_t objectId, std::int32_t specialIndex) {
    const auto rare = RarePetName(runtime, c, objectId, specialIndex);
    if (!rare.empty()) return rare;
    return RarePetName(runtime, c, objectId, 0);
}

// Walk the values of a dictionary.
//
// The values are read through the collection of values the dictionary keeps
// and not through the pairs of its enumerator.  A pair is a value of the
// framework, and the fields of a pair hold a key and a value whose types
// differ from one dictionary to another, so a pair is not read here at all:
// the collection of the values gives the objects themselves, and their
// classes are checked by the caller.
template <class Fn>
bool ForEachDictionaryValue(const Runtime& runtime, Object* dictionary, Fn&& visit) {
    if (!dictionary) return false;
    const auto* getValues = Member(runtime, dictionary, "get_Values", {});
    if (!getValues) return false;
    Object* values{};
    if (!Invoke(runtime, getValues, dictionary, nullptr, values) || !values) return false;
    Root valuesRoot(runtime, values);
    const auto* getEnumerator = Member(runtime, valuesRoot.get(), "GetEnumerator", {});
    if (!getEnumerator) return false;
    Object* enumerator{};
    if (!Invoke(runtime, getEnumerator, valuesRoot.get(), nullptr, enumerator) || !enumerator) return false;
    Root root(runtime, enumerator);
    const auto* moveNext = Member(runtime, root.get(), "MoveNext", {}, "System.Boolean");
    const auto* current = Member(runtime, root.get(), "get_Current", {});
    if (!moveNext || !current) return false;
    for (std::uint32_t guard = 0; guard < 200000; ++guard) {
        // The enumerator of a collection is a value, so the calls are made
        // on the data behind the box.
        auto* storage = reinterpret_cast<Object*>(runtime.Functions().il2cpp_object_unbox(root.get()));
        if (!storage) break;
        bool more{};
        if (!Value(runtime, moveNext, storage, nullptr, more) || !more) break;
        Object* value{};
        if (!Invoke(runtime, current, storage, nullptr, value) || !value) break;
        if (!visit(value)) break;
    }
    return true;
}

// The pet store: the player's caught pets. The pet data holds the rarity the
// pet was caught with, which is what tells a caught pet from a free one.
// The pets the player owns.
//
// The store is read again every time the map is read: the player catches
// pets while the game runs, and the number of the pets of a kind is what
// the player is after. The lists are built again from nothing, for a list
// that is only added to would count the same pet again and again.
// What the codex of the game says about every kind of pet.
//
// The store answers with the level the pet has reached in the codex and the
// experience it has there. That level is the count of the catches, said by
// the game itself, so it is what the row shows.
//
// This is read now and then, and not only when the map is walked over: the
// player catches pets while the game runs, and the count must follow.
bool ReadCatalog(const Runtime& runtime, Context& c) {
    auto* petStore = c.petStore_.Get(runtime);
    if (!petStore) {
        if (!c.catalogProbeLogged_ && c.core && c.core->log) {
            c.catalogProbeLogged_ = true;
            const std::string detail = "RarityScanFast: the pet store of the game is not there yet";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        return false;
    }
    const auto& api = runtime.Functions();
    const auto* getInfo = Member(runtime, petStore, "GetPetCatalogInfo", {"System.Int32"});
    if (!getInfo) {
        if (!c.catalogProbeLogged_ && c.core && c.core->log) {
            c.catalogProbeLogged_ = true;
            const std::string detail = "RarityScanFast: PetStore.GetPetCatalogInfo is not there";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        return false;
    }
    std::map<std::int32_t, std::pair<std::int32_t, std::int32_t>> fresh;
    for (const auto& entry : c.petNames_) {
        std::int32_t configId = entry.first;
        void* args[]{&configId};
        Object* tuple{};
        if (!Invoke(runtime, getInfo, petStore, args, tuple) || !tuple) continue;
        // The tuple is a value of two numbers of thirty-two bits. The two are
        // read by the names the framework gives its fields, so the layout of
        // the value is not written down here.
        auto* tupleClass = const_cast<Class*>(api.il2cpp_object_get_class(tuple));
        auto* firstField = runtime.FindField(tupleClass, "Item1");
        auto* secondField = runtime.FindField(tupleClass, "Item2");
        if (!firstField || !secondField) continue;
        // The two numbers are read as numbers of thirty-two bits, so the
        // fields are checked before they are read.
        if (runtime.TypeName(api.il2cpp_field_get_type(firstField)) != "System.Int32" ||
            runtime.TypeName(api.il2cpp_field_get_type(secondField)) != "System.Int32") {
            continue;
        }
        std::int32_t level{};
        std::int32_t experience{};
        api.il2cpp_field_get_value(tuple, firstField, &level);
        api.il2cpp_field_get_value(tuple, secondField, &experience);
        fresh[configId] = {level, experience};
    }
    if (fresh.empty()) return false;
    // The count of the catches is the level of the codex, and the experience
    // moves with every catch: a record that changes only in the experience is
    // the same record for the list, and the list is not rebuilt for it.
    if (fresh.size() == c.catalogInfo_.size()) {
        bool same = true;
        for (const auto& entry : fresh) {
            const auto known = c.catalogInfo_.find(entry.first);
            if (known == c.catalogInfo_.end() || known->second.first != entry.second.first) {
                same = false;
                break;
            }
        }
        if (same) {
            // The levels are the same, so the counts are the same. The
            // experience is kept fresh without a rebuild of the list.
            c.catalogInfo_ = std::move(fresh);
            return false;
        }
    }
    c.catalogInfo_ = std::move(fresh);
    return true;
}

void ReadCaughtPets(const Runtime& runtime, Context& c) {
    auto* petStore = c.petStore_.Get(runtime);
    if (!petStore) return;
    const auto& api = runtime.Functions();
    auto* petStoreClass = api.il2cpp_object_get_class(petStore);

    // What the codex of the game says about every kind of pet.
    ReadCatalog(runtime, c);

    Object* dict{};
    const auto* getOwn = runtime.FindMethodBySignature(petStoreClass, "GetOwnPetDic", {});
    if (!getOwn || !Invoke(runtime, getOwn, petStore, nullptr, dict) || !dict) return;
    // The lists are built again.
    c.caughtConfigIds_.clear();
    c.caughtRarityFlags_.clear();
    c.caughtFeatures_.clear();
    c.specialCounts_.clear();
    c.featureCounts_.clear();
    const auto* isSpecial = runtime.FindMethodBySignature(petStoreClass, "GetIsSpecial", {"System.UInt64"});
    const auto* isFlash = runtime.FindMethodBySignature(petStoreClass, "GetIsFlash", {"System.UInt64"});
    const auto* isColor = runtime.FindMethodBySignature(petStoreClass, "GetIsColor", {"System.UInt64"});
    const auto ask = [&](const Method* method, std::uint64_t guid) -> int {
        if (!method || !guid) return -1;
        bool answer{};
        void* args[]{&guid};
        if (!Value(runtime, method, petStore, args, answer)) return -1;
        return answer ? 1 : 0;
    };
    // The four words of a pet are read through fields that are looked up
    // once for the class of the pets: the player owns many pets of one
    // class, and a lookup by name walks the tables of the game every time.
    // A field is read only while the game keeps it as the type it was read
    // as, which is a property of the class.
    Class* petClass{};
    const Field *configIdField{}, *featureField{}, *specialField{}, *guidField{};
    ForEachDictionaryValue(runtime, dict, [&](Object* pet) -> bool {
        if (!pet) return true;
        std::int32_t configId{};
        std::uint32_t feature{}, special{};
        std::uint64_t guid{};
        auto* petClassNow = const_cast<Class*>(api.il2cpp_object_get_class(pet));
        if (petClassNow != petClass) {
            petClass = petClassNow;
            configIdField = CheckedField(runtime, pet, "configId", "System.Int32");
            featureField = CheckedField(runtime, pet, "feature", "System.UInt32");
            specialField = CheckedField(runtime, pet, "special", "Protocal.Cs.PetSpecialType");
            guidField = CheckedField(runtime, pet, "guid", "System.UInt64");
        }
        if (configIdField) api.il2cpp_field_get_value(pet, const_cast<Field*>(configIdField), &configId);
        if (featureField) api.il2cpp_field_get_value(pet, const_cast<Field*>(featureField), &feature);
        if (specialField) api.il2cpp_field_get_value(pet, const_cast<Field*>(specialField), &special);
        if (guidField) api.il2cpp_field_get_value(pet, const_cast<Field*>(guidField), &guid);
        c.caughtConfigIds_.insert(configId);
        c.caughtFeatures_[configId] = feature;
        ++c.featureCounts_[feature];
        {
            auto& slot = c.caughtRarityFlags_[configId];
            slot.known = true;
            slot.list.push_back({ask(isSpecial, guid) == 1, ask(isFlash, guid) == 1,
                ask(isColor, guid) == 1});
            if (special) slot.specials.push_back(static_cast<std::int32_t>(special));
        }
        if (special) ++c.specialCounts_[special];
        return true;
    });
}

void ProbePetStores(const Runtime& runtime, Context& c) {
    // The stores themselves do not change while the game runs, so they are
    // looked for once. The pets in them change: the player catches pets
    // while the game runs, and the number of them must follow.
    if (c.petStoreProbed_) {
        // The pets are read once a second and not on every frame of the scan:
        // the walk over every pet the player owns is the slow part, and a scan
        // that runs it on every frame of the game stalls the whole-map walk.
        const auto now = Clock::now();
        if (now - c.lastCaughtRead_ >= std::chrono::seconds(1)) {
            c.lastCaughtRead_ = now;
            ReadCaughtPets(runtime, c);
        }
        return;
    }
    const auto& api = runtime.Functions();

    // The store manager keeps the game's stores by type.
    auto* storeManagerClass = runtime.FindClassAnyImage("Lens.Gameplay.UI", "StoreManager");
    Object* manager{};
    if (storeManagerClass) {
        for (const auto* name : {"get_Instance", "get_instance"}) {
            const auto* getInstance = runtime.FindMethodBySignature(storeManagerClass, name, {});
            if (getInstance && Invoke(runtime, getInstance, nullptr, nullptr, manager) && manager) break;
        }
        if (!manager) {
            // The manager may live in a static field. The field is read only
            // when it is static and holds the manager of the stores.
            for (const auto* fieldName : {"m_instance", "s_Instance", "Instance"}) {
                if (ReadStaticField(runtime, storeManagerClass, fieldName, "Lens.Gameplay.UI.StoreManager", manager) && manager) break;
                manager = nullptr;
            }
        }
    }

    Object* petStore{};
    if (!manager && !c.storeProbeLogged_ && c.core && c.core->log) {
        c.storeProbeLogged_ = true;
        const std::string detail = "RarityScanFast: the store manager of the game is not there yet";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
    Json storeNames = Json::array();
    if (manager) {
        // The stores of the game, by the type they keep.
        Object* dict{};
        ReadField(runtime, manager, "m_typeDict",
            "System.Collections.Generic.Dictionary<System.Type,Lens.Gameplay.UI.BaseStore>", dict);
        ForEachDictionaryValue(runtime, dict, [&](Object* store) -> bool {
            if (!store) {
                storeNames.push_back(std::string("null"));
                return true;
            }
            const auto className = runtime.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(store)));
            storeNames.push_back(className);
            if (className == "Lens.Gameplay.UI.PetStore") petStore = store;
            return true;
        });
    }

    if (!petStore && manager && !c.storeNamesLogged_ && c.core && c.core->log) {
        c.storeNamesLogged_ = true;
        const std::string detail = "RarityScanFast: the stores of the game are " + storeNames.dump();
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
    // The caught pets.
    c.petStore_.Set(runtime, petStore);
    // The stores are looked for again on the next walk when the game has not
    // made them yet: a store that is looked for too early must not be taken
    // for a store that does not exist.
    if (petStore) c.petStoreProbed_ = true;
    if (petStore && !c.storeFoundLogged_ && c.core && c.core->log) {
        c.storeFoundLogged_ = true;
        const std::string detail = "RarityScanFast: the pet store is found, the names of the pets are " +
            std::to_string(c.petNames_.size());
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
    ReadCaughtPets(runtime, c);
}

// The rarity a caught pet carries, by the flags the game reports.
CaughtRarity RarityOf(const Context& c, std::int32_t petId) {
    CaughtRarity result;
    const auto found = c.caughtRarityFlags_.find(petId);
    if (found == c.caughtRarityFlags_.end()) return result;
    return found->second;
}

// The flags of a rarity in the map's numbering.
//
// The client's own enum for a caught pet does not run in the same order as the
// one the map data uses, so the three flags the game answers with are what
// tell the rarities apart. The mapping was read off the caught pets: every
// combination with the three flags produced one value, and no other.
//
//   flags (special, flash, colour) -> the rarity
//     none                            0  ordinary
//     colour                          1  the other colour
//     flash                           2  the flashing one
//     flash and colour                3  both
//     special                         4  the star coloured one
//     special and flash               5  the star coloured flashing one
// The state of a pet: whether it was caught.
//
// The player's own list is the authority. The same kind of pet can be caught
// with different rarities, so the rarity has to match: a caught ordinary pet
// says nothing about the star coloured one standing next to it.
//
// The server's own flag is about the group, not about one pet inside it, so
// it is only used for the rare pets, where it means the rare one is gone.
std::string CompletionOf(Context& c, const Target& target, bool wasTaken) {
    const auto caught = c.text.Text("state.caught", "Caught");
    const auto unknown = c.text.Text("state.unknown", "Unknown");
    // The list of the pets the player owns says nothing about this one: it
    // is a history, and the same kind of pet can be caught again and again.
    // The server knows whether the group was resolved.
    if (!target.specialType) return unknown;
    bool cacheIsToday{};
    {
        std::scoped_lock lock(c.cacheDayMutex_);
        cacheIsToday = c.cacheDay_ == SpawnDay(
            c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_);
    }
    if ((cacheIsToday && wasTaken) || c.takenIds_.count({target.worldId, target.objectId})) return caught;
    // The group of the pet stands near the player and the game does not have
    // it among the groups it has created: the pet of it is gone, and the
    // only thing that takes a pet away is the player.
    if (c.playerKnown_ && target.worldId == c.worldId_ && !c.liveGroupIds_.count(target.objectId)) {
        const auto dx = c.playerPosition_[0] - target.position[0];
        const auto dy = c.playerPosition_[1] - target.position[1];
        const auto dz = c.playerPosition_[2] - target.position[2];
        if (dx * dx + dy * dy + dz * dz <= 60.0 * 60.0) return caught;
    }
    return unknown;
}

RarityFlags FlagsOfMapRarity(std::int32_t rarity) {
    switch (rarity) {
        case 1: return {false, false, true};   // the other colour
        case 2: return {false, true, false};   // the flashing one
        case 3: return {false, true, true};    // both
        case 4: return {true, false, false};   // the star coloured one
        case 5: return {true, true, false};    // the star coloured flashing one
        default: return {};
    }
}

// The collectible map walk: the object list per type, the catalogue match and
// the world position. It is the optional, slow half of the scan.
Walk ScanStep(const Runtime& runtime, Context& c) {
    Object *world{}, *map{}, *local{}, *server{}, *manager{};
    if (!WorldState(runtime, c, world, map, local, server, manager)) return Walk::Retry;
    std::int32_t worldId{};
    if (!Value(runtime, c.methods_[static_cast<std::size_t>(Call::WorldId)], world, nullptr, worldId) || !worldId) {
        c.detail_ = "AzurWorld.get_CurWorldId unavailable";
        return Walk::Retry;
    }
    c.worldId_ = worldId;
    std::uint32_t budget = 24;
    while (budget && c.kindIndex_ < c.kinds_.size()) {
        if (!c.entityLoaded_) {
            if (!LoadKind(runtime, c, local)) {
                // One unreadable kind must not end the walk: skip it and keep going.
                ++c.kindIndex_;
                c.entityLoaded_ = false;
                continue;
            }
        }
        if (c.entityIndex_ >= c.entityIds_.size()) {
            ++c.kindIndex_;
            c.entityLoaded_ = false;
            continue;
        }
        std::int32_t id = c.entityIds_[c.entityIndex_++];
        --budget;
        if (!c.seen_.insert(id).second) continue;

        // ---- the rarity roll -------------------------------------------------
        // A wild pet's rarity is rolled per individual and lives in the
        // server state of its map object: the sync data names the special
        // member of the group (SpecialIndex), its rarity (SpecialType), the
        // rarity's value (SpecialValue) and the star colour (ColorfulId).
        Object* serverData{};
        std::int32_t objectId = id;
        void* serverArgs[]{&objectId};
        ++c.serverAsked_;
        if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::ServerData)], map, serverArgs, serverData) && serverData) {
            ++c.serverHit_;
            const auto& api = runtime.Functions();
            Object* sync{};
            api.il2cpp_field_get_value(serverData, c.syncField_, &sync);
            if (sync) {
                Root syncRoot(runtime, sync);
                auto* syncClass = api.il2cpp_object_get_class(sync);
                const auto* specialTypeMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialType", {});
                std::int32_t specialType{};
                if (specialTypeMethod && Value(runtime, specialTypeMethod, sync, nullptr, specialType) && specialType != 0) {
                    ++c.serverRare_;
                    std::int32_t specialIndex{}, specialValue{}, colorfulId{};
                    const auto* indexMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialIndex", {});
                    const auto* valueMethod = runtime.FindMethodBySignature(syncClass, "get_SpecialValue", {});
                    const auto* colorfulMethod = runtime.FindMethodBySignature(syncClass, "get_ColorfulId", {});
                    if (indexMethod) Value(runtime, indexMethod, sync, nullptr, specialIndex);
                    if (valueMethod) Value(runtime, valueMethod, sync, nullptr, specialValue);
                    if (colorfulMethod) Value(runtime, colorfulMethod, sync, nullptr, colorfulId);

                    // The rare one is the member at SpecialIndex of the group.
                    std::int32_t rareId = 0;
                    const auto* allMethod = runtime.FindMethodBySignature(syncClass, "get_AllEnemies", {});
                    Object* list{};
                    if (allMethod && Invoke(runtime, allMethod, sync, nullptr, list) && list) {
                        Root listRoot(runtime, list);
                        std::int32_t count{};
                        Value(runtime, Member(runtime, listRoot.get(), "get_Count", {}, "System.Int32"), listRoot.get(), nullptr, count);
                        const auto* item = Member(runtime, listRoot.get(), "get_Item", {"System.Int32"}, "System.Int32");
                        if (item && specialIndex >= 0 && specialIndex < count) {
                            std::int32_t member{};
                            void* indexArgs[]{&specialIndex};
                            if (Value(runtime, item, listRoot.get(), indexArgs, member)) rareId = member;
                        }
                    }
                    if (rareId <= 0) rareId = id;
                    Vector3 position{};
                    bool found{};
                    void* positionArgs[]{&rareId, &position};
                    if (Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager, positionArgs, found) && found &&
                        std::isfinite(position.x) && std::isfinite(position.y) && std::isfinite(position.z)) {
                        Target target;
                        target.mapId = rareId;
                        target.groupId = id;
                        target.specialType = specialType;
    target.worldId = c.worldId_;
                        target.specialType = specialType;
                        target.specialValue = specialValue;
                        target.colorfulId = colorfulId;
                        target.rarity = RarityLabel(c.text, specialType);
                        target.category = target.rarity;
                        target.kind = c.kindIndex_ < c.kindNames_.size() ? c.kindNames_[c.kindIndex_] : std::string("enemy");
                        target.position[0] = position.x;
                        target.position[1] = position.y;
                        target.position[2] = position.z;
                        c.nodeTargets_.push_back(std::move(target));
                    }
                }
            }
        }

        // The collectible catalogue is optional and the rarity scan does not
        // need it; without it there is nothing else to look up here.
        if (!c.catalog.Ready()) continue;

        // The map row of this object carries the spawner that produced it.
        Object* row{};
        void* rowArgs[]{&id, &worldId};
        if (!Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::MapRow)], nullptr, rowArgs, row) || !row) {
            c.detail_ = "TDWorldmapTable.GetData failed";
            return Walk::Fatal;
        }
        Root rowRoot(runtime, row);
        std::int32_t spawner{};
        if (!StructValue(runtime, c.methods_[static_cast<std::size_t>(Call::MapSpawner)], rowRoot.get(), spawner)) {
            c.detail_ = "TDWorldmap.get_spawnerId failed";
            return Walk::Fatal;
        }
        const auto* candidates = c.catalog.Candidates(spawner);
        if (!candidates || candidates->empty()) continue;

        // A spawner may carry several catalogue rows. The rarity is the reason
        // the target is kept, so a row matches when the localized CATEGORY name
        // contains a keyword; a row whose ITEM name contains a keyword is the
        // fallback for the case where the rarity is per item, not per category.
        const EntryRow* chosen{};
        bool byCategory = true;
        const EntryRow* byItem{};
        for (const auto& entry : *candidates) {
            const auto* type = TypeOf(c.catalog, entry.typeId);
            if (type && Contains(type->name, c.keywords_)) { chosen = &entry; byCategory = true; break; }
            if (!byItem && Contains(entry.name, c.keywords_)) byItem = &entry;
        }
        if (!chosen) { chosen = byItem; byCategory = false; }
        if (!chosen) continue;

        Target target;
        target.mapId = id;
        target.typeId = chosen->typeId;
        target.matchedByType = byCategory;
        const auto* type = TypeOf(c.catalog, chosen->typeId);
        target.category = type ? type->name : std::string("type ") + std::to_string(chosen->typeId);
        target.name = chosen->name;
        target.kind = "catalog";

        // Server completion state: an object the server already calls complete is
        // either collected or an empty registration, so it is not worth listing.
        Object* state{};
        std::int32_t completionId = id;
        void* completionArgs[]{&completionId};
        Completion completion = Completion::Unknown;
        if (Invoke(runtime, c.methods_[static_cast<std::size_t>(Call::Completion)], server, completionArgs, state) && state) {
            const auto* storage = runtime.Functions().il2cpp_object_unbox(state);
            if (storage) {
                std::int32_t raw{};
                std::memcpy(&raw, storage, sizeof(raw));
                if (raw == c.completeState_) completion = Completion::Complete;
                else if (raw == c.incompleteState_) completion = Completion::Incomplete;
            }
        }
        if (completion == Completion::Complete) continue;
        target.completion = c.text.Text("state.unknown", "Unknown");

        Vector3 position{};
        bool found{};
        void* positionArgs[]{&id, &position};
        if (!Value(runtime, c.methods_[static_cast<std::size_t>(Call::Position)], manager, positionArgs, found) || !found) continue;
        if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) continue;
        target.position[0] = position.x;
        target.position[1] = position.y;
        target.position[2] = position.z;
        c.nodeTargets_.push_back(std::move(target));
    }
    return Walk::Progress;
}
// ---------------------------------------------------------------------------
// Model publishing
// ---------------------------------------------------------------------------

void LoadKnown(Context& c);
void SaveKnown(Context& c);
void LoadMapData(Context& c);

void Publish(Context& c) {
    Model model;
    model.phase = c.phase_;
    // The settings the list is built from: the window writes the settings on
    // its own thread, so the copy taken there is what the list is built from.
    const auto settingsCopy = c.options.load();
    const Settings& settings = settingsCopy ? *settingsCopy : c.settings;
    model.failure = c.detail_;
    {
        // The day of the record is written by the loading and by the game
        // domain, so it is read under the lock that guards it.
        std::scoped_lock lock(c.cacheDayMutex_);
        model.cacheDay = c.cacheDay_;
    }
    {
        std::scoped_lock lock(c.catchLock_);
        model.catchStage = c.catchStage_;
        model.catchName = c.catchName_;
        model.catchError = c.catchError_;
    }
    // The table is rebuilt from what the server has told us so far, so the
    // list of the whole map grows as the map is walked.
    c.targets_.clear();
    // The list is built from many places, and the same pet is often in more
    // than one of them: the game says of a pet that is alive, the table of
    // the groups says which member of a group is the rare one, and the map
    // says where the group stands. They are one pet, so they are one row.
    //
    // The key of a row is the enemy of it, for the enemy names the creature
    // itself, and the object names the group it is in. The two kinds of key
    // are kept apart, for their numbers can be the same.
    // The key of a row has three parts: the map, the object, and which
    // member of the group the row is. A group holds several members, and
    // each of them is a row of its own.
    using RowKey = std::tuple<std::int32_t, std::int32_t, std::int32_t>;
    std::map<RowKey, std::size_t> rowsByKey;
    // The rare pets that are near another one of the same kind.
    struct RareNear {
        // The pet of the kind. Two rows of the same pet are one pet.
        std::int32_t petId{};
        // Whether the row is of a pet that is alive. Two pets that are alive
        // are two pets.
        bool alive{};
        double x{};
        double y{};
        double z{};
        std::size_t row{};
    };
    std::vector<RareNear> rareNears;
    // The rows of the members of the groups, keyed by the member itself: the
    // kind of the pet and the place it stands at.
    //
    // The maps share one set of coordinates, and a group of one map and a
    // group of the other can hold the same pet at the same place. The two
    // are one pet, so they are one row.
    using MemberKey = std::tuple<std::int32_t, std::int64_t, std::int64_t, std::int64_t>;
    std::map<MemberKey, std::size_t> membersByKey;
    // The reach of the nearness. The record of the map says where a pet
    // stood when the walk came to it, and the pet walks about after that:
    // the two places can be some metres apart.
    constexpr double kRareReach = 30.0;
    // How near a creature has to be to the recorded place of a pet to be the
    // same pet. The recorded place is where the pet was when the map was
    // walked over, and a pet wanders a little.
    constexpr double kMemberReach = 25.0;
    const auto addRow = [&](const Target& target) {
        // The one place the game fills with a placeholder. It is left out
        // wherever the row comes from, for the list holds rows that were
        // remembered from the last time as well.
        if ((target.specialType == 4 || target.specialType == 5) &&
            IsBlockedPlace(target.position[0], target.position[1], target.position[2])) return;
        // A row that comes from the table of the groups does not know whether
        // the pet of it was caught. The server does, and the state of every
        // object it told about is at hand.
        Target row = target;
        if (row.objectId && row.completion.empty()) {
            const auto known = c.objectCompletion_.find(std::make_pair(row.worldId, row.objectId));
            if (known != c.objectCompletion_.end()) row.completion = known->second;
        }
        // An ordinary pet is only caught for the ten minutes that follow the
        // catch itself; a state left in the record of an older session is not
        // a catch of this one.
        if (row.specialType == 0) row.completion = c.text.Text("state.unknown", "Unknown");
        if (row.completion == c.text.Text("state.caught", "Caught") && !settings.showTaken) return;
        // The key of a row: the object of it. For a pet that is alive the
        // object is the creature itself, and for a place of the map it is the
        // group. The two kinds of id are kept apart, for their numbers can be
        // the same.
        RowKey key{0, 0, 0};
        if (row.kind == "entity" && row.objectId) key = {row.worldId, -row.objectId, 0};
        else if (row.objectId) key = {row.worldId, row.objectId, 0};
        // The row that says more of the two is the one that is kept: the one
        // with the name of the pet, the one of a pet that is alive, and the
        // one whose state is not unknown.
        const auto betterOf = [&](const Target& existing, const Target& other) {
            return (existing.petName.empty() && !other.petName.empty()) ||
                (existing.kind != "entity" && other.kind == "entity") ||
                (existing.completion == c.text.Text("state.unknown", "Unknown") &&
                    other.completion != c.text.Text("state.unknown", "Unknown"));
        };
        const auto remember = [&](std::size_t index) {
            const auto& entry = c.targets_[index];
            if (entry.specialType <= 0 || !entry.petId) return;
            rareNears.push_back({entry.petId, entry.kind == "entity", entry.position[0], entry.position[1],
                entry.position[2], index});
        };
        // The key comes first: two rows of the same object are one row, and
        // no nearness is needed for that.
        const auto found = rowsByKey.find(key);
        if (found != rowsByKey.end()) {
            auto& existing = c.targets_[found->second];
            if (betterOf(existing, row)) existing = row;
            remember(found->second);
            return;
        }
        // A rare pet that stands near another one of the same pet is one pet:
        // the table of the groups says where the rare member of a group
        // stands, and the game says where it stands now, and the two are a
        // little apart. Only the rare ones are looked at, for they are few:
        // the ordinary ones of a kind stand next to each other and are
        // different pets.
        if (row.specialType > 0 && row.petId) {
            // The nearest one of them. Two pets that are alive are two pets,
            // so they are never merged with each other.
            std::size_t best = rareNears.size();
            double bestDistance = kRareReach * kRareReach;
            for (std::size_t index = 0; index < rareNears.size(); ++index) {
                const auto& other = rareNears[index];
                if (other.petId != row.petId) continue;
                if (other.alive && row.kind == "entity") continue;
                const auto dx = other.x - row.position[0];
                const auto dy = other.y - row.position[1];
                const auto dz = other.z - row.position[2];
                const auto distance = dx * dx + dy * dy + dz * dz;
                if (distance > bestDistance) continue;
                bestDistance = distance;
                best = index;
            }
            if (best < rareNears.size()) {
                auto& other = rareNears[best];
                auto& existing = c.targets_[other.row];
                if (betterOf(existing, row)) {
                    existing = row;
                    other.x = row.position[0];
                    other.y = row.position[1];
                    other.z = row.position[2];
                    other.alive = row.kind == "entity";
                }
                return;
            }
        }
        // A row that is new.
        rowsByKey.emplace(key, c.targets_.size());
        c.targets_.push_back(row);
        remember(c.targets_.size() - 1);
    };
    for (const auto& entry : c.known_) {
        const auto& target = entry.second;
        // The pets that are taken are hidden unless the player asks for them.
        // Only a rare pet can be taken: an ordinary pet in a settled group is
        // wild, whatever the server's flag says.
        const auto taken = target.completion == c.text.Text("state.caught", "Caught");
        if (taken && !settings.showTaken) continue;
        // The game has several big maps, and they share one set of
        // coordinates: a pet of another map can be walked to, the game loads
        // the area that is there. A pet whose map is not known (an old
        // record) is left out, because its coordinates cannot be trusted.
        if (settings.currentMapOnly) {
            if (!target.worldId) continue;
            if (c.worldId_ && target.worldId != c.worldId_ &&
                !settings.showOtherMaps) continue;
        }
        // The rows of the tables are only what a group would hold.
        //
        // The game makes a group when the player comes near it, and the
        // walk of the map comes to every group of the map: the groups it
        // came to have rows of their own, with the members of them and the
        // places those members stand at. A group it did not come to is not
        // a group of pets at all — the map holds many things that stand on
        // it, and the table of the map gives them all a place and a name.
        //
        // The row of a group of the table is therefore left out in every
        // case: the members take its place, and a group without members
        // holds no pet.
        if (target.kind == "FixedEnemies" || target.kind == "RandomEnemies" ||
            target.kind == "ChestEnemies") continue;
        // A group the walk has come to and found no member in holds no pet.
        // A row of it sends the player to a place where nothing stands.
        if (target.kind != "entity" && target.objectId &&
            c.visitedGroups_.count(std::make_pair(target.worldId, target.objectId)) &&
            !c.groupMembers_.count(std::make_pair(target.worldId, target.objectId))) continue;
        addRow(target);
    }
    // The map the player is in, and every map the list holds pets of.
    model.worldId = c.worldId_;
    model.worldName = c.worldName_;
    {
        std::set<std::int32_t> worlds;
        for (const auto& entry : c.known_) {
            if (entry.second.worldId) worlds.insert(entry.second.worldId);
        }
        model.worldIds.assign(worlds.begin(), worlds.end());
    }
    // The map's own nodes are listed too: they carry the names the game put
    // on the map.
    for (const auto& target : c.nodeTargets_) addRow(target);
    // The pets that are alive right now. They come first, because they are
    // the ones the player can walk to at once.
    // The rows of the members of the groups the walk has reached.
    //
    // A group that has been reached says what its members are and where they
    // stand. That is the truth about the group, and the table of the map is
    // only what the group would hold. The row of the table is left out when
    // the group has been reached, for the members take its place.
    for (const auto& entry : c.groupMembers_) {
        const auto objectId = entry.first.second;
        // The map the group stands in. It is not the map the player is in:
        // the record holds the groups of every map, and a group of another
        // map is still a group of that map.
        const auto worldId = entry.first.first;
        if (!objectId) continue;
        // The player asks for the pets of the map they are in. A group of
        // another map is left out, for the list is of the map.
        if (settings.currentMapOnly && worldId && c.worldId_ && worldId != c.worldId_ &&
            !settings.showOtherMaps) continue;
        const auto rare = c.groupRares_.find(entry.first);
        const auto knownGroup = c.known_.find(entry.first);
        const auto* observation = knownGroup == c.known_.end() ? nullptr : &knownGroup->second;
        // Map assets can list just one of several identical members, or put
        // different species in another order. Prefer the actual enemy and slot.
        // Older fixed-group cache entries stored a slot in enemyId but have a
        // valid petId. Random pools cannot be identified from that legacy id.
        const bool identify = observation && observation->specialType > 0 &&
            rare != c.groupRares_.end() && rare->second.rarity > 0 &&
            (observation->kind == "RandomEnemies" ||
             (observation->kind == "FixedEnemies" && observation->petId > 0));
        const GroupMember* specialMember = nullptr;
        if (identify && observation->specialType == rare->second.rarity &&
            observation->groupId == rare->second.index) {
            const bool matchPet = observation->kind == "FixedEnemies" &&
                !c.enemyBasePet_.count(observation->enemyId);
            std::size_t matches = 0;
            for (const auto& candidate : entry.second) {
                if (matchPet) {
                    const auto base = c.enemyBasePet_.find(candidate.configId);
                    if (base == c.enemyBasePet_.end() || base->second != observation->petId) continue;
                } else if (!observation->enemyId || candidate.configId != observation->enemyId) continue;
                specialMember = &candidate;
                if (candidate.memberIndex == rare->second.index) { matches = 1; break; }
                ++matches;
            }
            if (matches != 1) specialMember = nullptr;
        }
        // A roll can name a species or a slot absent from the packaged group.
        // Keep its observed position unless a live member already reports this rarity.
        if (identify && !specialMember && std::none_of(entry.second.begin(), entry.second.end(),
                [&](const GroupMember& member) { return member.rarity == observation->specialType; })) {
            Target row = *observation;
            row.memberIndex = rare->second.index;
            const auto state = c.objectCompletion_.find(entry.first);
            if (state != c.objectCompletion_.end() && state->second == c.text.Text("state.caught", "Caught"))
                row.completion = state->second;
            addRow(row);
        }
        std::size_t index = 0;
        for (const auto& member : entry.second) {
            Target row;
            row.mapId = static_cast<std::int32_t>(c.targets_.size() + 1);
            row.objectId = objectId;
            row.worldId = worldId;
            row.enemyId = member.configId;
            row.groupId = member.configId;
            row.specialType = member.rarity;
            row.boss = member.boss;
            row.colorfulId = member.colorfulId;
            row.memberIndex = member.memberIndex >= 0 ? member.memberIndex : static_cast<std::int32_t>(index);
            if (rare != c.groupRares_.end() &&
                (identify ? specialMember == &member : rare->second.index == row.memberIndex)) {
                row.specialType = rare->second.rarity;
                row.memberIndex = rare->second.index;
                if (observation && observation->specialType > 0) {
                    row.specialValue = observation->specialValue;
                    if (observation->colorfulId) row.colorfulId = observation->colorfulId;
                }
            }
            row.position[0] = member.position[0];
            row.position[1] = member.position[1];
            row.position[2] = member.position[2];
            // The one place the game fills with a placeholder. It is left out
            // here as well, for a member of a group that was read on an earlier
            // walk comes from the record of the map, and the record keeps what
            // the walk saw there. The rarity of the row is the one that counts
            // here: a member that has no rarity of its own takes it from the
            // group of it.
            if ((row.specialType == 4 || row.specialType == 5) &&
                IsBlockedPlace(row.position[0], row.position[1], row.position[2])) continue;
            row.kind = "member";
            row.rarity = RarityLabel(c.text, row.specialType);
            row.category = row.rarity;
            // The state of the group. The server says whether the rare pet of
            // it was caught, and a row that says so is the better one: a pet
            // that was caught is not alive any more.
            row.completion = c.text.Text("state.unknown", "Unknown");
            //
            // The state of the group is only the state of the rare member of
            // it. A group that is settled has a new pet in its place, and an
            // ordinary pet of it is simply wild: the flag of the group says
            // nothing about an ordinary pet of it.
            if (row.specialType > 0) {
                const auto known = c.objectCompletion_.find(std::make_pair(row.worldId, objectId));
                if (known != c.objectCompletion_.end()) row.completion = known->second;
            }
            // The pet of this member was caught.
            //
            // The group stands near the player and the game does not have it
            // among the groups it has created: the pet of it is gone, and the
            // only thing that takes a pet away is the player.
            //
            // The group of an ordinary pet is gone when the encounter is
            // over, and that is not a catch, for an ordinary pet in a settled
            // group is simply wild. Only a rare pet can be gone because of
            // it, so only a rare row is marked.
            //
            // The live list of the map is read whole, so a rare group that is
            // not in it does not stand in the world at all. The place is
            // remembered then, for the only thing that takes a pet away is
            // the player: the row would otherwise come back as soon as the
            // player walks off, which is the state the list is shown in.
            //
            // A pet that spawns at night and not by day is not a pet that was
            // taken, and the game does not say which of the two it is. The row
            // is marked while the player stands there and is not remembered:
            // a place of the map is not lost because of the hour.
            if (row.specialType > 0 && c.liveScanned_ && c.playerKnown_ &&
                c.worldId_ == row.worldId && !c.liveGroupIds_.count(objectId)) {
                const auto dx = c.playerPosition_[0] - row.position[0];
                const auto dy = c.playerPosition_[1] - row.position[1];
                const auto dz = c.playerPosition_[2] - row.position[2];
                if (dx * dx + dy * dy + dz * dz <= 60.0 * 60.0) {
                    row.completion = c.text.Text("state.caught", "Caught");
                }
            }
            // The group was read again and the rare member of it is not
            // among the members any more: the group has a new one in its
            // place.
            if (member.caught) row.completion = c.text.Text("state.caught", "Caught");
            // The group said which of its members is the rare one, and that
            // member is not there any more: the rare pet of the group was
            // caught. The group itself is still there, for it fills the
            // place with a new one.
            // The name of the pet.
            {
                const auto base = c.enemyBasePet_.find(member.configId);
                if (base != c.enemyBasePet_.end()) row.petId = base->second;
                row.name = row.petName = PetNameOf(c, row.petId, member.configId);
            }
            if (row.petId) {
                const std::string place = std::to_string(row.worldId) + ":" +
                    std::to_string(objectId) + ":" + std::to_string(row.petId) + ":" +
                    std::to_string(row.memberIndex);
                const auto until = c.emptyUntil_.find(place);
                if (row.specialType == 0) {
                    // Only the catch itself hides an ordinary pet, and only for
                    // the ten minutes of the timer.
                    row.completion = (until != c.emptyUntil_.end() &&
                        GetTickCount64() < until->second)
                        ? c.text.Text("state.caught", "Caught")
                        : c.text.Text("state.unknown", "Unknown");
                } else if (until != c.emptyUntil_.end() && GetTickCount64() < until->second) {
                    row.completion = c.text.Text("state.caught", "Caught");
                }
                // A boss is hidden for one minute only: a state left in the
                // record is not a catch of this visit.
                if (row.boss) {
                    row.completion = (until != c.emptyUntil_.end() &&
                        GetTickCount64() < until->second)
                        ? c.text.Text("state.caught", "Caught")
                        : c.text.Text("state.unknown", "Unknown");
                }
            }
            // A group that holds one pet is that pet, and the record of the
            // object is the record of it: a place whose pet was taken holds
            // nothing, and the row of it sends the player to an empty place.
            //
            // A group that holds several pets is not read this way: its record
            // says nothing about one member of it.
            if (row.petId && entry.second.size() == 1) {
                const auto known = c.known_.find(std::make_pair(row.worldId, objectId));
                if (known != c.known_.end() && known->second.petId == row.petId &&
                    known->second.completion == c.text.Text("state.caught", "Caught")) {
                    row.completion = known->second.completion;
                }
            }
            ++index;
            // The key of a member row is the member itself: the kind of the
            // pet and the place it stands at. The number of the map is not in
            // it, for the maps share one set of coordinates and a group of
            // one map can hold the same pet at the same place as a group of
            // the other. The two are one pet, so they are one row.
            const MemberKey memberKey{row.petId,
                static_cast<std::int64_t>(row.position[0] * 100.0),
                static_cast<std::int64_t>(row.position[1] * 100.0),
                static_cast<std::int64_t>(row.position[2] * 100.0)};
            // The rare pet of this row is not there any more: it was caught
            // or killed.
            //
            // Only a rare pet is read this way. An ordinary pet of a group is
            // simply wild, and a place that holds none at the moment holds one
            // again later: the game creates the monsters of a group when the
            // player comes near and takes them away when the player leaves, so
            // a row of an ordinary pet that says "gone" would come back the
            // moment the player walks off. A row that changes with the place
            // the player stands in is worse than a row that is always there.
            //
            // A scan sees the creatures of the area the player stands in, and
            // only that area: the game keeps the monsters of a small circle
            // around the player and no others, so a place outside that circle
            // says nothing at all.
            if (row.specialType > 0 && c.aliveRead_ && c.aoiRange_ > 0 && c.playerKnown_ &&
                c.worldId_ && c.worldId_ == row.worldId) {
                // The place has to be inside the circle the game keeps, and
                // away from the edge of it, for a creature that walks out of
                // the circle is not gone.
                const auto px = c.playerPosition_[0] - row.position[0];
                const auto py = c.playerPosition_[1] - row.position[1];
                const auto pz = c.playerPosition_[2] - row.position[2];
                const auto reach = static_cast<double>(c.aoiRange_) * 0.8;
                if (px * px + py * py + pz * pz <= reach * reach) {
                    bool there = false;
                    for (const auto& creature : c.alive_) {
                        if (creature.petId != row.petId) continue;
                        const auto dx = creature.position[0] - row.position[0];
                        const auto dy = creature.position[1] - row.position[1];
                        const auto dz = creature.position[2] - row.position[2];
                        if (dx * dx + dy * dy + dz * dz <= kMemberReach * kMemberReach) {
                            there = true;
                            break;
                        }
                    }
                    if (!there) row.completion = c.text.Text("state.caught", "Caught");
                }
            }
            // A pet that was taken is hidden unless the player asks for it.
            if (row.completion == c.text.Text("state.caught", "Caught") && !settings.showTaken) {
                continue;
            }
            const auto memberFound = membersByKey.find(memberKey);
            if (memberFound != membersByKey.end()) {
                auto& existing = c.targets_[memberFound->second];
                if (!existing.specialType && row.specialType > 0) {
                    existing = row;
                    if (row.petId) {
                        rareNears.push_back({row.petId, false, row.position[0], row.position[1],
                            row.position[2], memberFound->second});
                    }
                } else if (existing.petName.empty() && !row.petName.empty()) existing = row;
                continue;
            }
            const RowKey key{row.worldId, static_cast<std::int32_t>(objectId),
                static_cast<std::int32_t>(index)};
            const auto found = rowsByKey.find(key);
            if (found != rowsByKey.end()) {
                auto& existing = c.targets_[found->second];
                if (existing.petName.empty() && !row.petName.empty()) existing = row;
                continue;
            }
            rowsByKey.emplace(key, c.targets_.size());
            membersByKey.emplace(memberKey, c.targets_.size());
            c.targets_.push_back(row);
            // The row is remembered as a rare one that stands somewhere, for
            // the pet of it may be found alive later on: the two are one
            // pet, and the row of the pet that is alive is the better one.
            if (row.specialType > 0 && row.petId) {
                rareNears.push_back({row.petId, false, row.position[0], row.position[1],
                    row.position[2], c.targets_.size() - 1});
            }
        }
    }
    for (const auto& target : c.liveTargets_) {
        // A group that the walk has reached has rows of its own.
        if (target.objectId &&
            c.groupMembers_.count(std::make_pair(target.worldId, target.objectId))) continue;
        addRow(target);
    }
    // The rare pets that were found while they were alive. They are kept,
    // for the walk goes on and the ones that were found are still worth
    // having.
    for (const auto& entry : c.liveFound_) addRow(entry.second);
    // The pets the game itself has in the world. The game says of each of
    // them what it is, so these rows carry the rarity of the one creature
    // and not the rarity of the group it belongs to.
    for (const auto& target : c.aliveTargets_) addRow(target);
    // The rare pets of the enemy groups of the map. They are known the whole
    // time, and the game takes the enemies away when the player walks off.
    for (const auto& target : c.groupTargets_) {
        // A group that the walk has reached has rows of its own: the
        // members of it, with the places they stand at.
        if (target.objectId &&
            c.groupMembers_.count(std::make_pair(target.worldId, target.objectId))) continue;
        addRow(target);
    }
    // The rows are numbered again, for a row that was merged into another
    // one leaves a hole in the numbers, and the player travels to a row by
    // its number.
    for (std::size_t index = 0; index < c.targets_.size(); ++index)
        c.targets_[index].mapId = static_cast<std::int32_t>(index + 1);
    // The name search narrows the list. It runs over the pets' own names, so
    // a part of a name is enough.
    const auto& filter = settings.nameFilter;
    if (!filter.empty()) {
        std::vector<Target> kept;
        kept.reserve(c.targets_.size());
        for (const auto& target : c.targets_)
            if (NameMatches(filter, target.petName) || NameMatches(filter, target.name)) kept.push_back(target);
        c.targets_ = std::move(kept);
    }
    // Every value the columns hold, before any of them is cut down. The
    // filter of a column has to say what the column can be cut down to, and a
    // value that is filtered out must stay in that list.
    std::vector<std::string> allStates;
    std::vector<std::string> allSources;
    {
        std::set<std::string> states, sources;
        for (const auto& target : c.targets_) {
            states.insert(target.completion);
            sources.insert(target.kind);
        }
        allStates.assign(states.begin(), states.end());
        allSources.assign(sources.begin(), sources.end());
    }

    // The number of the codex of the game, for it is the number the player
    // knows the pets by.
    for (auto& target : c.targets_) {
        if (!target.petId) continue;
        const auto found = c.petIconography_.find(target.petId);
        if (found != c.petIconography_.end()) target.iconography = found->second;
    }
    // The place of a row of the map is the place of the group, and the pets
    // of a group stand around it. When the player stands near the group, the
    // place of the pet is known, and the row is corrected with it.
    //
    // Only the groups that are near the player are corrected: a group of the
    // same kind further away is a different one.
    for (auto& target : c.targets_) {
        if (target.kind != "FixedEnemies" && target.kind != "RandomEnemies" &&
            target.kind != "group" && target.kind != "member") continue;
        if (!target.petId) continue;
        const auto found = c.nearestByPet_.find(target.petId);
        if (found == c.nearestByPet_.end()) continue;
        const auto& creature = found->second;
        const auto dx = creature.position[0] - target.position[0];
        const auto dy = creature.position[1] - target.position[1];
        const auto dz = creature.position[2] - target.position[2];
        // For a member of a group the place of the group is known from the
        // record of the map, and a pet of the same kind that stands further
        // away is a pet of another group: only a pet that stands by the place
        // of the group corrects the row.
        const double limit = target.kind == "member" ? 10.0 : 100.0;
        if (dx * dx + dy * dy + dz * dz > limit * limit) continue;
        target.position[0] = creature.position[0];
        target.position[1] = creature.position[1];
        target.position[2] = creature.position[2];
    }
    // The place of a row the player stands on, with no pet of it in the world
    // around: the row is hidden for ten minutes, for the game fills the place
    // again that long after its pet was taken.
    //
    // The row is read here, after the place of it was corrected with the pet
    // that is alive: the place the player is sent to is the place of the
    // correction, and the row is only read when the player stands on it.
    if (c.aliveRead_ && c.aliveTotal_ > 0 && !c.loading_ && c.playerKnown_ && c.worldId_) {
        // Whether the group of a row stands in the world at all: at least one
        // member of it is a living creature by the place of the group. A group
        // with no member is a group the game has not made, and the rows of it
        // say nothing about the pets of it.
        std::map<std::pair<std::int32_t, std::int32_t>, bool> groupHere;
        for (auto& target : c.targets_) {
            if (target.kind != "member" || !target.petId) continue;
            if (target.worldId != c.worldId_) continue;
            const auto groupKey = std::make_pair(target.worldId, target.objectId);
            auto here = groupHere.find(groupKey);
            if (here == groupHere.end()) {
                bool any = false;
                const auto members = c.groupMembers_.find(groupKey);
                if (members != c.groupMembers_.end()) {
                    for (const auto& member : members->second) {
                        for (const auto& creature : c.alive_) {
                            if (creature.enemyId != member.configId) continue;
                            const auto dx = creature.position[0] - target.position[0];
                            const auto dy = creature.position[1] - target.position[1];
                            const auto dz = creature.position[2] - target.position[2];
                            if (dx * dx + dy * dy + dz * dz <= 35.0 * 35.0) { any = true; break; }
                        }
                        if (any) break;
                    }
                }
                here = groupHere.emplace(groupKey, any).first;
            }
            if (!here->second) continue;
            // The player has to stand near enough for the game to keep the
            // monsters of the place: the check is only true when the place is
            // inside the circle the game loads.
            const auto px = c.playerPosition_[0] - target.position[0];
            const auto py = c.playerPosition_[1] - target.position[1];
            const auto pz = c.playerPosition_[2] - target.position[2];
            const auto reach = static_cast<double>(c.aoiRange_) > 0.0
                ? static_cast<double>(c.aoiRange_) * 0.8 : 60.0;
            if (px * px + py * py + pz * pz > reach * reach) continue;
            // The creature of the row is the one of the same kind, and of the
            // same rarity when the row names one: the id of the kind is what
            // the game gives the creature, and a pet of another kind that
            // stands by the place is not the pet of this row.
            bool there = false;
            for (const auto& creature : c.alive_) {
                if (target.enemyId && creature.enemyId != target.enemyId) continue;
                if (!target.enemyId && creature.petId != target.petId) continue;
                if (target.specialType > 0 && creature.specialType != target.specialType) continue;
                const auto dx = creature.position[0] - target.position[0];
                const auto dy = creature.position[1] - target.position[1];
                const auto dz = creature.position[2] - target.position[2];
                if (dx * dx + dy * dy + dz * dz <= 35.0 * 35.0) { there = true; break; }
            }
            const std::string place = std::to_string(target.worldId) + ":" +
                std::to_string(target.objectId) + ":" + std::to_string(target.petId) + ":" +
                std::to_string(target.memberIndex);
            if (there) {
                if (c.emptyUntil_.erase(place)) c.publishRequested.store(true);
            }
            // A place that holds no pet is not a catch: the game may not have
            // loaded its group yet. Only the catch itself starts the ten
            // minutes, at the moment the server says the catch is done.
        }
    }
    // How many times the player has caught every kind of pet.
    //
    // The times the game keeps are the count: the list of the pets the
    // player owns holds one entry for every one of them, and a pet that was
    // caught twice stands in it twice, so that list is a history and not a
    // count.
    for (auto& target : c.targets_) {
        if (!target.petId) continue;
        // The codex of the game says how many times the pet was caught: the
        // level it has reached there is the count of the catches.
        const auto limit = c.petReportTimes_.find(target.petId);
        if (limit != c.petReportTimes_.end()) target.caughtLimit = limit->second;
        const auto catalog = c.catalogInfo_.find(target.petId);
        if (catalog != c.catalogInfo_.end()) {
            // The codex answers a number below zero for a kind it has no
            // record of: such a pet was never caught, so the count is zero and
            // not the number the codex gave.
            target.caught = std::max<std::int32_t>(0, catalog->second.first);
            continue;
        }
        // The game does not say: the list of the pets the player owns is the
        // best that can be said.
        const auto found = c.caughtRarityFlags_.find(target.petId);
        target.caught = found == c.caughtRarityFlags_.end()
            ? 0 : static_cast<std::int32_t>(found->second.list.size());
    }
    // The rarity categories with their counts. They are counted before the
    // columns are cut down, for the categories are the way to widen the list
    // again: a filter that hides every row must not take the categories with
    // it.
    std::map<std::int32_t, std::uint32_t> counts;
    for (const auto& target : c.targets_) ++counts[target.specialType];
    // The columns the player has asked to cut the list by.
    //
    // A column whose list of values is empty shows every value of it, which is
    // the same convention the categories use.
    {
        std::vector<Target> kept;
        kept.reserve(c.targets_.size());
        const auto allowed = [](const auto& list, const auto& value) {
            return std::find(list.begin(), list.end(), value) != list.end();
        };
        for (const auto& target : c.targets_) {
            if (!settings.states.empty() && !allowed(settings.states, target.completion)) continue;
            if (!settings.sources.empty() && !allowed(settings.sources, target.kind)) continue;
            if (!settings.maps.empty() && !allowed(settings.maps, target.worldId)) continue;
            if (!settings.progress.empty()) {
                // Nothing caught, something caught, or done.
                std::int32_t step{};
                if (target.petId && target.caught > 0) {
                    step = target.caught >= target.caughtLimit ? 2 : 1;
                }
                if (!allowed(settings.progress, step)) continue;
            }
            kept.push_back(target);
        }
        c.targets_ = std::move(kept);
    }
    // The rarest first: the rare pets are what the scan is for.
    //
    // The pets the player does not have yet come before the ones it has, and
    // they are told by their number, so the ones that are missing can be
    // looked for one after the other.
    std::stable_sort(c.targets_.begin(), c.targets_.end(),
        [&](const Target& left, const Target& right) {
            // The rare pets are always at the top: they are what the scan is
            // for. The ones the player does not have yet come next, and they
            // are told by their number.
            if (left.specialType != right.specialType) return left.specialType > right.specialType;
            // A pet that still gives the experience of the codex is worth
            // catching, and it comes before the ones that have given all of it.
            // The player reads the list to find the next one to catch, so the
            // ones that are not done yet are the ones to show first.
            //
            // The rule is the count of the catches and the limit of the kind:
            // the same rule the number in the column is drawn from, so the
            // rows that are not done are the ones the column calls not done.
            if (settings.preferUnowned) {
                const auto worth = [](const Target& target) {
                    if (!target.petId) return false;
                    // A row the game does not say the count of is not called
                    // done and is not called worth: it goes with the ones that
                    // are done, for the number in the column would be empty.
                    if (target.caught < 0) return false;
                    return target.caught < target.caughtLimit;
                };
                const auto leftWorth = worth(left);
                const auto rightWorth = worth(right);
                if (leftWorth != rightWorth) return leftWorth;
            }
            if (left.petId != right.petId) {
                // A row that has no number goes last.
                if (!left.petId) return false;
                if (!right.petId) return true;
                // The number of the codex of the game is the one the player
                // knows. A pet the codex does not number is sorted by the id
                // of it, for the order of the ids is the order of the codex
                // most of the time.
                const auto leftNumber = c.petIconography_.count(left.petId)
                    ? c.petIconography_[left.petId] : 0;
                const auto rightNumber = c.petIconography_.count(right.petId)
                    ? c.petIconography_[right.petId] : 0;
                if (leftNumber && rightNumber && leftNumber != rightNumber)
                    return leftNumber < rightNumber;
                if (leftNumber && !rightNumber) return true;
                if (!leftNumber && rightNumber) return false;
                return left.petId < right.petId;
            }
            return left.objectId < right.objectId;
        });
    // The name of a pet carries the number of the codex of the game in front
    // of it, for that is the number the player knows it by. The name is made
    // from the pet's own name, so a name an older record of the map still
    // carries the ids of the object behind is shown without them. A pet
    // whose name is not known is named by its number alone.
    for (auto& target : c.targets_) {
        if (target.petName.empty()) continue;
        target.name = target.iconography ? "#" + std::to_string(target.iconography) + "  " + target.petName
                                         : target.petName;
    }
    std::uint32_t index = 0;
    for (auto& target : c.targets_) target.mapId = static_cast<std::int32_t>(++index);
    model.targets = c.targets_;
    // The place of every pet is made here, for the window shows it and the
    // window must not make a word of its own every frame.
    for (auto& row : model.targets) {
        char buffer[128]{};
        std::snprintf(buffer, sizeof(buffer), "%.1f, %.1f, %.1f",
                       row.position[0], row.position[1], row.position[2]);
        row.positionText = buffer;
    }
    model.states = std::move(allStates);
    model.sources = std::move(allSources);
    model.entities = static_cast<std::uint32_t>(model.targets.size());
    for (const auto& target : model.targets) if (target.specialType) ++model.matched;
    model.entities = c.entities_;
    model.matched = static_cast<std::uint32_t>(c.targets_.size());
    model.types = static_cast<std::uint32_t>(c.catalog.TypeCount());
    model.entries = static_cast<std::uint32_t>(c.catalog.EntryCount());
    model.typeRows = c.catalog.TypeRows();
    model.collectionRows = c.catalog.CollectionRows();
    model.missingNames = c.catalog.MissingNames();
    // The rare pets of the map, counted from the rows of the list itself.
    //
    // The count is taken from the rows and not from the record of the map, for
    // a row can be left out of the list: the table rows are left out, a group
    // without a member is left out, a pet that is taken is left out unless the
    // player asks for it, and the place the game fills with a placeholder is
    // left out. A number that does not match the list tells the player
    // nothing.
    std::uint32_t rareTotal = 0, rareTaken = 0;
    for (const auto& target : c.targets_) {
        if (target.specialType <= 0) continue;
        ++rareTotal;
        if (target.completion == c.text.Text("state.caught", "Caught")) ++rareTaken;
    }
    model.rareTotal = rareTotal;
    model.rareTaken = rareTaken;
    for (std::int32_t rarity = 0; rarity < kRarityCount; ++rarity) {
        const auto found = counts.find(rarity);
        if (found == counts.end()) continue;
        CategoryRow row;
        row.id = rarity;
        row.label = RarityLabel(c.text, rarity);
        row.count = found->second;
        row.text = row.label + " (" + std::to_string(row.count) + ")";
        model.categories.push_back(std::move(row));
    }
    // The pet names of the map, with their counts. They are listed so the
    // player can pick one by name without typing it: the overlay does not
    // always take Chinese input.
    {
        std::map<std::string, std::uint32_t> names;
        for (const auto& entry : c.known_) {
            const auto& name = entry.second.petName;
            if (name.empty()) continue;
            // A name that is really the ids of an object is not a name.
            if (name.rfind("obj=", 0) == 0 || name.rfind("objId=", 0) == 0) continue;
            ++names[name];
        }
        for (const auto& [name, count] : names) {
            NameRow row;
            row.label = name;
            row.count = count;
            row.text = name + " (" + std::to_string(count) + ")";
            model.names.push_back(std::move(row));
        }
        // The names that are on the map most often come first.
        std::stable_sort(model.names.begin(), model.names.end(),
            [](const NameRow& left, const NameRow& right) {
                if (left.count != right.count) return left.count > right.count;
                return left.label < right.label;
            });
    }
    model.remoteGroups = c.remoteGroups_;
    model.remoteRareGroups = c.remoteRareGroups_;
    model.storePets = c.storePets_;
    model.mapIdCount = c.mapIdCount_;
    model.mapObjects = c.wholeMapIdCount_;
    model.mapKnown = c.wholeMapWithServer_;
    // The rare groups of the whole map. The number belongs to the walk of the
    // map, for it is the walk that says of a group that it holds a rare one.
    model.mapRare = c.wholeMapRare_;
    model.trackedTotal = c.trackedTotal_;
    model.trackedKnown = c.trackedKnown_;
    model.trackedEmpty = c.trackedEmpty_;
    model.petTotal = c.petTotal_;
    model.sweepFound = static_cast<std::uint32_t>(c.sweepPets_.size());
    model.petKnown = c.petKnown_;
    model.areas = c.areas_.empty() ? c.cells_ : c.areas_;
    // The model is only replaced when it says something else. A rebuild that
    // ends in the same rows would make the window start again on the next
    // frame, and the page and the filters of the player would be lost under
    // it.
    {
        const auto previous = c.model.load();
        if (previous && *previous == model) return;
    }
    c.model.store(std::make_shared<Model>(std::move(model)));
}

void Fail(Context& c, const std::string& reason) {
    c.detail_ = reason;
    c.phase_ = Phase::Unavailable;
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: " + reason;
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
    }
    Publish(c);
}

// One frame of the scan, in a form the guard can call.
//
// The scan reads the game's memory. A read of a field that is not what it
// looks like can fault, and a fault inside the game takes the game down. The
// work is therefore done inside a guard: a fault is caught here, the scan
// stops, and the game keeps running.
struct StepFrame {
    Context* c;
    const Runtime* runtime;
};

void ScanStepBody(void* raw) {
    auto& frame = *static_cast<StepFrame*>(raw);
    auto& c = *frame.c;
    const Runtime& runtime = *frame.runtime;
    switch (c.phase_) {
        case Phase::Binding: {
            if (!ResolveMethods(runtime, c)) { Fail(c, c.detail_); return; }
            if (!ResolveKinds(runtime, c)) { Fail(c, c.detail_); return; }
            if (!ResolveCompletion(runtime, c)) { Fail(c, c.detail_); return; }
            if (!c.collectiblesOn_.load()) {
                // The pet rarity scan needs no catalogue, and the catalogue walk
                // over two game tables is the slow one.
                c.phase_ = Phase::Scanning;
                c.seen_.clear();
                c.kindIndex_ = 0;
                c.entityIndex_ = 0;
                c.entityLoaded_ = false;
                c.entities_ = 0;
                c.targets_.clear();
                c.stalls_ = 0;
                Publish(c);
                break;
            }
            c.catalog.Begin(runtime, c.keywords_);
            c.phase_ = Phase::Catalogue;
            Publish(c);
            break;
        }
        case Phase::Catalogue: {
            c.catalog.Step(runtime, c.methods_.data());
            if (!c.catalog.Pending()) {
                c.phase_ = Phase::Scanning;
                c.seen_.clear();
                c.kindIndex_ = 0;
                c.entityIndex_ = 0;
                c.entityLoaded_ = false;
                c.entities_ = 0;
                c.targets_.clear();
                c.stalls_ = 0;
                Publish(c);
            } else if (++c.tick_ % 15 == 0) {
                // The catalogue is a long walk over two game tables. Without a
                // published counter the window would sit on one line and look
                // frozen even while it is making progress.
                Publish(c);
            }
            break;
        }
        case Phase::Scanning: {
            // The whole-map list: every pet object of the scene, with the rarity
            // the server rolled for it.
            // The walk is long, so it reports itself now and then.
            if (c.core && c.core->log && c.wholeMapIndex_ > 0 &&
                c.wholeMapIndex_ % 1000 == 0 && c.wholeMapIndex_ != c.lastWholeMapLogIndex_) {
                c.lastWholeMapLogIndex_ = c.wholeMapIndex_;
                const std::string detail = "RarityScanFast: scanning, whole map step " +
                    std::to_string(c.wholeMapIndex_) + " of " + std::to_string(c.wholeMapIds_.size());
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
            const auto whole = ScanWholeMapPets(runtime, c);
            if (whole == Walk::Fatal) { Fail(c, c.detail_); return; }
            if (whole == Walk::Retry) {
                // The map is not ready.  The player may be travelling to
                // another part of it, and the scan waits for that.  It does
                // not wait forever, for a scan that never ends tells nothing.
                ++c.mapStalls_;
                if (c.mapStalls_ == 30) {
                    if (c.core && c.core->log) {
                        const std::string detail = "RarityScanFast: the map is not ready yet: " + c.detail_;
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                    }
                    Publish(c);
                }
                if (c.mapStalls_ > 600) { Fail(c, "the map never became ready: " + c.detail_); return; }
                break;
            }
            c.mapStalls_ = 0;
            // The server's cache of the objects it has told about. It is read
            // again after every walk, for the server sends the objects of a
            // new piece of the map when the player arrives there, and that is
            // where the new rolls are.
            if (c.remoteWanted_) {
                c.remoteWanted_ = false;
                const auto remote = ScanRemoteOnly(runtime, c);
                if (remote == Walk::Fatal) { Fail(c, c.detail_); return; }
            }
            // The game's own map UI list, when the client has it. It runs once:
            // a scan appends to the target list, so a second run would double
            // every row.
            if (!c.specialScanned_) {
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: reading the game's own pet list";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
                const auto specials = ScanSpecialPets(runtime, c);
                if (specials == Walk::Fatal) { Fail(c, c.detail_); return; }
                c.specialScanned_ = true;
            }
            // The rare pets of the enemy groups of the map, and the pets that
            // are alive right now.
            //
            // The game spawns its enemies around the player and takes them
            // away again when the player walks off, so the living pets only
            // reach as far as the player can see. The enemy groups of the map
            // are known the whole time, and the game keeps the rare
            // appearance of a group in its own tables, so the rare pets of the
            // whole map are told from those tables.
            if (!c.liveScanned_) {
                c.liveScanned_ = true;
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: reading the live pets and the enemy groups";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
                {
                    Object *world{}, *map{}, *local{}, *server{}, *manager{};
                    if (WorldState(runtime, c, world, map, local, server, manager)) {
                        c.groupTargets_.clear();
                        c.groupRareCount_ = 0;
                        ScanGroupRarePets(runtime, c, local);
                    }
                }
                c.liveTargets_.clear();
            const auto live = ScanLivePets(runtime, c);
                if (live == Walk::Fatal) { c.detail_ = "the live pets cannot be read"; }
            }
            // The creatures that are alive around the player. The game holds
            // the rarity of each of them on the creature itself.
            //
            // They come and go: the game spawns them around the player and
            // takes them away again. They are read on an interval and not on
            // every frame of the scan, for the game holds a few hundred of
            // them and every one of them costs a few reads. A frame that reads
            // them all is a slow frame, and the scan is a long row of frames.
            {
                const auto now = Clock::now();
                if (now - c.lastAliveRead_ >= std::chrono::milliseconds(250)) {
                    c.lastAliveRead_ = now;
                    ReadAliveCreatures(runtime, c);
                }
            }
            if (!c.wholeMapDone_) {
                if (++c.tick_ % 10 == 0) Publish(c);
                break;
            }
            // The area coverage, once the map walk is done.
            if (!c.areasDone_) {
                const auto areas = ScanAreas(runtime, c);
                if (areas == Walk::Fatal) { c.detail_ = "map areas unavailable"; }
                const auto cells = ScanCoverage(runtime, c);
                if (cells == Walk::Fatal) { Fail(c, c.detail_); return; }
                c.areasDone_ = true;
                Publish(c);
                break;
            }
            // The collectible catalogue walk is optional and independent.
            if (c.collectiblesOn_.load() && c.catalog.Ready()) {
                const auto walk = ScanStep(runtime, c);
                if (walk == Walk::Fatal) { Fail(c, c.detail_); return; }
                if (walk == Walk::Retry) {
                    ++c.stalls_;
                    if (c.stalls_ > 120) { Fail(c, "map not ready: " + c.detail_); return; }
                    if (c.stalls_ % 30 == 0) Publish(c);
                    break;
                }
                c.stalls_ = 0;
                if (c.kindIndex_ < c.kinds_.size()) {
                    if (++c.tick_ % 15 == 0) Publish(c);
                    break;
                }
            }
            c.phase_ = Phase::Ready;
            // The state of every object the server has told about. It is
            // built here, for the scan is the only thing that changes it.
            //
            // The state of a pet is worked out for every record, and not only
            // for the ones of this scan: a pet that was caught is taken off
            // the map, so the record of it is never read again, and the state
            // of the cache would stay the one it had.
            c.objectCompletion_.clear();
            bool cacheIsToday{};
            {
                std::scoped_lock lock(c.cacheDayMutex_);
                cacheIsToday = c.cacheDay_ == SpawnDay(
                    c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_);
            }
            for (auto& entry : c.known_) {
                auto& target = entry.second;
                const auto wasTaken = cacheIsToday &&
                    target.completion == c.text.Text("state.caught", "Caught") &&
                    target.specialType != 0;
                if (target.specialType) target.completion = CompletionOf(c, target, wasTaken);
                if (!target.objectId) continue;
                c.objectCompletion_[std::make_pair(target.worldId, target.objectId)] = target.completion;
            }
            Publish(c);
            // The numbers of the scan are written to the log as well, for the
            // log is where the details of a run belong. The window shows the
            // ones the player reads while the game runs.
            if (c.core && c.core->log) {
                const auto model = c.model.load();
                if (model) {
                std::uint32_t areaObjects{}, areaUnknown{};
                for (const auto& area : model->areas) {
                    if (area.kind != "grid") continue;
                    areaObjects += area.total;
                    areaUnknown += area.unknown;
                }
                // How many rows still give the experience of the codex, so the
                // number of the rows to catch can be read from the log.
                std::uint32_t worthRows = 0, noneCaught = 0, partlyCaught = 0, doneCaught = 0;
                for (const auto& target : model->targets) {
                    if (!target.petId) continue;
                    if (target.caught <= 0) {
                        ++noneCaught;
                    } else if (target.caught < target.caughtLimit) {
                        ++partlyCaught;
                    } else {
                        ++doneCaught;
                    }
                    if (target.caught >= 0 && target.caught < target.caughtLimit) ++worthRows;
                }
                // Which kinds of object the map holds and how many of each.
                // The names are the ones the game's metadata gives them.
                std::string kinds;
                for (std::size_t kindIndex = 0; kindIndex < c.kindNames_.size(); ++kindIndex) {
                    const auto found = c.kindCounts_.find(c.kinds_[kindIndex]);
                    if (found == c.kindCounts_.end() || found->second == 0) continue;
                    if (!kinds.empty()) kinds += ", ";
                    kinds += c.kindNames_[kindIndex] + "=" + std::to_string(found->second);
                }
                const std::string detail =
                    "RarityScanFast: the scan is done: " + std::to_string(model->entities) +
                    " map objects, " + std::to_string(model->matched) + " rows in the list, " +
                    std::to_string(worthRows) + " of them still give experience" +
                    " (caught 0: " + std::to_string(noneCaught) +
                    ", caught 1-4: " + std::to_string(partlyCaught) +
                    ", caught up: " + std::to_string(doneCaught) + "), " +
                    std::to_string(model->types) + " categories, " + std::to_string(model->entries) +
                    " catalogue entries; server map cache " + std::to_string(model->remoteGroups) +
                    " objects and " + std::to_string(model->remoteRareGroups) + " rare groups; map list " +
                    std::to_string(model->storePets) + "; whole map " + std::to_string(model->mapObjects) +
                    " objects, " + std::to_string(model->mapKnown) + " with server state, " +
                    std::to_string(model->mapObjects > model->mapKnown ? model->mapObjects - model->mapKnown : 0) +
                    " without, " + std::to_string(model->mapRare) + " rare; rare pets " +
                    std::to_string(model->rareTotal) + " in total, " + std::to_string(model->rareTaken) +
                    " taken; areas " + std::to_string(model->areas.size()) + ", " + std::to_string(areaObjects) +
                    " objects, " + std::to_string(areaUnknown) + " not covered; the record of the map holds " +
                    std::to_string(model->trackedTotal) + " groups, " + std::to_string(model->trackedKnown) +
                    " of them with a pet and " + std::to_string(model->trackedEmpty) +
                    " without one, made on " + (model->cacheDay.empty() ? std::string("-") : model->cacheDay) +
                    "; pets " + std::to_string(model->petKnown) + "/" + std::to_string(model->petTotal) +
                    " known, " + std::to_string(model->sweepFound) + " found by the walk; object kinds: " +
                    (kinds.empty() ? std::string("-") : kinds) +
                    "; the game shows the enemies within " + std::to_string(c.aoiRange_) +
                    " metres and keeps them within " + std::to_string(c.aoiVisibleRange_) + " metres";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            }
            // The record of the map is written after the scan, for the server
            // sends the objects of an area only once: the record is what the
            // next session reads, and without it the walk starts from nothing.
            SaveKnown(c);
            // A pet that was caught a moment ago is still in the client's copy
            // of the server state, so the scan is repeated once after a short
            // wait to let that state arrive. It happens once per scan the
            // player asked for, never on its own.
            if (!c.recheckUsed_ && !c.recheckPending_) {
                c.recheckUsed_ = true;
                c.recheckPending_ = true;
                c.recheckWait_ = 120;
            }
            break;
        }
        default: break;
    }
}

// The guard around the scan. It reports what faulted and where.
bool GuardedStep(void* raw) noexcept {
    auto& frame = *static_cast<StepFrame*>(raw);
    auto& c = *frame.c;
    // The module is built with /EHa, so a fault of the game's memory arrives
    // here as an exception and the handles of the walk are let go on the way
    // out: a __try would leave them behind.
    try {
        ScanStepBody(raw);
        return true;
    } catch (...) {
        // The message is built in a plain buffer: a fault must not allocate.
        char message[192]{};
        std::snprintf(message, sizeof(message), "RarityScanFast: a fault in the scan, phase %d, it stops here",
            static_cast<int>(c.phase_));
        if (c.core && c.core->log)
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, StringView(message));
        return false;
    }
}

// The game's callback. It runs the scan under the guard, so that a fault in
// the game's memory does not take the game down.

// A catch that did not succeed is tried again.
//
// The wait for the answer of the catch that was asked for is over, the
// request is given back, the next try waits a moment, and every try waits
// for the answer of the server on its own.
void TryCatchAgain(Context& c) {
    c.catchPollUntil_.store(0);
    c.catchAsked_.store(false);
    c.catchEarliest_.store(GetTickCount64() + kCatchRetryMs);
    c.catchDeadline_.store(GetTickCount64() + kCatchAnswerMs);
}

// Counts a try of the catch.
//
// False when the tries of the row are used up: the catch is then failed, and
// the reason is written down for the log.
bool CountTry(Context& c, std::uint32_t& tried) {
    tried = c.catchTries_.fetch_add(1, std::memory_order_acq_rel) + 1;
    if (tried <= kCatchTries) return true;
    std::scoped_lock lock(c.catchLock_);
    c.catchStage_ = "failed";
    c.catchError_ = "the catch was tried " + std::to_string(kCatchTries) + " times";
    return false;
}

// The catch itself, in the thread of the game.
//
// The player has been sent to the place of a pet of the list, and the pet
// that stands there is caught by the protocol of the game.
void CaptureFailure(Context& c, std::string detail) {
    bool changed{};
    {
        std::scoped_lock lock(c.catchLock_);
        changed = c.catchError_ != detail;
        c.catchStage_ = "failed";
        c.catchError_ = detail;
    }
    c.catchDeadline_.store(0);
    c.catchTravelPending_.store(false);
    c.publishRequested.store(true);
    if (changed && c.core && c.core->log)
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("RarityScan capture: " + detail));
}

CabbirdStatusV1 CABBIRD_CALL CatchWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    try {
        if (c.catchSession_.Owned()) return Ok();
        rarityscan::petcatch::Runtime runtime(*api, &c.catchMetadata_);
        const auto world = rarityscan::petcatch::CurrentWorld(runtime);
        if (c.catchWorldId_.load() != world) throw std::runtime_error("The pet is on another map");
        if (rarityscan::petcatch::IsLoading(runtime)) {
            c.catchAsked_.store(false);
            return Ok();
        }
        const auto place = c.catchPosition_.load();
        rarityscan::petcatch::Live live;
        bool complete = true;
        if (!rarityscan::petcatch::FindNearestLive(runtime,
                static_cast<float>(place[0]), static_cast<float>(place[1]), static_cast<float>(place[2]),
                kCatchLookMetres, c.catchEntityId_.load(), c.catchConfigId_.load(),
                c.catchPetId_.load(), c.catchRarity_.load(), live, complete)) {
            std::uint32_t tried{};
            if (!CountTry(c, tried)) { c.catchDeadline_.store(0); return Ok(); }
            if (tried >= kCatchTries) {
                CaptureFailure(c, complete ? "The selected pet is not nearby or loaded" :
                    "The selected pet was not found within the live scan limit");
            } else TryCatchAgain(c);
            return Ok();
        }
        if (c.catchLiveUuid_ && c.catchLiveUuid_ != live.uuid)
            throw std::runtime_error("The selected pet identity changed before capture");
        c.catchLiveUuid_ = live.uuid;
        c.catchEntityId_.store(live.entityId);
        CabbirdUnityPlayerSnapshotV1 player{sizeof(player)};
        if (!c.player) throw std::runtime_error("The current player is unavailable");
        if (!Succeeded(c.player->snapshot(c.player->user, &player)) ||
            !(player.flags & CABBIRD_UNITY_PLAYER_V1_VALID)) {
            // The player service samples on a Game tick after it is asked;
            // the catch deadline bounds the wait for that sample.
            c.catchAsked_.store(false);
            return Ok();
        }
        const std::array<double, 3> where{live.x, live.y, live.z};
        const double dx = player.position[0] - where[0], dy = player.position[1] - where[1],
                     dz = player.position[2] - where[2];
        if (!UsablePlace(where.data())) throw std::runtime_error("The selected pet position is invalid");
        if (dx * dx + dy * dy + dz * dz > kCatchOnPetMetres * kCatchOnPetMetres) {
            // CatchWork is admitted only after catchEarliest_: refresh a moving
            // target at the existing travel interval, not once per whole try.
            {
                CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                request.entity_id = player.entity_id;
                std::copy(where.begin(), where.end(), request.position);
                if (!c.teleport) throw std::runtime_error("The player could not be sent to the selected pet");
                const auto moved = c.teleport->teleport(c.teleport->user, &request);
                // NOT_FOUND: the host has no current player sample yet; the
                // teleport asked for one, and the catch deadline bounds the wait.
                if (moved.code == CABBIRD_STATUS_V1_NOT_FOUND) { c.catchAsked_.store(false); return Ok(); }
                if (!Succeeded(moved))
                    throw std::runtime_error("The player could not be sent to the selected pet");
                c.catchPosition_.store(where);
            }
            // A successful teleport call only queues movement. Confirm the
            // actual snapshot on a later frame before reserving a card.
            c.catchAsked_.store(false);
            c.catchEarliest_.store(GetTickCount64() + kCatchTravelMs);
            return Ok();
        }
        std::uint32_t tried{};
        if (!CountTry(c, tried)) { c.catchDeadline_.store(0); return Ok(); }
        const auto ball = rarityscan::petcatch::CurrentBall(runtime);
        c.catchSession_.Begin(runtime, live, world, ball);
        c.catchPollUntil_.store(GetTickCount64() + kCatchAnswerMs);
        c.catchDeadline_.store(GetTickCount64() + kCatchAnswerMs);
        {
            std::scoped_lock lock(c.catchLock_);
            c.catchStage_ = "card";
            c.catchUuid_ = std::to_string(live.uuid);
            c.catchError_.clear();
        }
        if (c.core && c.core->log) {
            const auto detail = "RarityScan native capture: entity=" + std::to_string(live.entityId) +
                " uuid=" + std::to_string(live.uuid) + " config=" + std::to_string(live.configId) +
                " pet=" + std::to_string(live.petId) + " card=" + std::to_string(ball) +
                " try=" + std::to_string(tried);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
    } catch (const std::exception& error) { CaptureFailure(c, error.what()); }
      catch (...) { CaptureFailure(c, "Unexpected native capture failure"); }
    return Ok();
}

// One native transaction is polled until settlement or refund relinquishes it.
CabbirdStatusV1 CABBIRD_CALL CatchPollWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    try {
        rarityscan::petcatch::Runtime runtime(*api, &c.catchMetadata_);
        if (!c.catchSession_.Owned() && c.catchTravelPending_.load()) {
            if (rarityscan::petcatch::IsLoading(runtime)) return Ok();
            const auto world = rarityscan::petcatch::CurrentWorld(runtime);
            if (!c.catchWorldId_.load()) c.catchWorldId_.store(world);
            if (c.catchWorldId_.load() != world) throw std::runtime_error("The pet is on another map");
            const auto place = c.catchPosition_.load();
            auto where = place;
            rarityscan::petcatch::Live live;
            bool complete = true;
            if (rarityscan::petcatch::FindNearestLive(runtime,
                    static_cast<float>(place[0]), static_cast<float>(place[1]), static_cast<float>(place[2]),
                    kCatchLookMetres, c.catchEntityId_.load(), c.catchConfigId_.load(),
                    c.catchPetId_.load(), c.catchRarity_.load(), live, complete)) {
                where = {live.x, live.y, live.z};
                c.catchEntityId_.store(live.entityId);
                c.catchLiveUuid_ = live.uuid;
            }
            if (!UsablePlace(where.data()))
                throw std::runtime_error("The selected pet position is unavailable");
            // Entity 0: the teleport resolves the local player itself.
            CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
            std::copy(where.begin(), where.end(), request.position);
            if (!c.teleport) throw std::runtime_error("The player could not be sent to the selected pet");
            const auto moved = c.teleport->teleport(c.teleport->user, &request);
            // NOT_FOUND: no current player sample yet; travel stays pending
            // and the catch deadline bounds the wait.
            if (moved.code == CABBIRD_STATUS_V1_NOT_FOUND) return Ok();
            if (!Succeeded(moved))
                throw std::runtime_error("The player could not be sent to the selected pet");
            c.catchPosition_.store(where);
            c.catchEarliest_.store(GetTickCount64() + kCatchTravelMs);
            c.catchTravelPending_.store(false);
            c.catchAsked_.store(false);
            return Ok();
        }
        if (!c.catchSession_.Owned()) return Ok();
        const auto state = c.catchSession_.Poll(runtime);
        std::string stage;
        std::string key;
        std::string success;
        std::string guid;
        std::string uuid;
        std::string error;
        std::string previous;
        {
            std::scoped_lock lock(c.catchLock_);
            previous = c.catchStage_;
            stage = state.stage;
            key = state.key;
            success = state.success;
            guid = state.guid;
            uuid = state.uuid;
            error = state.error;
            c.catchStage_ = state.stage;
            c.catchKey_ = state.key;
            c.catchSuccess_ = state.success;
            c.catchGuid_ = state.guid;
            c.catchUuid_ = state.uuid;
            c.catchError_ = state.error;
        }
        // The end of the catch is worth saying, for it is the answer of the
        // server and not a guess of the plugin.  It is said once, for the
        // state is read again and again while the catch is looked at.
        if ((stage == "done" || stage == "failed") && stage != previous) {
            if (c.core && c.core->log) {
                const std::string detail = "RarityScanFast: the catch of " + uuid + " is " + stage +
                    " key=" + key + " success=" + success + " pet=" + guid +
                    (error.empty() ? "" : " error=" + error);
                c.core->log(c.core->user,
                            stage == "done" ? CABBIRD_CORE_LOG_LEVEL_V1_INFO
                                            : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            StringView(detail));
            }
            // The pet is caught, so it is not on the map any more. The record
            // of it says so, for the server only knows the groups that are
            // near the player, and the record is what the next session reads.
            if (stage == "done" && success == "true") {
                const auto objectId = c.catchObjectId_.exchange(0);
                const auto worldId = c.catchWorldId_.exchange(0);
                const auto petId = c.catchPetId_.exchange(0);
                const auto memberIndex = c.catchMemberIndex_.exchange(0);
                const auto boss = c.catchBoss_.exchange(false);
                if (objectId) {
                    // A pet that was caught comes back: the game fills the
                    // place with a new one ten minutes after the catch. A rare
                    // pet is gone for good; an ordinary one is hidden for the
                    // ten minutes and then comes back.
                    const auto known = c.known_.find(std::make_pair(worldId, objectId));
                    if (known != c.known_.end() && known->second.specialType != 0) {
                        known->second.completion = c.text.Text("state.caught", "Caught");
                    } else if (petId) {
                        const std::string place = std::to_string(worldId) + ":" +
                            std::to_string(objectId) + ":" + std::to_string(petId) + ":" +
                            std::to_string(memberIndex);
                        c.emptyUntil_[place] = GetTickCount64() +
                            (boss ? kBossHideMs : kEmptyHideMs);
                    }
                    c.publishRequested.store(true);
                }
            }
            // The server answered and the pet was not caught. The pet still
            // stands at the place of its row, so the catch is tried again
            // while tries are left.
            //
            // An answer that names an error is not tried again: the server
            // said why it will not catch this pet, and another card would not
            // change that. A catch the game gave up waiting for is not such an
            // answer.
            if (state.retryable && !c.catchSession_.Owned() &&
                c.catchTries_.load() < kCatchTries) {
                TryCatchAgain(c);
                std::scoped_lock lock(c.catchLock_);
                c.catchStage_ = "retry";
                c.catchError_.clear();
            } else {
                c.catchPollUntil_.store(0);
                c.catchDeadline_.store(0);
            }
        }
    } catch (const std::exception& error) { CaptureFailure(c, error.what()); }
      catch (...) { CaptureFailure(c, "Unexpected native capture polling failure"); }
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL RuntimeWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(user);
    if (!api || api->struct_size < sizeof(*api) || api->api_version != 2 || !ApiUsable(&api->v1) ||
        !api->il2cpp_class_is_valuetype || !api->il2cpp_class_value_size || !api->il2cpp_class_from_type) {
        c.detail_ = "the IL2CPP API of the game is incomplete";
        c.phase_ = Phase::Unavailable;
        c.publishRequested.store(true);
        return Ok();
    }
    // The whole game callback is guarded: ProbePetStores and ReadCatalog run
    // before the scan step and touch the game's memory too.
    try {
    const Runtime runtime(*api);
    // The record of the map was read while the plugin loaded.  It is not read
    // here: that is a pause of the game, and this runs on the thread of the
    // game.
    // Whether the game is loading a new area.
    //
    // The transfer of the player takes seconds when the area is far away,
    // and the groups of the new area are not there while it runs. The game
    // says so itself: the flow of the transfer is running.
    {
        auto* flowClass = runtime.FindClassAnyImage("Azur.Gameplay.Flows", "GameFlow");
        const auto* loadingMethod = flowClass
            ? runtime.FindMethodBySignature(flowClass, "get_inLoading", {}) : nullptr;
        bool loading{};
        if (loadingMethod) Value(runtime, loadingMethod, nullptr, nullptr, loading);
        c.loading_ = loading;
    }
    // The codex of the game is read now and then, so the count of the
    // catches follows the game while it runs. A second is enough: the game
    // itself is not quicker than that.
    // The stores of the game are looked for until they are there: the game
    // makes them while it loads, and a walk that runs before that would leave
    // the codex empty for the whole session.
    if (!c.petStoreProbed_) ProbePetStores(runtime, c);
    {
        const auto now = Clock::now();
        if (now - c.lastCatalogRead_ > std::chrono::seconds(1)) {
            const bool first = c.lastCatalogRead_ == Clock::time_point{};
            c.lastCatalogRead_ = now;
            const auto started = Clock::now();
            const bool changed = ReadCatalog(runtime, c);
            const auto spent = std::chrono::duration_cast<std::chrono::microseconds>(
                Clock::now() - started).count();
            if (changed) Publish(c);
            // The time the read took is said once, so the cost of it is
            // known.
            if (first || changed) {
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: the codex was read in " +
                        std::to_string(spent / 1000) + " ms for " +
                        std::to_string(c.catalogInfo_.size()) + " kinds";
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                }
            }
        }
    }
    StepFrame frame{&c, &runtime};
    if (!GuardedStep(&frame)) {
        // The scan is over: the game is still alive, so the plugin says what
        // happened and stops asking for more.
        Fail(c, "the scan stopped on a fault in the game's memory");
        return Ok();
    }
    return Ok();
    } catch (...) {
        c.detail_ = "the scan stopped on a fault in the game's memory";
        c.phase_ = Phase::Unavailable;
        c.publishRequested.store(true);
        return Ok();
    }
}

// ---------------------------------------------------------------------------
// Catalogue export
// ---------------------------------------------------------------------------

// The directory the host keeps for this plugin.
//
// The host hands it over while the plugin loads, and it is the only place the
// plugin writes: the plugin's own package directory is watched by the host,
// and the directory next to the host's own files belongs to the host. A host
// that gives no directory is a host the plugin does not write to.
std::wstring RuntimeRoot(Context& c) {
    return c.stateDirectory_;
}

// The map that came with the plugin.
//
// The places of the pets do not change from one day to the next: the group
// holds its pets in the same places, and the rarity of them is what the
// server rolls every day. So the map of the places can be shipped with the
// plugin, and the player has the map of the pets without walking it over.
//
// The rarity of a pet is not in that map: the server rolls it again every
// day, and the plugin reads it from the server, which is the only place it
// is true.
void LoadMapData(Context& c) {
    if (c.mapDataLoaded_) return;
    const auto say = [&](const std::string& text) {
        if (c.core && c.core->log) {
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text));
        }
    };
    std::string directory = c.pluginDirectory_;
    if (directory.empty()) {
        say("RarityScanFast: the map of the plugin cannot be read, the host does not say where the plugin is");
        return;
    }
    say("RarityScanFast: the plugin is in " + directory);
    while (!directory.empty() && (directory.back() == '\\' || directory.back() == '/'))
        directory.pop_back();
    if (directory.empty()) return;
    directory += "\\assets\\map-data.json";
    // The host says where the plugin is in utf-8, and the path holds the
    // Chinese name of the place the game is in. A narrow path is read as the
    // codepage of the system, and the file is not found: the path is wide.
    std::wstring widePath;
    {
        const auto characters = MultiByteToWideChar(CP_UTF8, 0, directory.c_str(),
            static_cast<int>(directory.size()), nullptr, 0);
        if (characters > 0) {
            widePath.assign(static_cast<std::size_t>(characters), L'\0');
            MultiByteToWideChar(CP_UTF8, 0, directory.c_str(), static_cast<int>(directory.size()),
                widePath.data(), characters);
        }
    }
    if (widePath.empty()) {
        say("RarityScanFast: the path of the map of the plugin is not read: " + directory);
        return;
    }
    std::ifstream file(widePath, std::ios::binary);
    if (!file) {
        say("RarityScanFast: the map of the plugin is not there: " + directory);
        return;
    }
    std::uint32_t groups = 0;
    try {
        const auto rows = Json::parse(file);
        if (!rows.is_array()) throw std::runtime_error("map data must be an array");
        for (const auto& row : rows) {
            const auto worldId = row.at("worldId").get<std::int32_t>();
            const auto objectId = row.at("objectId").get<std::int32_t>();
            const auto key = std::make_pair(worldId, objectId);
            if (c.groupMembers_.count(key)) continue;
            std::vector<GroupMember> members;
            const auto& sourceMembers = row.at("members");
            if (!sourceMembers.is_array()) throw std::runtime_error("map members must be an array");
            for (const auto& source : sourceMembers) {
                GroupMember entry;
                entry.configId = source.at("configId").get<std::int32_t>();
                const auto position = source.at("position").get<std::array<double, 3>>();
                std::copy(position.begin(), position.end(), entry.position);
                if (!std::isfinite(entry.position[0]) || !std::isfinite(entry.position[1]) ||
                        !std::isfinite(entry.position[2])) continue;
                entry.night = source.value("night", false);
                entry.boss = source.value("boss", false);
                entry.memberIndex = static_cast<std::int32_t>(members.size());
                members.push_back(entry);
            }
            if (members.empty()) continue;
            c.groupMembers_[key] = std::move(members);
            c.mapDataGroupKeys_.insert(key);
            c.mapDataGroups_ += 1;
            ++groups;
        }
        c.mapDataLoaded_ = !file.bad() && groups > 0;
    } catch (const std::exception& error) {
        say(std::string("RarityScanFast: invalid map JSON: ") + error.what());
    }
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: the map of the plugin holds " +
            std::to_string(groups) + " groups";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
}

// A group that the record holds in two maps at once is a copy.
//
// A group of the game stands in one map: the game keeps one set of objects for
// the whole game, and an object of one map is not an object of another. A group
// whose members are the same in two maps of the record was copied when the map
// of it was not known yet, and the copy says that a pet stands in a map where
// there is nothing at all.
//
// The copy that was really read is the one the server has told about: a group
// the player has been near has a state of its own, and a group that was only
// copied has none. The other copy is dropped.
void DropCopiedGroups(Context& c) {
    std::map<std::int32_t, std::vector<std::pair<std::int32_t, std::string>>> byObject;
    for (const auto& entry : c.groupMembers_) {
        byObject[entry.first.second].push_back({entry.first.first, GroupMark(entry.second)});
    }
    std::vector<std::pair<std::int32_t, std::int32_t>> drop;
    for (const auto& entry : byObject) {
        if (entry.second.size() < 2) continue;
        // The groups whose members are the same are one group.
        const auto& first = entry.second.front().second;
        bool same = true;
        for (const auto& other : entry.second) {
            if (other.second != first) {
                same = false;
                break;
            }
        }
        if (!same) continue;
        // The one the server has told about is the one that is real.
        std::vector<std::int32_t> recorded;
        for (const auto& other : entry.second) {
            if (c.known_.count(std::make_pair(other.first, entry.first))) recorded.push_back(other.first);
        }
        if (recorded.size() != 1) continue;
        for (const auto& other : entry.second) {
            if (other.first != recorded.front()) drop.push_back({other.first, entry.first});
        }
    }
    if (drop.empty()) return;
    for (const auto& key : drop) {
        c.groupMembers_.erase(key);
        c.groupRares_.erase(key);
        c.visitedGroups_.erase(key);
    }
    // The marks that pointed at a dropped group point at nothing now, and a
    // mark of a group that is still there is kept.
    for (auto it = c.groupMarks_.begin(); it != c.groupMarks_.end();) {
        it = c.groupMembers_.count(it->second) ? std::next(it) : c.groupMarks_.erase(it);
    }
    for (auto it = c.coarseMarks_.begin(); it != c.coarseMarks_.end();) {
        it = c.groupMembers_.count(it->second) ? std::next(it) : c.coarseMarks_.erase(it);
    }
    if (c.core && c.core->log) {
        const std::string detail = "RarityScanFast: " + std::to_string(drop.size()) +
            " groups of the record were copies of a group of another map, and they are dropped";
        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
    }
}

// The accumulated list survives a restart: the server sends an area's objects
// only once, so the map's list is built over many sessions.
//
// It is read through the storage of the host, from the directory the host
// keeps for this plugin. The reading happens while the plugin loads, which is
// not the game domain.
void LoadKnown(Context& c) {
    if (c.knownLoaded_) return;
    c.knownLoaded_ = true;
    const auto today = SpawnDay(c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_);
    {
        std::scoped_lock lock(c.cacheDayMutex_);
        c.cacheDay_ = today;
    }
    if (!c.storage || !c.storage->read) return;
    // The record is a large document, so the size is asked for first.
    std::size_t size{};
    const auto sizing = c.storage->read(c.storage->user, StringView("rarity-scan-cache.json"), {}, &size);
    if ((!Succeeded(sizing) && sizing.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) || !size ||
        size > 4U * 1024U * 1024U) {
        return;
    }
    std::vector<std::uint8_t> bytes(size);
    size_t read = bytes.size();
    const auto status = c.storage->read(c.storage->user, StringView("rarity-scan-cache.json"),
        {bytes.data(), bytes.size()}, &read);
    if (!Succeeded(status) || !read) return;
    try {
        Json cache = Json::parse(bytes.begin(), bytes.begin() + read);
        if (!cache.is_object()) return;
        // Midnight-based caches retain their positions but cannot establish
        // which spawn day their dynamic observations belong to.
        const bool cacheIsToday = cache.contains("resetHour") &&
            cache["resetHour"] == c.spawnResetHour_ &&
            cache.contains("resetUtcOffsetMinutes") &&
            cache["resetUtcOffsetMinutes"] == c.spawnResetUtcOffsetMinutes_ &&
            cache.contains("day") && cache["day"] == today;
        // The members of the groups the walk has reached.
        //
        // The key of a group is the map and the object, with a colon between
        // them. An entry whose key is not of that shape is not read.
        if (cache.contains("groups") && cache["groups"].is_object()) {
            for (const auto& entry : cache["groups"].items()) {
                if (!entry.value().is_array()) continue;
                std::int32_t objectId{};
                std::int32_t worldId{};
                const auto colon = entry.key().find(':');
                if (colon == std::string::npos) continue;
                try {
                    worldId = std::stoi(entry.key().substr(0, colon));
                    objectId = std::stoi(entry.key().substr(colon + 1));
                } catch (...) { continue; }
                std::vector<GroupMember> members;
                const auto& list = entry.value();
                for (std::size_t number = 0; number < list.size(); ++number) {
                    const auto& value = list[number];
                    if (!value.is_object()) continue;
                    GroupMember member;
                    member.memberIndex = value.value("memberIndex", static_cast<std::int32_t>(number));
                    member.configId = value.value("configId", 0);
                    member.night = value.value("night", false);
                    member.boss = value.value("boss", false);
                    member.rarity = cacheIsToday ? value.value("rarity", 0) : 0;
                    member.colorfulId = cacheIsToday ? value.value("colorfulId", 0) : 0;
                    member.caught = cacheIsToday && value.value("caught", false);
                    if (value.contains("position") && value["position"].is_array()) {
                        const auto& numbers = value["position"];
                        for (std::size_t index = 0; index < numbers.size() && index < 3; ++index)
                            member.position[index] = numbers[index].get<double>();
                    }
                    members.push_back(member);
                }
                // The one place the game fills with a placeholder is left out
                // of the record as well. The record was written before the
                // place was known, or the walk of the map did not pass it, and
                // a member of it that comes back would be a row the player
                // cannot act on.
                members.erase(std::remove_if(members.begin(), members.end(),
                    [](const GroupMember& member) {
                        return (member.rarity == 4 || member.rarity == 5) &&
                            IsBlockedPlace(member.position[0], member.position[1], member.position[2]);
                    }), members.end());
                if (members.empty()) continue;
                // The record of the map of the plugin is the truth about
                // the places of the game. A group the record does not hold
                // was a place the game filled for a while and took away:
                // it is not a place of the map, and a row of it sends the
                // player where nothing stands.
                const auto groupKey = std::make_pair(worldId, objectId);
                if (c.mapDataLoaded_ && !c.groupMembers_.count(groupKey)) continue;
                const auto packaged = c.groupMembers_.find(groupKey);
                if (packaged != c.groupMembers_.end()) {
                    // Keep authoritative map placement and schedule metadata,
                    // while restoring the cached per-member appearance/state.
                    for (std::size_t index = 0; index < members.size(); ++index) {
                        const auto& cached = members[index];
                        auto found = std::find_if(packaged->second.begin(), packaged->second.end(),
                            [&](const GroupMember& member) {
                                return cached.memberIndex >= 0 && member.memberIndex == cached.memberIndex;
                            });
                        if (found == packaged->second.end() && cached.memberIndex < 0 && index < packaged->second.size())
                            found = packaged->second.begin() + index;
                        if (found == packaged->second.end()) continue;
                        if (!cacheIsToday || cached.configId != found->configId) continue;
                        found->rarity = cached.rarity;
                        found->colorfulId = cached.colorfulId;
                        found->caught = cached.caught;
                    }
                    continue;
                }
                c.groupMembers_[groupKey] = std::move(members);
            }
        }
        // The mark of every group.
        if (cache.contains("marks") && cache["marks"].is_object()) {
            for (const auto& entry : cache["marks"].items()) {
                if (!entry.value().is_string()) continue;
                const auto text = entry.value().get<std::string>();
                const auto bar = entry.key().find('|');
                if (bar == std::string::npos) continue;
                std::int32_t worldId{};
                std::int32_t objectId{};
                try {
                    worldId = std::stoi(entry.key().substr(0, bar));
                    const auto colon = text.find(':');
                    if (colon == std::string::npos) continue;
                    objectId = std::stoi(text.substr(colon + 1));
                } catch (...) { continue; }
                c.groupMarks_[std::make_pair(worldId, entry.key().substr(bar + 1))] =
                    std::make_pair(worldId, objectId);
            }
        }
        // The groups the walk has come to. The answer is about the day the
        // walk was made: the rare pets are new every day, so a group that
        // held nothing then may hold one now.
        if (cacheIsToday && cache.contains("visited") && cache["visited"].is_array()) {
            const auto& list = cache["visited"];
            for (std::size_t number = 0; number < list.size(); ++number) {
                if (!list[number].is_string()) continue;
                const auto text = list[number].get<std::string>();
                const auto colon = text.find(':');
                if (colon == std::string::npos) continue;
                std::int32_t worldId{};
                std::int32_t objectId{};
                try {
                    worldId = std::stoi(text.substr(0, colon));
                    objectId = std::stoi(text.substr(colon + 1));
                } catch (...) { continue; }
                c.visitedGroups_.insert(std::make_pair(worldId, objectId));
            }
        }
        // What every group says about its rare member.
        if (cacheIsToday && cache.contains("rares") && cache["rares"].is_object()) {
            for (const auto& entry : cache["rares"].items()) {
                if (!entry.value().is_object()) continue;
                std::int32_t worldId{};
                std::int32_t objectId{};
                const auto colon = entry.key().find(':');
                if (colon == std::string::npos) continue;
                try {
                    worldId = std::stoi(entry.key().substr(0, colon));
                    objectId = std::stoi(entry.key().substr(colon + 1));
                } catch (...) { continue; }
                c.groupRares_[std::make_pair(worldId, objectId)] = {entry.value().value("index", 0),
                    entry.value().value("rarity", 0)};
            }
        }
        // The pets the server has told about.
        if (cache.contains("pets") && cache["pets"].is_object()) {
            for (const auto& pet : cache["pets"].items()) {
            const auto& value = pet.value();
            if (!value.is_object()) continue;
            Target target;
            target.objectId = value.value("objectId", 0);
            target.specialType = cacheIsToday ? value.value("specialType", 0) : 0;
            target.specialValue = cacheIsToday ? value.value("specialValue", 0) : 0;
            target.colorfulId = cacheIsToday ? value.value("colorfulId", 0) : 0;
            target.groupId = value.value("groupId", 0);
            target.petId = value.value("petId", 0);
            target.enemyId = value.value("enemyId", 0);
            target.rarity = RarityLabel(c.text, target.specialType);
            target.category = target.rarity;
            target.kind = value.value("kind", std::string("map"));
            target.name = value.value("name", std::string());
            // The bare name is kept beside the shown one: the search runs over
            // it, and it is what a live entity is matched with.
            target.petName = value.value("petName", std::string());
            // The state of the pet: whether it was caught. The text of the
            // state is the one of the language of this session, for the text
            // of the cache was written in the language of the session that
            // wrote it. The flag beside it says the same thing without a
            // language, so a record written in one language is read in
            // another.
            const auto caughtText = c.text.Text("state.caught", "Caught");
            const auto stored = value.value("completion", std::string());
            const auto wasCaught = cacheIsToday &&
                (value.value("caught", false) || stored == caughtText);
            // An ordinary pet is never marked caught: the server's settled
            // flag is about the group, not about one pet, and an older record
            // may hold the flag from a version that read it as a catch.
            target.completion = (target.specialType == 0 || !wasCaught)
                ? c.text.Text("state.unknown", "Unknown") : caughtText;
            target.worldId = value.value("worldId", 0);
            target.pointId = value.value("pointId", 0);
            if (value.contains("position") && value["position"].is_array()) {
                const auto& values = value["position"];
                for (std::size_t index = 0; index < values.size() && index < 3; ++index)
                    target.position[index] = values[index].get<double>();
            }
            if (target.objectId > 0) {
                // The rows of the tables are only what a group would hold.
                // The walk of the map gives every group it reaches rows of
                // its own, with the places the members of it stand at, and a
                // group the walk has not reached is not a group of enemies
                // at all: the table of the map holds more than the groups,
                // and a row of the rest sends the player to an empty place.
                if (target.kind != "entity" &&
                    !c.groupMembers_.count(std::make_pair(target.worldId, target.objectId))) continue;
                c.known_[std::make_pair(target.worldId, target.objectId)] = std::move(target);
            }
        }
        }
        // The coarse mark of every group.
        if (cache.contains("coarse") && cache["coarse"].is_object()) {
            for (const auto& entry : cache["coarse"].items()) {
                if (!entry.value().is_string()) continue;
                const auto text = entry.value().get<std::string>();
                const auto bar = entry.key().find('|');
                if (bar == std::string::npos) continue;
                std::int32_t worldId{};
                std::int32_t objectId{};
                try {
                    worldId = std::stoi(entry.key().substr(0, bar));
                    const auto colon = text.find(':');
                    if (colon == std::string::npos) continue;
                    objectId = std::stoi(text.substr(colon + 1));
                } catch (...) { continue; }
                c.coarseMarks_[std::make_pair(worldId, entry.key().substr(bar + 1))] =
                    std::make_pair(worldId, objectId);
            }
        }
    } catch (...) {}
    // An ordinary pet is never caught: an older record may hold the flag
    // from a version that read the server's settled group as a catch.
    {
        const auto caughtText = c.text.Text("state.caught", "Caught");
        const auto unknown = c.text.Text("state.unknown", "Unknown");
        for (auto& entry : c.known_) {
            if (entry.second.specialType == 0 && entry.second.completion == caughtText)
                entry.second.completion = unknown;
        }
    }
    DropCopiedGroups(c);
}

// The record of the map, as a document.
//
// The document is made in the game domain, for it is made of what the game
// has told the plugin, and the way the settings are saved is the same: the
// document is made where the state is, and the writing of it is given to the
// worker domain, for the game domain must not do file I/O.
std::string BuildCache(Context& c) {
    try {
    Json cache = Json::object();
    // The day of the record. The places of the pets do not change from one
    // day to the next, but which pets are there does.
    {
        std::scoped_lock lock(c.cacheDayMutex_);
        cache["day"] = c.cacheDay_.empty()
            ? SpawnDay(c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_)
            : c.cacheDay_;
    }
    cache["resetHour"] = c.spawnResetHour_;
    cache["resetUtcOffsetMinutes"] = c.spawnResetUtcOffsetMinutes_;
    Json pets = Json::object();
    const auto caughtText = c.text.Text("state.caught", "Caught");
    for (const auto& entry : c.known_) {
        const auto& target = entry.second;
        const bool caught = target.specialType != 0 && target.completion == caughtText;
        // The key carries the map as well: the same object id stands for a
        // different pet on another map.
        pets[std::to_string(target.worldId) + ":" + std::to_string(target.objectId)] =
            {{"objectId", target.objectId}, {"specialType", target.specialType},
            {"specialValue", target.specialValue}, {"colorfulId", target.colorfulId}, {"groupId", target.groupId},
            {"petId", target.petId}, {"enemyId", target.enemyId},
            {"kind", target.kind}, {"name", target.name},
            {"petName", target.petName},
            {"completion", caught ? caughtText : c.text.Text("state.unknown", "Unknown")},
            // Whether the pet was caught, without a language: the text of the
            // state is the one of the session that wrote the record, and the
            // record is read in a session of another language sometimes.
            {"caught", caught},
            {"worldId", target.worldId}, {"pointId", target.pointId},
            {"position", {target.position[0], target.position[1], target.position[2]}}};
    }
    cache["pets"] = std::move(pets);
    // The enemy table of the game: the kind of every monster the game knows,
    // and the pet it is. The table of the game is larger than the table the
    // map of the plugin carries, and it tells which kind a name stands for.
    {
        Json enemyTable = Json::object();
        for (const auto& entry : c.enemyBasePet_) {
            enemyTable[std::to_string(entry.first)] = entry.second;
        }
        cache["enemyTable"] = std::move(enemyTable);
    }
    // The members of the groups the walk has reached.
    Json groups = Json::object();
    for (const auto& entry : c.groupMembers_) {
        // A group whose map is not known is left out: a row that says the
        // wrong map sends the player to a place where nothing stands.
        if (!entry.first.first) continue;
        Json list = Json::array();
        for (const auto& member : entry.second) {
            list.push_back({{"memberIndex", member.memberIndex}, {"configId", member.configId}, {"rarity", member.rarity},
                {"colorfulId", member.colorfulId}, {"caught", member.caught},
                {"night", member.night}, {"boss", member.boss},
                {"position", {member.position[0], member.position[1], member.position[2]}}});
        }
        // The key carries the map: the same number stands for a different
        // group on another map.
        groups[std::to_string(entry.first.first) + ":" + std::to_string(entry.first.second)] =
            std::move(list);
    }
    cache["groups"] = std::move(groups);
    // The mark of every group, so the groups the game tells about under
    // different ids are held once when the record is read again.
    Json marks = Json::object();
    for (const auto& entry : c.groupMarks_) {
        marks[std::to_string(entry.first.first) + "|" + entry.first.second] =
            std::to_string(entry.second.first) + ":" + std::to_string(entry.second.second);
    }
    cache["marks"] = std::move(marks);
    // The coarse mark of every group.
    Json coarse = Json::object();
    for (const auto& entry : c.coarseMarks_) {
        coarse[std::to_string(entry.first.first) + "|" + entry.first.second] =
            std::to_string(entry.second.first) + ":" + std::to_string(entry.second.second);
    }
    cache["coarse"] = std::move(coarse);
    // The groups the walk has come to.
    Json visited = Json::array();
    for (const auto& entry : c.visitedGroups_) {
        // A group whose map is not known is left out: a group of the map
        // of the player is said to have been read, and it has not.
        if (!entry.first) continue;
        visited.push_back(std::to_string(entry.first) + ":" + std::to_string(entry.second));
    }
    cache["visited"] = std::move(visited);
    // What every group says about its rare member.
    Json rares = Json::object();
    for (const auto& entry : c.groupRares_) {
        // A group whose map is not known is left out, for the same reason.
        if (!entry.first.first) continue;
        rares[std::to_string(entry.first.first) + ":" + std::to_string(entry.first.second)] =
            {{"index", entry.second.index}, {"rarity", entry.second.rarity}};
    }
    cache["rares"] = std::move(rares);
    return cache.dump(2);
    } catch (...) {
        // A record that cannot be built is not worth stopping for.
        return {};
    }
}

// The write of the record of the map, in the worker domain.
//
// The document is made in the game domain, for it is made of what the game
// has told the plugin, and the writing of it is given to the worker domain of
// the host, for the game domain must not do file I/O.
void CABBIRD_CALL WriteCacheTask(void* raw, CabbirdGenerationHandleV1) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::scoped_lock ioLock(c.cacheIoLock_);
        for (;;) {
            std::string document;
            {
                std::scoped_lock lock(c.cacheLock_);
                if (c.cachePending_.empty()) { c.cacheWriteScheduled_ = false; return; }
                document = std::exchange(c.cachePending_, {});
            }
            auto status = Status(CABBIRD_STATUS_V1_FAILED);
            try {
                if (c.storage && c.storage->write_atomic)
                    status = c.storage->write_atomic(c.storage->user, StringView("rarity-scan-cache.json"),
                        {reinterpret_cast<const std::uint8_t*>(document.data()), document.size()});
            } catch (...) {}
            if (Succeeded(status)) continue;
            {
                std::scoped_lock lock(c.cacheLock_);
                if (c.cachePending_.empty()) c.cachePending_ = std::move(document);
                c.cacheWriteScheduled_ = false;
            }
            if (c.core && c.core->log) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView("RarityScanFast: the record of the map was not written"));
            return;
        }
    } catch (...) {
        std::scoped_lock lock(c.cacheLock_);
        c.cacheWriteScheduled_ = false;
    }
}

// The record of the map is written, in the worker domain.
//
// The document is made in the game domain, for it is made of what the game
// has told the plugin, and the writing of it is given to the worker domain of
// the host, for the game domain must not do file I/O.
void SaveKnown(Context& c) {
    if (!c.storage || !c.storage->write_atomic || !c.scheduler || !c.scheduler->schedule) return;
    const auto document = BuildCache(c);
    if (document.empty()) return;
    {
        std::scoped_lock lock(c.cacheLock_);
        c.cachePending_ = document;
        if (c.cacheWriteScheduled_) return;
        c.cacheWriteScheduled_ = true;
    }
    CabbirdGenerationHandleV1 task{};
    const auto scheduled = c.scheduler->schedule(c.scheduler->user, 0, WriteCacheTask, &c, &task);
    if (!Succeeded(scheduled)) {
        std::scoped_lock lock(c.cacheLock_);
        c.cacheWriteScheduled_ = false;
    }
}


// The filter of a column of the table.
//
// It works the way the filter of a column of a spreadsheet works: the values
// the column holds are listed, each with a box, and the list is cut down to
// the ones whose box is on. A column whose list of chosen values is empty
// shows every value of it.
template <class T, class Label>
void FilterPopup(Context& c, const char* id, std::string_view title,
    const std::vector<T>& values, std::vector<T>& chosen, Label label) {
    int open = 1;
    if (!c.ui->begin_popup_modal(c.ui->user, StringView(id), &open, 0)) return;
    c.ui->text(c.ui->user, StringView(title));
    for (const auto& value : values) {
        int state = chosen.empty() ||
            std::find(chosen.begin(), chosen.end(), value) != chosen.end() ? 1 : 0;
        const std::string text = label(value);
        if (c.ui->checkbox(c.ui->user, StringView(text), &state)) {
            if (chosen.empty()) {
                // Every value is on, so turning one off leaves the rest.
                chosen = values;
                chosen.erase(std::remove(chosen.begin(), chosen.end(), value), chosen.end());
            } else {
                const auto found = std::find(chosen.begin(), chosen.end(), value);
                if (found != chosen.end()) chosen.erase(found);
                else chosen.push_back(value);
                // Every value chosen is the same as none of them chosen.
                if (chosen.size() == values.size()) chosen.clear();
            }
        }
    }
    if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("filter.all", "All")), 0, 0, true))
        chosen.clear();
    if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("filter.close", "Close")), 0, 0, true))
        c.ui->close_current_popup(c.ui->user);
    c.ui->end_popup(c.ui->user);
}

// ---------------------------------------------------------------------------
// UI
// ---------------------------------------------------------------------------

std::string PositionText(const Target& target) {
    char buffer[128]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f, %.1f, %.1f", target.position[0], target.position[1], target.position[2]);
    return buffer;
}

std::string PositionText(const Vector3& position) {
    char buffer[128]{};
    std::snprintf(buffer, sizeof(buffer), "%.1f, %.1f, %.1f", position.x, position.y, position.z);
    return buffer;
}

// ---------------------------------------------------------------------------
// The key that starts a scan
// ---------------------------------------------------------------------------

bool KeyDown(const CabbirdInputSnapshotV1& snap, unsigned vk) noexcept {
    return vk < 256U && (snap.keys[vk / 8U] & (1U << (vk % 8U))) != 0;
}

// The name of a key as the player knows it.
//
// The word is returned by value: the name of a key is made here, and a view
// of it would be a view of a string that is gone when the function returns.
std::string FormatVirtualKey(Context& c, std::uint32_t key) {
    if (key == 0) return c.words.Text("hotkey.none", "Unassigned");
    const auto scan = MapVirtualKeyW(key, MAPVK_VK_TO_VSC_EX);
    const auto parameter = static_cast<LONG>(((scan & 0xFFU) << 16U) | ((scan & 0xFF00U) ? (1U << 24U) : 0U));
    wchar_t name[64]{};
    if (GetKeyNameTextW(parameter, name, static_cast<int>(std::size(name))) > 0) {
        const int size = WideCharToMultiByte(CP_UTF8, 0, name, -1, nullptr, 0, nullptr, nullptr);
        if (size > 1) {
            std::string result(static_cast<std::size_t>(size), '\0');
            WideCharToMultiByte(CP_UTF8, 0, name, -1, result.data(), size, nullptr, nullptr);
            result.pop_back();
            return result;
        }
    }
    const std::string keyText = std::to_string(key);
    const std::array<std::string_view, 1> args{keyText};
    return std::string(c.words.Format("hotkey.key", "Key {0}", args));
}

// The key does what the scan button does.
void CABBIRD_CALL OnScanHotkey(void* raw, CabbirdGenerationHandleV1 handle,
                               const CabbirdInputSnapshotV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto bound = c.scanHotkey.load(std::memory_order_acquire);
        if (handle.id == 0 || handle.id != bound.id || handle.generation != bound.generation) return;
        // A scan that is running is not started again: the button is greyed
        // out while it runs, and the key behaves the same way.
        const auto model = c.model.load();
        const bool busy = model && (model->phase == Phase::Binding || model->phase == Phase::Catalogue ||
            model->phase == Phase::Scanning);
        if (c.core && c.core->log) {
            const std::string detail = std::string("RarityScanFast: the scan key fired") +
                (busy ? ", a scan is running" : "");
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        if (busy) return;
        c.command.store(Command::Scan);
    } catch (...) {}
}

// Bind the key that starts a scan. Zero releases the key.
CabbirdStatusV1 BindScanHotkey(Context& c, std::uint32_t vk) {
    CabbirdGenerationHandleV1 next{};
    if (vk != 0) {
        const std::string id = "rarity-scan-fast.scan." + std::to_string(vk);
        CabbirdHotkeySpecV1 spec{sizeof(spec)};
        spec.id = StringView(id);
        spec.virtual_key = vk;
        // The key must work while the window is open: the keyword box of the
        // window holds the keyboard, and a scan that only works with the
        // window closed is no shortcut.
        spec.flags = CABBIRD_HOTKEY_V1_ALLOW_EXTRA_MODIFIERS | CABBIRD_HOTKEY_V1_ALLOW_WHILE_UI_CAPTURED;
        const auto status = c.input->register_hotkey(c.input->user, &spec, OnScanHotkey, &c, &next);
        if (!Succeeded(status)) return status;
    }
    const auto previous = c.scanHotkey.load(std::memory_order_acquire);
    if (previous.id != 0) {
        const auto status = c.input->release_hotkey(c.input->user, previous);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
            if (next.id != 0) static_cast<void>(c.input->release_hotkey(c.input->user, next));
            return status;
        }
    }
    c.scanHotkey.store(next, std::memory_order_release);
    return Ok();
}

// The window waits for the key that starts a scan.
//
// The keys that were already down when the capture began are remembered, so
// the key the player held down to click the button is not taken for it.
void PollScanKeyCapture(Context& c) {
    if (!c.capturingScanKey || !c.input) return;
    const auto frame = c.ui->frame_state ? c.ui->frame_state(c.ui->user) : 0U;
    if (c.ui->frame_state && !(frame & CABBIRD_UI_FRAME_V1_WINDOW_FOCUSED)) {
        c.capturingScanKey = false;
        // The window is in the Render domain, so the notice is left for the
        // game domain, which writes the log.
        if (!c.captureNoticeLogged) {
            c.captureNoticeLogged = true;
            c.captureNotice_.store(std::make_shared<const std::string>(
                "the scan key capture was cancelled, the window is not focused"),
                std::memory_order_release);
        }
        return;
    }
    CabbirdInputSnapshotV1 snap{sizeof(snap)};
    if (!Succeeded(c.input->snapshot(c.input->user, &snap))) return;

    for (std::uint32_t vk = VK_BACK; vk <= 255U; ++vk) {
        if (vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU ||
            !KeyDown(snap, vk) || KeyDown(c.captureInput, vk)) {
            continue;
        }
        c.capturingScanKey = false;
        if (vk == VK_ESCAPE) break;
        // Backspace clears the key, any other key takes its place.
        const std::uint32_t nextKey = (vk == VK_BACK) ? 0U : vk;
        c.hotkeyError = !Succeeded(BindScanHotkey(c, nextKey));
        if (!c.hotkeyError) c.uiSettings.scanKey = nextKey;
        // The log is written by the game domain, for the window is in the
        // Render domain.
        c.captureNotice_.store(std::make_shared<const std::string>(
            c.hotkeyError ? std::string("the scan key is not bound")
                : std::string("the scan key is now ") +
                    FormatVirtualKey(c, c.uiSettings.scanKey)),
            std::memory_order_release);
        break;
    }
    c.captureInput = snap;
}

// The button next to the scan button that takes the key.
void DrawScanKeyButton(Context& c) {
    const bool capturing = c.capturingScanKey;
    // The word of the button is kept by the window, for the window must not
    // make a word of its own every frame.
    const std::string* label = nullptr;
    std::string keyName;
    std::array<std::string_view, 1> args{};
    if (capturing) {
        label = &c.words.Format("hotkey.capture", "Press a key...", {}, "###rarity-scan.scan-key");
    } else {
        keyName = FormatVirtualKey(c, c.uiSettings.scanKey);
        args[0] = keyName;
        label = &c.words.Format("hotkey.scan", "Scan key: {0}", args, "###rarity-scan.scan-key");
    }
    if (c.ui->button(c.ui->user, StringView(*label), 0.f, 0.f)) {
        if (capturing) {
            c.capturingScanKey = false;
            return;
        }
        CabbirdInputSnapshotV1 snap{sizeof(snap)};
        const auto status = c.input->snapshot(c.input->user, &snap);
        if (Succeeded(status)) {
            c.captureInput = snap;
            c.capturingScanKey = true;
            c.hotkeyError = false;
            c.captureNoticeLogged = false;
        } else {
            // The log is written by the game domain, for the window is in the
            // Render domain.
            c.captureNotice_.store(std::make_shared<const std::string>(
                "the input of the game could not be read, the scan key is not set"),
                std::memory_order_release);
        }
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (!c.window.id || !Succeeded(c.windows->state(c.windows->user, c.window, &state)) || !state.open) {
            c.capturingScanKey = false;
            return;
        }
        int visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End { Context& c; ~End() { c.windows->end(c.windows->user, c.window); } } end{c};
        if (!visible) {
            c.capturingScanKey = false;
            return;
        }

        PollScanKeyCapture(c);

        const auto model = c.model.load();
        const bool busy = (model && (model->phase == Phase::Binding || model->phase == Phase::Catalogue ||
            model->phase == Phase::Scanning)) || c.sweepRunning_.load() ||
            c.sweepStartRequested_.load() || c.sweepStopRequested_.load();

        c.ui->text(c.ui->user, StringView(c.words.Text("settings.keywords_label", "Rarity keywords")));
        c.ui->input_text(c.ui->user, StringView(c.words.Text("settings.keywords", "Keywords")),
            c.keywordBuffer.data(), c.keywordBuffer.size(), 0);
        if (std::string(c.keywordBuffer.data()) != c.uiSettings.keywords)
            c.uiSettings.keywords = c.keywordBuffer.data();
        c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.collectibles", "Also scan the collectible catalogue (slow, off by default)")), &c.uiSettings.collectibles);

        c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.show_taken", "Also show the pets that were already taken")), &c.uiSettings.showTaken);
        // The game has several big maps. They share one set of coordinates,
        // so a pet of another map can be walked to as well.
        c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.current_map", "Only the pets of this map")), &c.uiSettings.currentMapOnly);
        c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.other_maps", "Also show the pets of the other maps")), &c.uiSettings.showOtherMaps);
        // The pets the player does not have yet are the ones to look for.
        c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.prefer_unowned", "Show the pets that are not in the collection first")), &c.uiSettings.preferUnowned);

        if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("action.scan", "Scan")), 0, 0, !busy))
            c.command.store(Command::Scan);
        // The key that starts a scan sits right next to the scan button. A host
        // without the input service has no hotkeys, so the button is not drawn.
        if (c.input) {
            if (c.ui->same_line) c.ui->same_line(c.ui->user, 0.f, 8.f);
            DrawScanKeyButton(c);
        }
        if (c.capturingScanKey) {
            c.ui->text(c.ui->user, StringView(c.words.Text("hotkey.hint", "Backspace clears; Esc cancels.")));
        }

        // A scan that is running says so through the scan button, which is
        // switched off until it is over. The numbers of the scan are written
        // to the log when the scan is done; the window only says what the
        // player has to act on.
        if (model || c.sweepRunning_.load() || c.sweepStartRequested_.load() ||
            c.sweepStopRequested_.load()) {
            if (model && model->phase == Phase::Unavailable) {
                // The scan cannot run. The reason is said here, for the
                // player is the one who has to deal with it (a profile that
                // does not fit the game, a game build that is not supported).
                const std::string_view reason[]{model->failure};
                c.ui->text(c.ui->user, StringView(c.words.Format("state.unavailable",
                    "The scan cannot run: {0}", reason)));
            }
            if (model && model->phase == Phase::Ready) {
                // The state of the catch that is being made, or of the one
                // that was made last. It is a snapshot of the Game domain:
                // the window does not take a lock to read it.
                if (model->catchStage == "done") {
                    const std::string_view caught[]{model->catchName};
                    c.ui->text(c.ui->user, StringView(c.words.Format("status.caught",
                        "Recently caught: {0}", caught)));
                } else if (model->catchStage == "failed") {
                    // The bag of the pets is full: that is not a fault
                    // of the catch, and the player has to make room
                    // before another one is caught.
                    if (model->catchError.find("PetBagFull") != std::string::npos) {
                        c.ui->text(c.ui->user, StringView(c.words.Text("status.bag_full", "The pet bag is full: make room before catching more")));
                    } else {
                        // The reason is a diagnostic string and stays in the
                        // log; the window only says that the catch failed.
                        c.ui->text(c.ui->user, StringView(c.words.Text("status.catchfailed", "The catch failed")));
                    }
                } else if (model->catchStage != "idle" && model->catchStage != "travelling") {
                    c.ui->text(c.ui->user, StringView(c.words.Text("status.catching", "The catch is being made")));
                }
            }
        }
        // Keep the summary row present during internal sweep scans, when the
        // published model temporarily has no Ready phase.
        const auto summary = model ? model : c.model.load();
        const std::uint32_t totalCount = summary ? summary->rareTotal : 0;
        const std::uint32_t takenCount = summary ? summary->rareTaken : 0;
        const std::string total = std::to_string(totalCount),
            taken = std::to_string(takenCount),
            left = std::to_string(totalCount - std::min(totalCount, takenCount));
        const std::string_view rareArgs[]{total, left, taken};
        c.ui->text(c.ui->user, StringView(c.words.Format("state.rare",
            "rare pets: {0} in total, {1} still there, {2} taken", rareArgs)));

        if (model && !model->categories.empty()) {
            // The rarity categories, the way the collectible plugin shows its
            // own: a checkbox per category with its count.
            c.ui->text(c.ui->user, StringView(c.words.Text("settings.rarity_categories", "Rarity categories (all selected by default)")));
            for (const auto& row : model->categories) {
                const bool all = c.uiSettings.categories.empty();
                const bool on = all || std::find(c.uiSettings.categories.begin(), c.uiSettings.categories.end(), row.id) !=
                    c.uiSettings.categories.end();
                int checked = on ? 1 : 0;
                c.ui->checkbox(c.ui->user, StringView(row.text), &checked);
                if ((checked != 0) == on) continue;
                // Leaving "all" makes the set explicit, so one category can be switched off.
                if (all)
                    for (const auto& other : model->categories) c.uiSettings.categories.push_back(other.id);
                auto& ids = c.uiSettings.categories;
                if (checked != 0) {
                    if (std::find(ids.begin(), ids.end(), row.id) == ids.end()) ids.push_back(row.id);
                } else {
                    ids.erase(std::remove(ids.begin(), ids.end(), row.id), ids.end());
                }
            }
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("settings.categories_all", "Select all")),
                    0, 0, !c.uiSettings.categories.empty()))
                c.uiSettings.categories.clear();
        }

        // The name search. It runs over the pets' own names, so typing part of
        // a name lists every pet that carries it.
        c.ui->text(c.ui->user, StringView(c.words.Text("settings.name_filter", "Search by pet name (Chinese works, leave empty for every pet)")));
        c.ui->input_text(c.ui->user, StringView(c.words.Text("settings.name_filter_short", "Name")),
            c.nameBuffer.data(), c.nameBuffer.size(), 0);
        if (std::string(c.nameBuffer.data()) != c.uiSettings.nameFilter)
            c.uiSettings.nameFilter = c.nameBuffer.data();

        // The names of the map as a list of buttons. The overlay does not
        // always take Chinese input, so the name can be picked instead of
        // typed. Clicking a name searches for it; clicking it again clears it.
        if (model && !model->names.empty()) {
            c.ui->text(c.ui->user, StringView(c.words.Text("settings.name_picker", "Pet names (click one to search for it)")));
            // The list follows the search: with a name in the box only the
            // names that carry it are listed, so the list stays short.
            const auto& filter = c.uiSettings.nameFilter;
            constexpr std::size_t kNameColumns = 4;
            constexpr float kNameBoxHeight = 180.0f;
            std::size_t shown = 0;
            // The names sit in a box of their own, so the panel does not grow
            // with them and the list can be scrolled through. A child is
            // always closed, even when it does not open: the host checks the
            // balance of its own stack.
            const bool opened = c.ui->begin_child(c.ui->user, StringView("rarity-scan-names"),
                0.0f, kNameBoxHeight, CABBIRD_UI_CHILD_V1_NONE);
            if (opened) {
                if (c.ui->begin_table(c.ui->user, StringView("rarity-scan-names-grid"),
                        static_cast<int>(kNameColumns), CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                    std::size_t column = 0;
                    for (const auto& row : model->names) {
                        if (!filter.empty() && !NameMatches(filter, row.label)) continue;
                        if (column == 0) c.ui->table_next_row(c.ui->user);
                        column = (column + 1) % kNameColumns;
                        c.ui->table_next_column(c.ui->user);
                        // The label carries the count, so a pet the map holds
                        // only once still stands out.
                        const bool active = filter == row.label;
                        if (c.ui->button_enabled(c.ui->user, StringView(row.text), 0, 0, true)) {
                            if (active) {
                                c.uiSettings.nameFilter.clear();
                                c.nameBuffer[0] = '\0';
                            } else {
                                c.uiSettings.nameFilter = row.label;
                                std::snprintf(c.nameBuffer.data(), c.nameBuffer.size(), "%s", row.label.c_str());
                            }
                            c.publishRequested.store(true);
                        }
                        ++shown;
                    }
                    c.ui->end_table(c.ui->user);
                }
            }
            c.ui->end_child(c.ui->user);
            if (!filter.empty()) {
                if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("settings.name_clear", "Clear the name search")), 0, 0, true)) {
                    c.uiSettings.nameFilter.clear();
                    c.nameBuffer[0] = '\0';
                    c.publishRequested.store(true);
                }
            }
        }

        if (model && !model->areas.empty()) {
            // The automatic sweep walks the map on its own.
            const bool sweeping = c.sweepRunning_.load();
            // The walk can be after the groups the map has not been read at
            // yet. It is shorter than the whole map, for the groups that
            // are read are known already.
            // The map can be read in place, without moving the player.
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("action.prescan", "Scan the whole map in place")), 0, 0, !sweeping)) {
                c.prescanOnlyRequested_.store(true);
                c.sweepStartRequested_.store(true);
            }
            c.ui->checkbox(c.ui->user, StringView(c.words.Text("settings.prescan",
                "Scan in place before sweeping the whole map")), &c.uiSettings.prescan);
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("action.sweep_night", "Sweep the night pets of the whole map")), 0, 0, !sweeping)) {
                c.sweepNightRequested_.store(true);
                c.sweepStartRequested_.store(true);
            }
            // The record of the map can be emptied, so that the map is read
            // again from the beginning. The places of the pets do not change
            // from one day to the next, so the record is emptied only when it
            // is wrong.
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("action.clear_map", "Empty the record of the map")), 0, 0, !sweeping)) {
                c.clearMap_.store(true);
            }
            const auto& sweepLabel = sweeping
                ? c.words.Text("action.sweep_stop", "Stop the sweep")
                : c.words.Text("action.sweep_start", "Sweep the whole map of pets");
            if (c.ui->button_enabled(c.ui->user, StringView(sweepLabel), 0, 0, true)) {
                if (sweeping) {
                    // The places of the walk belong to the game thread, so the
                    // window only asks for the end of the sweep.
                    c.sweepStopRequested_.store(true);
                    // The player is put back where the sweep found it.
                    c.sweepGoBack_ = true;
                } else {
                    // The reading of the game happens in the game's own
                    // thread, so the window only asks for it.
                    c.sweepStartRequested_ = true;
                }
            }
            if (c.prescanRunning_.load()) {
                const std::string done = std::to_string(c.prescanDone_.load()),
                    count = std::to_string(c.prescanTotal_.load());
                const std::string_view prescanArgs[]{done, count};
                c.ui->text(c.ui->user, StringView(c.words.Format("state.prescan",
                    "Scanning in place: {0}/{1} areas", prescanArgs)));
            } else if (sweeping) {
                const std::string done = std::to_string(c.sweepIndex_.load(std::memory_order_acquire)),
                    count = std::to_string(c.sweepTotal_.load());
                const std::string_view sweepArgs[]{done, count};
                c.ui->text(c.ui->user, StringView(c.words.Format("state.sweep",
                    "sweeping: {0}/{1} areas", sweepArgs)));
            }
        }

        // The table is drawn whenever there is a scan to draw: a filter that
        // hides every row must still say so, and the categories above it are
        // the way back to the whole list.
        if (model && (!model->targets.empty() || !model->categories.empty())) {
            // The list shows the targets of the selected categories only.
            std::vector<const Target*> view;
            // The room for every row is taken at once, for the list is made
            // every frame and the window must not grow it again and again.
            view.reserve(model->targets.size());
            for (const auto& target : model->targets) {
                // The rarity of the individual is the server's own word, and it
                // knows only the ones near the player.
                const bool rareOk = RarityEnabled(c.uiSettings, target.specialType);
                if (rareOk) view.push_back(&target);
            }
            constexpr std::size_t kRowsPerPage = 10;
            if (view.empty()) {
                c.ui->text(c.ui->user, StringView(c.words.Text("table.filtered_empty", "No target in the selected categories")));
            }
            // The table is drawn even when no row is left: the titles of the
            // columns open the lists of their values, so they are the way back
            // to a wider list, and a table that disappears takes them away.
            {
            const std::size_t pages = std::max<std::size_t>(1,
                (view.size() + kRowsPerPage - 1) / kRowsPerPage);
            const auto page = std::min<std::size_t>(c.uiSettings.page, pages - 1);
            c.uiSettings.page = static_cast<std::uint32_t>(page);
            const std::string pageNumber = std::to_string(page + 1), pageCount = std::to_string(pages);
            const std::string_view pageArgs[]{pageNumber, pageCount};
            c.ui->text(c.ui->user, StringView(c.words.Format("table.page", "Page {0}/{1}", pageArgs)));
            if (c.ui->begin_table(c.ui->user, StringView("rarity-scan-results"), 10, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
                const auto cell = [&](std::string_view text) {
                    c.ui->table_next_column(c.ui->user);
                    if (c.ui->text_wrapped) c.ui->text_wrapped(c.ui->user, StringView(text));
                    else c.ui->text(c.ui->user, StringView(text));
                };
                // A column that can be cut down has a button for its title:
                // the button opens the list of the values of the column.
                const auto filterCell = [&](std::string_view key, std::string_view fallback,
                                            const char* popup) {
                    c.ui->table_next_column(c.ui->user);
                    const auto& shown = c.words.Format(key, fallback, {}, "  v");
                    if (c.ui->button_enabled(c.ui->user, StringView(shown), 0, 0, true))
                        c.filterWanted_ = popup;
                };
                c.ui->table_next_row(c.ui->user);
                filterCell("table.kind", "Category", "filter.kind");
                cell(c.words.Text("table.name", "Name"));
                filterCell("table.caught", "Caught", "filter.progress");
                cell(c.words.Text("table.id", "Map ID")); cell(c.words.Text("table.position", "World coordinates"));
                filterCell("table.completion", "Completion", "filter.state");
                filterCell("table.source", "Source", "filter.source");
                filterCell("table.map", "Map", "filter.map");
                cell(c.words.Text("table.action", "Action"));
                cell(c.words.Text("action.catch", "Catch"));
                const auto first = page * kRowsPerPage;
                for (std::size_t index = first; index < std::min(view.size(), first + kRowsPerPage); ++index) {
                    const auto& target = *view[index];
                    c.ui->table_next_row(c.ui->user);
                    cell(target.category);
                    // The name of the pet, with the number of the codex in
                    // front of it. A row whose pet has neither shows no name:
                    // the ids of the object are in the log and not in the list.
                    cell(target.name);
                    // How many of the kind of this pet the player has, and
                    // how many of them give experience.
                    if (target.caught >= 0) {
                        const auto count = std::min(target.caught, target.caughtLimit);
                        cell(std::to_string(count) + "/" + std::to_string(target.caughtLimit));
                    } else {
                        cell(std::string());
                    }
                    cell(std::to_string(target.mapId)); cell(target.positionText);
                    cell(target.completion);
                    cell(SourceLabel(c, target.kind));
                    // The map the pet stands in. The maps share one set of
                    // coordinates, so a pet of another map can be walked to
                    // as well: the game loads the area that is there.
                    // The map the player is in comes from the snapshot of the
                    // Game domain; the window does not read the field itself.
                    const auto hereWorld = model ? model->worldId : 0;
                    const bool here = !hereWorld || !target.worldId || target.worldId == hereWorld;
                    if (here) {
                        const auto name = WorldName(c, hereWorld);
                        cell(name.empty() ? c.words.Text("table.map_here", "Here") : name);
                    } else {
                        const auto name = WorldName(c, target.worldId);
                        cell(name.empty() ? std::to_string(target.worldId) : name);
                    }
                    c.ui->table_next_column(c.ui->user);
                    // Only the pets of the map the player is in can be walked
                    // to: the game keeps one map loaded at a time.
                    //
                    // The word of the button is the one of the row that is
                    // drawn, and it is made again when another row takes the
                    // place of this one.
                    const auto slot = index - first;
                    auto& teleportWord = c.teleportWords_[slot];
                    if (teleportWord.id != target.mapId) {
                        teleportWord.id = target.mapId;
                        teleportWord.text = c.words.Text("action.teleport", "Teleport") +
                            "##teleport" + std::to_string(target.mapId);
                    }
                    if (c.ui->button_enabled(c.ui->user, StringView(teleportWord.text), 0, 0, here)) {
                        c.manualRequest_.store(
                            std::make_shared<const PendingRow>(PendingFromTarget(target)),
                            std::memory_order_release);
                    }
                    // The catch of the pet of this row.  The player is sent
                    // to it and the pet that stands there is caught.  It has a
                    // column of its own, for a cell of a table holds one
                    // button only.
                    c.ui->table_next_column(c.ui->user);
                    auto& catchWord = c.catchWords_[slot];
                    if (catchWord.id != target.mapId) {
                        catchWord.id = target.mapId;
                        catchWord.text = c.words.Text("action.catch", "Catch") +
                            "##catch" + std::to_string(target.mapId);
                    }
                    if (c.ui->button_enabled(c.ui->user, StringView(catchWord.text), 0, 0, here)) {
                        c.catchRequest_.store(
                            std::make_shared<const PendingRow>(PendingFromTarget(target)),
                            std::memory_order_release);
                    }
                }
                c.ui->end_table(c.ui->user);
            }
            // The filters of the columns, each a list of the values of its
            // column with a box for every one of them.
            //
            // The popup is opened here and not in the table: a popup belongs
            // to the window it is opened in, and the table is a scope of its
            // own inside that window.
            if (!c.filterWanted_.empty()) {
                c.ui->open_popup(c.ui->user, StringView(c.filterWanted_));
                c.filterWanted_.clear();
            }
            {
                c.filterKinds_.clear();
                for (const auto& row : model->categories) c.filterKinds_.push_back(row.id);
                FilterPopup(c, "filter.kind", c.words.Text("table.kind", "Category"), c.filterKinds_,
                    c.uiSettings.categories, [&](std::int32_t value) {
                        for (const auto& row : model->categories) {
                            if (row.id == value) return row.label;
                        }
                        return std::to_string(value);
                    });
            }
            {
                FilterPopup(c, "filter.progress", c.words.Text("table.caught", "Caught"), c.filterProgress_,
                    c.uiSettings.progress, [&](std::int32_t value) {
                        switch (value) {
                            case 0: return std::string(c.words.Text("filter.progress_none", "Never caught"));
                            case 1: return std::string(c.words.Text("filter.progress_open", "Still gives experience"));
                            default: return std::string(c.words.Text("filter.progress_done", "Done"));
                        }
                    });
            }
            FilterPopup(c, "filter.state", c.words.Text("table.completion", "Completion"),
                model->states, c.uiSettings.states,
                [](const std::string& value) { return value; });
            FilterPopup(c, "filter.source", c.words.Text("table.source", "Source"),
                model->sources, c.uiSettings.sources,
                [&c](const std::string& value) { return std::string(SourceLabel(c, value)); });
            {
                c.filterWorlds_.clear();
                for (const auto worldId : model->worldIds) {
                    if (worldId) c.filterWorlds_.push_back(worldId);
                }
                FilterPopup(c, "filter.map", c.words.Text("table.map", "Map"), c.filterWorlds_,
                    c.uiSettings.maps, [&c](std::int32_t value) {
                        // The name of the map is kept by the window, and the
                        // list of the maps is a short one that is drawn only
                        // while the list is open.
                        const auto name = WorldName(c, value);
                        return name.empty() ? std::to_string(value) : std::string(name);
                    });
            }
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("table.previous", "Previous page")), 0, 0, page > 0))
                c.uiSettings.page = static_cast<std::uint32_t>(page - 1);
            if (c.ui->button_enabled(c.ui->user, StringView(c.words.Text("table.next", "Next page")), 0, 0, page + 1 < pages))
                c.uiSettings.page = static_cast<std::uint32_t>(page + 1);
            }
        }
        // The settings the player has changed are given to the host, so they
        // are still there the next time the game is started.
        if (!(c.saved_ == c.uiSettings)) {
            c.saved_ = c.uiSettings;
            static_cast<void>(c.saves.Queue(Json(c.uiSettings).dump()));
            // A setting the list is cut by changes the list, so it is built
            // again now and not at the next walk over the map.
            c.publishRequested.store(true);
        }
        // The Game domain reads this immutable snapshot; the window keeps
        // editing its own copy and never shares the mutable Settings object.
        if (!(c.uiPublishedSettings == c.uiSettings)) {
            c.uiPublishedSettings = c.uiSettings;
            c.options.store(std::make_shared<const Settings>(c.uiSettings), std::memory_order_release);
            c.collectiblesOn_.store(c.uiSettings.collectibles != 0);
            c.publishRequested.store(true);
        }
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Plugin lifecycle
// ---------------------------------------------------------------------------

CabbirdStatusV1 CABBIRD_CALL StopCaptureRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.catchSession_.Owned()) {
            if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
            rarityscan::petcatch::Runtime runtime(*api, &c.catchMetadata_);
            if (!c.catchSession_.Stop(runtime)) {
                if (c.core && c.core->log) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    StringView("RarityScan stop: native capture still awaits a reply, refund or settlement"));
                return Status(CABBIRD_STATUS_V1_FAILED);
            }
        }
        c.catchRequest_.store(nullptr);
        c.catchDeadline_.store(0);
        c.catchPollUntil_.store(0);
        c.catchTravelPending_.store(false);
        c.catchLiveUuid_ = 0;
        c.catchEntityId_.store(0);
        c.catchAsked_.store(false);
        return Ok();
    } catch (const std::exception& error) {
        if (c.core && c.core->log) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("RarityScan native cleanup: " + std::string(error.what())));
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// The stop cleanup of the Game domain: the catch, and the prescan hook with
// the real position report it owes.
CabbirdStatusV1 CABBIRD_CALL StopRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    auto status = StopCaptureRuntime(raw, api);
    if (c.prescan_ && !c.prescan_->Stopped()) {
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const Runtime runtime(*api);
        const auto prescan = c.prescan_->Cleanup(runtime);
        if (!Succeeded(prescan)) status = prescan;
    }
    return status;
}

CabbirdStatusV1 CABBIRD_CALL CleanupCapture(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    return c.catchSession_.Owned() || (c.prescan_ && !c.prescan_->Stopped())
        ? c.il2cpp->with_runtime_v2(c.il2cpp->user, StopRuntime, &c)
        : StopCaptureRuntime(&c, nullptr);
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** out) noexcept {
    if (!host || !out) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *out = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Host(host).Query<CabbirdCoreServiceV1>(CABBIRD_CORE_SERVICE_V1_ID).get();
        // The state directory is optional: without it the plugin falls back to
        // the directory next to the host's own files.
        c->state = Host(host).Query<CabbirdPluginStateServiceV1>(CABBIRD_PLUGIN_STATE_SERVICE_V1_ID).get();
        // The words of the window belong to it.
        c->words.owner = c.get();
        // The host only answers the state directory outside the game and the
        // render callbacks, so it is read here, while the plugin loads.
        if (c->state && c->state->directory) {
            std::vector<char> buffer(4096);
            size_t size = buffer.size();
            const auto status = c->state->directory(c->state->user, buffer.data(), &size);
            if (status.code == CABBIRD_STATUS_V1_OK && size > 0 && size < buffer.size()) {
                std::string text(buffer.data(), size);
                while (!text.empty() && text.back() == '\0') text.pop_back();
                const auto characters = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                    nullptr, 0);
                if (characters > 0) {
                    std::wstring wide(static_cast<std::size_t>(characters), L'\0');
                    MultiByteToWideChar(CP_UTF8, 0, text.c_str(), static_cast<int>(text.size()),
                        wide.data(), characters);
                    while (!wide.empty() && wide.back() == L'\0') wide.pop_back();
                    while (wide.size() > 1 && (wide.back() == L'\\' || wide.back() == L'/')) wide.pop_back();
                    if (!wide.empty()) c->stateDirectory_ = wide + L'\\';
                }
            }
        }
        // The directory the plugin is in. The host only answers it while the
        // plugin loads, so it is read here and kept.
        if (c->core && c->core->plugin_directory) {
            std::vector<char> buffer(4096);
            size_t size = buffer.size();
            const auto status = c->core->plugin_directory(c->core->user, buffer.data(), &size);
            if (status.code == CABBIRD_STATUS_V1_OK && size > 0 && size < buffer.size()) {
                std::string text(buffer.data(), size);
                while (!text.empty() && text.back() == '\0') text.pop_back();
                c->pluginDirectory_ = text;
            }
        }

        c->ui = Host(host).Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        c->windows = Host(host).Query<CabbirdWindowServiceV1>(CABBIRD_WINDOW_SERVICE_V1_ID).get();
        c->config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID).get();
        c->input = Host(host).Query<CabbirdInputServiceV1>(CABBIRD_INPUT_SERVICE_V1_ID).get();
        c->il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2).get();
        c->lifecycle = Host(host).Query<CabbirdGameLifecycleServiceV1>(CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID).get();
        c->player = Host(host).Query<CabbirdUnityPlayerServiceV1>(CABBIRD_UNITY_PLAYER_SERVICE_V1_ID).get();
        c->teleport = Host(host).Query<CabbirdUnityPlayerTeleportServiceV1>(CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID).get();
        c->storage = Host(host).Query<CabbirdStorageServiceV1>(CABBIRD_STORAGE_SERVICE_V1_ID).get();
        c->scheduler = Host(host).Query<CabbirdSchedulerServiceV1>(
            CABBIRD_SCHEDULER_SERVICE_V1_ID, CABBIRD_SCHEDULER_SERVICE_V1_VERSION).get();
        // The layout of the create monster record. It is compatibility data,
        // so it lives in the plugin profile and is read from there. A profile
        // without a usable layout leaves the plugin unavailable, for the
        // record must not be read with a guessed layout.
        {
            const auto profile = cabbird::sdk::LoadProfile(Host(host), "compatibility.profile.json",
                {"ap", "GameAssembly.dll", "il2cpp", "rarity-scan-monster-create-data-v1"});
            c->prescan_ = std::make_unique<rarityscan::prescan::Prescan>(
                Host(host), profile ? &profile.value() : nullptr, profile ? std::string() : profile.error());
            if (profile) {
                try {
                    c->spawnResetHour_ = profile.value().Value("spawnResetHour", 23);
                    c->spawnResetUtcOffsetMinutes_ = profile.value().Value(
                        "spawnResetUtcOffsetMinutes", 840);
                    if (!ReadRecordLayout(profile.value(), c->record))
                        c->recordError_ = "the create monster data layout in the profile does not fit the record";
                } catch (const std::exception& error) {
                    c->recordError_ = error.what();
                }
            } else {
                c->recordError_ = profile.error();
            }
        }
        // The input service is optional: a host without it has no hotkeys, and
        // the plugin works without them. It only loses the scan key.
        if (c->input && (!c->input->snapshot || !c->input->register_hotkey || !c->input->release_hotkey)) {
            c->input = nullptr;
        }
        if (!c->ui || !c->ui->text || !c->ui->input_text || !c->ui->button_enabled || !c->ui->begin_table ||
            !c->ui->table_next_row || !c->ui->table_next_column || !c->ui->end_table ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->state ||
            !c->windows->begin || !c->windows->end ||
            !c->config || !c->config->register_schema || !c->config->read ||
            !c->il2cpp || !c->il2cpp->with_runtime || !c->il2cpp->with_runtime_v2 || !c->il2cpp->release_handles ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup ||
            !c->player || !c->player->snapshot || !c->teleport || !c->teleport->teleport)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        CabbirdGenerationHandleV1 schema{};
        const auto registered = c->config->register_schema(c->config->user, StringView(kConfig), 1,
            {reinterpret_cast<const std::uint8_t*>(kSchema), std::strlen(kSchema)}, &schema);
        if (!Succeeded(registered)) return registered;

        std::size_t size{};
        std::uint32_t version{};
        const auto reading = c->config->read(c->config->user, StringView(kConfig), &version, {}, &size);
        if ((Succeeded(reading) || reading.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) && size && size <= 4096 && version == 1) {
            std::vector<std::uint8_t> bytes(size);
            if (Succeeded(c->config->read(c->config->user, StringView(kConfig), &version, {bytes.data(), bytes.size()}, &size)) &&
                version == 1 && size <= bytes.size()) {
                try {
                    const auto stored = Json::parse(bytes.begin(), bytes.begin() + size);
                    const auto settings = stored.get<Settings>();
                    if (Valid(settings)) c->settings = settings;
                } catch (...) {}
            }
        }
        c->uiSettings = c->settings;
        c->uiPublishedSettings = c->uiSettings;
        c->saved_ = c->uiSettings;
        c->saves.Bind(host, c->config, kConfig, 1);
        // The build that is running. The plugin is not taken out of the game
        // when it is closed, so the stamp is the only way to tell the builds
        // apart.
        if (c->core && c->core->log) {
            const std::string detail = std::string("RarityScanFast: the build ") + RARITYSCAN_BUILD + " is running";
            c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
        }
        // The map that came with the plugin is read here, at the end of the
        // loading: the host answers where the plugin is only after the
        // plugin has taken its place in the host.
        LoadMapData(*c);
        // The record of the map is read here too, and not in the game domain.
        //
        // The record is a large document and reading it takes a moment.  The
        // game domain is the thread of the game itself, and a pause of a
        // second there is a pause of the game: a player who starts the game
        // with this plugin would see it hang for a moment.  The record needs
        // nothing of the game, so it is read here, while the plugin loads.
        LoadKnown(*c);
        c->options.store(std::make_shared<Settings>(c->settings));
        std::snprintf(c->keywordBuffer.data(), c->keywordBuffer.size(), "%s", c->settings.keywords.c_str());
        // The name search is shown in its own box, so the box starts with the
        // name that was stored. Without this the box would be empty while the
        // list is still filtered, and the first frame would clear the filter.
        std::snprintf(c->nameBuffer.data(), c->nameBuffer.size(), "%s", c->settings.nameFilter.c_str());
        c->keywords_ = SplitKeywords(c->settings.keywords);
        c->keywordsText_ = c->settings.keywords;
        Publish(*c);
        const auto cleanup = c->lifecycle->register_stop_cleanup(
            c->lifecycle->user, CleanupCapture, c.get(), &c->catchCleanup);
        if (!Succeeded(cleanup)) return cleanup;
        *out = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Rarity Scan Fast");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("rarity-scan-fast");
        spec.title = StringView(title);
        spec.initial_width = 860;
        spec.initial_height = 480;
        spec.minimum_width = 100;
        spec.minimum_height = 100;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        // The key that starts a scan is bound while the plugin runs, so it
        // works while the window is closed.
        if (c.input && !Succeeded(BindScanHotkey(c, c.uiSettings.scanKey)) && c.core && c.core->log) {
            const std::string detail = "RarityScanFast: the scan key could not be bound";
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
        }
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        auto stopStatus = Ok();
        if (c.catchSession_.Owned()) stopStatus = Status(CABBIRD_STATUS_V1_FAILED);
        // The host runs the Game cleanup first; a hook still held after it
        // keeps the context quarantined rather than unloaded under the hook.
        if (c.prescan_ && !c.prescan_->Stopped()) stopStatus = Status(CABBIRD_STATUS_V1_FAILED);
        if (c.catchCleanup.id) {
            const auto cleanup = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.catchCleanup);
            if (!Succeeded(cleanup) && cleanup.code != CABBIRD_STATUS_V1_NOT_FOUND)
                stopStatus = Status(cleanup.code);
            else c.catchCleanup = {};
        }
        c.command.store(Command::None);
        c.phase_ = Phase::Stopped;
        c.capturingScanKey = false;
        // The walk and the catch must not go on with the plugin stopped: the
        // handles of the catalogue are let go, and a catch that is still in
        // the air is forgotten.
        c.recheckPending_ = false;
        c.recheckWait_ = 0;
        c.sweepStep_ = false;
        c.sweep_ = Sweep::Idle;
        c.sweepRunning_.store(false);
        c.prescanRunning_.store(false);
        c.prescanOnlyRequested_.store(false);
        c.sweepPoints_.clear();
        c.sweepIndex_.store(0, std::memory_order_release);
        c.sweepHasOrigin_ = false;
        c.sweepGoBack_.store(false);
        {
            std::scoped_lock lock(c.catchLock_);
            c.catchStage_ = "idle";
            c.catchError_.clear();
        }
        c.catchDeadline_.store(0);
        c.catchPollUntil_.store(0);
        c.catchEarliest_.store(0);
        c.catchAsked_.store(false);
        c.catchTravelPending_.store(false);
        c.catchRequest_.store(nullptr);
        c.manualRequest_.store(nullptr);
        if (!c.catchSession_.Owned()) { c.catchLiveUuid_ = 0; c.catchEntityId_.store(0); }
        // Stop has no borrowed runtime table. Release through the host and
        // retain each failed handle so the quarantined context still owns it.
        try {
            const CabbirdStatusV1 released[]{c.catalog.ReleaseHandles(c.il2cpp),
                c.petStore_.Release(c.il2cpp), c.mapManager_.Release(c.il2cpp)};
            for (const auto& status : released) {
                if (!Succeeded(status)) {
                    stopStatus = Status(status.code);
                    if (c.core && c.core->log) {
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            StringView("RarityScan stop: GC handle release failed"));
                    }
                }
            }
        } catch (...) {
            stopStatus = Status(CABBIRD_STATUS_V1_FAILED);
        }
        try {
            std::scoped_lock ioLock(c.cacheIoLock_);
            std::string document;
            {
                std::scoped_lock lock(c.cacheLock_);
                document = std::move(c.cachePending_);
                c.cachePending_.clear();
                c.cacheWriteScheduled_ = false;
            }
            if (!document.empty() && c.storage && c.storage->write_atomic) {
                static_cast<void>(c.storage->write_atomic(c.storage->user,
                    StringView("rarity-scan-cache.json"),
                    {reinterpret_cast<const std::uint8_t*>(document.data()), document.size()}));
            }
        } catch (...) {
        }
        // The record is written while the plugin runs, not here: a task of the
        // worker domain asked for during the stop may never be answered, and
        // the stop must not wait for it.
        //
        // Complete the independent cleanup steps even if a GC release failed;
        // returning that failure keeps the context and its remaining ownership.
        try {
            const auto hotkey = c.scanHotkey.load(std::memory_order_acquire);
            if (c.input && hotkey.id != 0) {
                const auto released = c.input->release_hotkey(c.input->user, hotkey);
                if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND)
                    c.scanHotkey.store({}, std::memory_order_release);
                else stopStatus = Status(released.code);
            }
        } catch (...) {
            if (c.core && c.core->log) {
                const std::string detail = "RarityScan stop: the hotkey could not be released";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        try {
            if (!c.saves.Flush() && c.core && c.core->log) {
                const std::string detail = "RarityScan stop: settings flush refused";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        } catch (...) {
            if (c.core && c.core->log) {
                const std::string detail = "RarityScan stop: the settings could not be flushed";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        try {
            if (c.window.id) {
                const auto status = c.windows->release_window(c.windows->user, c.window);
                if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND && status.code != CABBIRD_STATUS_V1_UNAVAILABLE) {
                    // A teardown race, not a leak: the host revokes the window anyway.
                }
                c.window = {};
            }
        } catch (...) {
            c.window = {};
            if (c.core && c.core->log) {
                const std::string detail = "RarityScan stop: the window could not be released";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        return stopStatus;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}

bool RefreshCacheDay(Context& c) {
    const auto today = SpawnDay(c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_);
    bool changed{};
    {
        std::scoped_lock lock(c.cacheDayMutex_);
        changed = !c.cacheDay_.empty() && c.cacheDay_ != today;
        c.cacheDay_ = today;
    }
    if (!changed) return false;
    for (auto& [key, members] : c.groupMembers_) for (auto& member : members) {
        member.rarity = 0; member.colorfulId = 0; member.caught = false;
    }
    for (auto& [key, target] : c.known_) {
        target.specialType = target.specialValue = target.colorfulId = 0;
        target.rarity = RarityLabel(c.text, 0);
        target.category = target.rarity;
        target.completion = c.text.Text("state.unknown", "Unknown");
    }
    c.groupRares_.clear(); c.visitedGroups_.clear(); c.takenIds_.clear();
    c.liveGroupIds_.clear(); c.caughtGroupIds_.clear(); c.groupRareCount_ = 0;
    c.objectCompletion_.clear(); c.emptyUntil_.clear();
    c.wholeMapRolled_.clear(); c.wholeMapRolls_.clear(); c.sweepRolled_.clear();
    c.targets_.clear(); c.nodeTargets_.clear(); c.groupTargets_.clear();
    c.liveTargets_.clear(); c.aliveTargets_.clear();
    c.liveFound_.clear();
    c.alive_.clear();
    c.aliveRead_ = false;
    c.aliveTotal_ = c.aliveRare_ = c.aliveCount_ = c.aliveCatchable_ = 0;
    c.aliveMaxDistance_ = c.alivePetDistance_ = 0.0;
    c.alivePetsNear20_ = c.alivePetsNear35_ = c.alivePetsNear50_ = c.alivePetsUnder100_ = 0;
    c.aliveSummary_.clear(); c.aliveRareSummary_.clear();
    c.lastAliveRead_ = {};
    c.liveScanned_ = false;
    c.wholeMapIndex_ = 0; c.wholeMapDone_ = false;
    c.publishRequested.store(true);
    return true;
}

// The player service samples the player on a Game tick only while it is asked
// for: a snapshot not asked for in the last 250 ms answers "not valid" and
// samples on the next tick. Asking on every tick of work that reads the player
// keeps the sample current when that work reads it.
bool SamplePlayer(Context& c, CabbirdUnityPlayerSnapshotV1& player) {
    player = {sizeof(player)};
    return c.player && c.player->snapshot &&
        Succeeded(c.player->snapshot(c.player->user, &player)) &&
        (player.flags & CABBIRD_UNITY_PLAYER_V1_VALID);
}

// The ticks a sweep start waits for the player position it returns to.
constexpr std::uint32_t kSweepOriginWaitTicks = 30;

// The ticks a teleport waits for the host's player sample (NOT_FOUND).
constexpr std::uint32_t kTeleportSampleWaitTicks = 30;

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (RefreshCacheDay(c)) SaveKnown(c);
        // The settings are an immutable snapshot made by the window in the
        // Render domain. The Game domain only reads that snapshot.
        const auto options = c.options.load(std::memory_order_acquire);
        const Settings& settings = options ? *options : c.settings;
        if (settings.keywords != c.keywordsText_) {
            c.keywordsText_ = settings.keywords;
            c.keywords_ = SplitKeywords(settings.keywords);
        }
        c.collectiblesOn_.store(settings.collectibles != 0);
        if (c.command.load() == Command::Scan || c.phase_ == Phase::Binding ||
            c.phase_ == Phase::Catalogue || c.phase_ == Phase::Scanning ||
            c.sweep_ != Sweep::Idle || c.sweepStartRequested_.load() ||
            c.catchDeadline_.load() != 0 || c.catchSession_.Owned()) {
            CabbirdUnityPlayerSnapshotV1 player;
            static_cast<void>(SamplePlayer(c, player));
        }
        // The window leaves the notices of the scan key here, for the log is
        // written in the game domain.
        if (const auto notice = c.captureNotice_.exchange(nullptr, std::memory_order_acq_rel)) {
            if (c.core && c.core->log) {
                const std::string detail = std::string("RarityScanFast: ") + *notice;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        // The map is read again from the beginning: everything the walk has
        // read is forgotten, and the record of it is written empty.
        //
        // It is done here and not in the reading of the game, for that only
        // runs while the map is being read.
        if (c.clearMap_.exchange(false)) {
            c.groupMembers_.clear();
            c.groupMarks_.clear();
        c.coarseMarks_.clear();
            c.visitedGroups_.clear();
            c.known_.clear();
            c.groupRares_.clear();
            c.takenIds_.clear();
            c.objectCompletion_.clear();
            {
                std::scoped_lock lock(c.cacheDayMutex_);
                c.cacheDay_ = SpawnDay(c.spawnResetHour_, c.spawnResetUtcOffsetMinutes_);
            }
            c.targets_.clear();
            SaveKnown(c);
            Publish(c);
            if (c.core && c.core->log) {
                const std::string detail =
                    "RarityScanFast: the record of the map is empty now, the walk can read it again";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        if (c.publishRequested.exchange(false)) Publish(c);
        const auto command = c.command.exchange(Command::None);
        if (command == Command::Scan) {
            // The layout of the create monster record is compatibility data.
            // Without it the record must not be read, for the bytes read with
            // a guessed layout are not the bytes of the record.
            if (!c.record.valid) {
                Fail(c, "the create monster data layout is unavailable: " + c.recordError_);
                return;
            }
            const bool sweepStep = c.sweepStep_;
            c.sweepStep_ = false;
            // A scan the player asked for arms the follow-up scan; a scan the
            // plugin asked for does not.
            if (!c.internalScan_) c.recheckUsed_ = false;
            c.internalScan_ = false;
            c.phase_ = Phase::Binding;
            c.detail_.clear();
            c.targets_.clear();
            c.nodeTargets_.clear();
            c.entities_ = 0;
            c.seen_.clear();
            c.kindIndex_ = 0;
            c.entityIndex_ = 0;
            c.entityLoaded_ = false;
            // The whole-map walk and the one-shot scans start from scratch.
            //
            // A step of the sweep does not walk the map again: the objects
            // of the map and their places do not change, and the walk is the
            // slow part of a step. The marks of the rolls are kept as well,
            // for they say what the server has answered so far.
            if (!sweepStep) {
                c.wholeMapKinds_.clear();
                c.wholeMapIds_.clear();
                c.wholeMapKindIndex_ = 0;
                c.wholeMapIndex_ = 0;
                c.wholeMapGathering_ = true;
                c.wholeMapDone_ = false;
            }
            c.wholeMapScanned_ = 0;
            c.wholeMapWithServer_ = 0;
            c.wholeMapNoServer_ = 0;
            c.wholeMapNoSync_ = 0;
            c.wholeMapWithSpecial_ = 0;
            c.wholeMapRare_ = 0;
            c.wholeMapHaveSpecial_ = 0;
            c.wholeMapWithResults_ = 0;
            // The marks of the rolls are of this scan alone, for they say
            // what the server has answered right now.
            if (!sweepStep) {
                c.wholeMapRolled_.clear();
                c.wholeMapResultValues_.clear();
                c.wholeMapResultKeys_.clear();
                c.wholeMapSyncClasses_.clear();
            }
            // The index of the map's nodes stays across the steps of the
            // sweep, like the whole-map walk above it: the nodes are read
            // from the map as a whole and do not change from one place of it
            // to the next.
            if (!sweepStep) {
                c.nodes_.clear();
                c.nodesReady_ = false;
            }
            c.appearanceSeen_.clear();
            c.appearanceNodes_ = 0;
            c.rareSeen_.clear();
            // The areas of the map stay while it is walked over, for the
            // walk takes a moment and the picture should not blink.
            c.areasDone_ = false;
            c.recheckPending_ = false;
            c.recheckWait_ = 0;
            if (!sweepStep) c.mapTargetsSeen_.clear();
            if (!sweepStep) c.wholeMapIdKinds_.clear();
            if (!sweepStep) c.wholeMapIdsSet_.clear();
            c.wholeMapIdCount_ = 0;
            c.wholeMapCompleted_ = 0;
            c.wholeMapIncomplete_ = 0;
            c.wholeMapInactive_ = 0;
            c.wholeMapActive_ = 0;
            c.wholeMapStates_.clear();
            c.entitiesScanned_ = false;
            c.specialScanned_ = false;
            c.liveScanned_ = false;
            c.groupTargets_.clear();
            c.liveTargets_.clear();
            c.aliveTargets_.clear();
            if (!sweepStep) c.liveFound_.clear();
            c.groupRareCount_ = 0;
            Publish(c);
        }
        Target manual;
        bool hasManual = false;
        const auto manualPending = c.manualRequest_.exchange(nullptr, std::memory_order_acq_rel);
        if (manualPending) {
            manual = TargetFromPending(*manualPending);
            hasManual = true;
        }
        if (hasManual) {
            std::string failure;
            const auto manualWaits = c.manualTeleportWaits_;
            if (c.catchSession_.Owned() || c.catchDeadline_.load() != 0)
                failure = "a capture is still finishing";
            else if (c.sweep_ != Sweep::Idle || c.sweepStartRequested_.load() || c.sweepGoBack_.load())
                failure = "an automatic sweep is still finishing";
            else if (manual.worldId && c.worldId_ && manual.worldId != c.worldId_)
                failure = "the row is on another map";
            else if (!UsablePlace(manual.position)) failure = "the place of the row is not usable";
            else if (!c.teleport) failure = "teleport service unavailable";
            else {
                {
                    // Entity 0 is the local player, resolved by the teleport
                    // itself: the sampled snapshot is not valid on the tick it
                    // is first asked for, so it must not gate the click.
                    CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                    std::copy(manual.position, manual.position + 3, request.position);
                    const auto moved = c.teleport->teleport(c.teleport->user, &request);
                    // NOT_FOUND: the host samples the player on the next tick;
                    // keep the click unless a newer one replaced it.
                    std::shared_ptr<const PendingRow> none;
                    if (moved.code == CABBIRD_STATUS_V1_NOT_FOUND &&
                        c.manualTeleportWaits_ < kTeleportSampleWaitTicks &&
                        c.manualRequest_.compare_exchange_strong(none, manualPending)) {
                        ++c.manualTeleportWaits_;
                        hasManual = false;
                    } else if (!Succeeded(moved)) failure = "teleport failed=" + std::to_string(moved.code);
                    else if (c.core && c.core->log) {
                        // Where the player was sent, and which row it was.
                        // The place of a row is the place of the group, and
                        // the pet of it stands a little away from it.
                        const std::string detail = "RarityScanFast: teleported to " +
                            std::to_string(manual.position[0]) + ", " +
                            std::to_string(manual.position[1]) + ", " +
                            std::to_string(manual.position[2]) +
                            ", the row is the object " + std::to_string(manual.objectId) +
                            ", the pet " + std::to_string(manual.petId) + " (" + manual.name + ")";
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                    }
                }
            }
            if (hasManual) c.manualTeleportWaits_ = 0;
            if (!failure.empty() && c.core && c.core->log) {
                const std::string detail = "RarityScan teleport rejected: " + failure +
                    " after " + std::to_string(manualWaits) + " sample waits";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
            }
        }
        // The catch of a pet of the list.  The player is sent to the place of
        // the row, and the pet that stands there is caught a moment later,
        // for the game needs the time to load the area.
        Target catchRow;
        bool hasCatch = false;
        if (const auto request = c.catchRequest_.exchange(nullptr, std::memory_order_acq_rel)) {
            catchRow = TargetFromPending(*request);
            hasCatch = true;
        }
        if (hasCatch && (c.catchSession_.Owned() || c.catchDeadline_.load() != 0)) {
            hasCatch = false;
            if (c.core && c.core->log) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                StringView("RarityScan capture: the previous capture is still finishing"));
        }
        if (hasCatch) {
            c.catchLiveUuid_ = 0;
            if (c.core && c.core->log) {
                const std::string detail = "RarityScanFast: the catch of the object " +
                    std::to_string(catchRow.objectId) + " was taken (" + catchRow.name + ")";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
            std::string failure;
            if (c.sweep_ != Sweep::Idle || c.sweepStartRequested_.load() || c.sweepGoBack_.load())
                failure = "an automatic sweep is still finishing";
            else if (hasManual) failure = "a manual teleport was requested in the same update";
            else if (c.loading_) failure = "the game is still loading";
            else if (!c.teleport) failure = "teleport service unavailable";
            else {
                // The player is sent to the pet in the work of the game: the
                // place of the pet is only known while the game is read, and
                // the window is not that place.
                c.catchPosition_.store(
                    {catchRow.position[0], catchRow.position[1], catchRow.position[2]});
                c.catchObjectId_.store(catchRow.objectId);
                c.catchWorldId_.store(catchRow.worldId);
                c.catchPetId_.store(catchRow.petId);
                c.catchMemberIndex_.store(catchRow.memberIndex);
                c.catchBoss_.store(catchRow.boss);
                // The monster of the row: the creature itself when the row
                // names one, and otherwise the kind and the rarity of the row.
                c.catchEntityId_.store(catchRow.kind == "entity" ? catchRow.objectId : 0);
                c.catchConfigId_.store(catchRow.enemyId);
                c.catchRarity_.store(catchRow.specialType);
                c.catchDeadline_.store(GetTickCount64() + kCatchAnswerMs);
                c.catchEarliest_.store(GetTickCount64() + kCatchTravelMs);
                c.catchAsked_.store(false);
                c.catchTries_.store(0);
                c.catchTravelPending_.store(true);
                {
                    std::scoped_lock lock(c.catchLock_);
                    c.catchStage_ = "travelling";
                    c.catchName_ = PetNameOf(c, catchRow.petId);
                    if (c.catchName_.empty()) c.catchName_ = catchRow.name;
                    c.catchError_.clear();
                }
            }
            if (!failure.empty()) {
                {
                    std::scoped_lock lock(c.catchLock_);
                    c.catchStage_ = "failed";
                    c.catchError_ = failure;
                }
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScan catch rejected: " + failure;
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
            }
        }
        // Keep polling an owned RPC even after its UI deadline expires.
        const auto deadline = c.catchDeadline_.load();
        if (c.il2cpp && c.il2cpp->with_runtime_v2) {
            const auto now = GetTickCount64();
            auto captureStatus = Ok();
            if (c.catchSession_.Owned()) {
                if (deadline != 0 && now >= static_cast<ULONGLONG>(deadline)) {
                    c.catchSession_.Expire();
                    c.catchDeadline_.store(0);
                }
                captureStatus = c.il2cpp->with_runtime_v2(c.il2cpp->user, CatchPollWork, &c);
            } else if (deadline != 0) {
                if (now >= static_cast<ULONGLONG>(deadline)) {
                    std::uint32_t tried{};
                    if (CountTry(c, tried) && tried < kCatchTries) TryCatchAgain(c);
                    else CaptureFailure(c, "The selected pet could not be reached in time");
                } else if (c.catchTravelPending_.load()) {
                    captureStatus = c.il2cpp->with_runtime_v2(c.il2cpp->user, CatchPollWork, &c);
                } else if (!c.catchAsked_.load() && now >= static_cast<ULONGLONG>(c.catchEarliest_.load())) {
                    c.catchAsked_.store(true);
                    captureStatus = c.il2cpp->with_runtime_v2(c.il2cpp->user, CatchWork, &c);
                }
            }
            if (!Succeeded(captureStatus)) {
                CaptureFailure(c, "Native capture runtime admission failed: " + std::to_string(captureStatus.code));
            }
        }
        // The automatic sweep. It runs in the game thread: it teleports to the
        // next area the map still hides, waits for the server to send that
        // area's objects, and scans again from there.
        if (c.recheckPending_ && c.recheckWait_ > 0) {
            if (--c.recheckWait_ == 0) {
                c.recheckPending_ = false;
                c.internalScan_ = true;
                c.command.store(Command::Scan);
            }
        }
        // The sweep is asked for by the window, but it walks the map, so the
        // reading of the game happens in the game's own thread.
        const bool captureBusy = c.catchSession_.Owned() || c.catchDeadline_.load() != 0;
        bool startSweep = c.sweepStartRequested_.exchange(false);
        bool nightSweep = c.sweepNightRequested_.exchange(false);
        bool prescanOnly = c.prescanOnlyRequested_.exchange(false);
        CabbirdUnityPlayerSnapshotV1 origin;
        const bool originKnown = startSweep && !captureBusy && SamplePlayer(c, origin);
        if (startSweep && !captureBusy && !originKnown && c.sweepOriginWaits_ < kSweepOriginWaitTicks) {
            // The start is kept for a later tick, when the asked sample is in.
            ++c.sweepOriginWaits_;
            c.sweepStartRequested_.store(true);
            if (nightSweep) c.sweepNightRequested_.store(true);
            if (prescanOnly) c.prescanOnlyRequested_.store(true);
            startSweep = false;
            nightSweep = false;
            prescanOnly = false;
        }
        if (!captureBusy && startSweep) {
            c.sweepOriginWaits_ = 0;
            c.sweepPoints_.clear();
            // The flag of the walk is of this walk only.
            const auto night = nightSweep;
            c.sweepNight_ = night;
            c.sweepVisits_.clear();
            c.sweepHasOrigin_ = false;
            c.sweepRetries_ = 0;
            c.sweepStartTick_ = GetTickCount64();
            // The place the player stands is kept, so the player can be put
            // back when the sweep is over.
            if (originKnown) {
                c.sweepOrigin_[0] = origin.position[0];
                c.sweepOrigin_[1] = origin.position[1];
                c.sweepOrigin_[2] = origin.position[2];
                c.sweepHasOrigin_ = true;
            }
            // The marks of the last walk are of no use now: the server may
            // have rolled a group since then.
            c.sweepRolled_.clear();
            c.sweepPrescanOnly_ = prescanOnly;
            c.sweepIndex_.store(0, std::memory_order_release);
            // The map is read in place first, when the prescan can run; the
            // walk then only goes to the groups it left unread.
            bool prescanning = false;
            if ((prescanOnly || settings.prescan) && c.prescan_ && c.prescan_->Available()) {
                c.prescanRolledBefore_ = RolledCount(c);
                prescanning = Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, PrescanStartWork, &c));
            }
            if (prescanning) c.sweep_ = Sweep::Prescan;
            else if (prescanOnly) {
                c.sweep_ = Sweep::Idle;
                if (c.core && c.core->log) {
                    const std::string detail = "RarityScanFast: the prescan did not start: " +
                        (c.prescan_ && !c.prescan_->Available() ? c.prescan_->Unavailable()
                                                                 : std::string("no unread group or the map is not ready"));
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                }
            } else BeginWalk(c);
        }
        // The player is put back where the sweep found it.
        const bool goBack = c.sweepGoBack_.exchange(false);
        if (!captureBusy && goBack && c.sweepHasOrigin_ && c.teleport &&
            UsablePlace(c.sweepOrigin_.data())) {
            {
                // Entity 0: the teleport resolves the local player itself.
                CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                request.position[0] = c.sweepOrigin_[0];
                request.position[1] = c.sweepOrigin_[1];
                request.position[2] = c.sweepOrigin_[2];
                c.teleport->teleport(c.teleport->user, &request);
            }
            c.sweepHasOrigin_ = false;
            if (c.core && c.core->log) {
                const std::string detail = "RarityScanFast: the player is put back where the sweep began";
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
            }
        }
        if (c.sweepStopRequested_.exchange(false)) {
            if (c.prescan_ && c.prescan_->Running())
                static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, PrescanCancelWork, &c));
            c.sweep_ = Sweep::Idle;
            c.sweepPoints_.clear();
            c.sweepVisits_.clear();
            c.sweepIndex_.store(0, std::memory_order_release);
            c.sweepLastKnown_ = c.petKnown_;
            c.sweepIdle_ = 0;
        }
        if (!captureBusy && c.sweep_ != Sweep::Idle) {
            switch (c.sweep_) {
                case Sweep::Prescan: {
                    if (!Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, PrescanTickWork, &c)) &&
                        c.prescan_->Running()) break;
                    const auto progress = c.prescan_->Snapshot();
                    c.prescanDone_.store(progress.done);
                    c.prescanTotal_.store(progress.total);
                    if (c.prescan_->Running()) break;
                    using rarityscan::prescan::Phase;
                    if (progress.phase == Phase::Complete) {
                        // The scan reads the object data the prescan brought in.
                        c.remoteWanted_ = true;
                        c.internalScan_ = true;
                        c.sweepStep_ = true;
                        c.command.store(Command::Scan);
                        c.sweep_ = Sweep::PrescanScan;
                    } else if (progress.phase == Phase::Failed && !c.sweepPrescanOnly_) {
                        // The walk still reads the map; it only takes longer.
                        BeginWalk(c);
                    } else {
                        c.sweep_ = Sweep::Idle;
                    }
                    break;
                }
                case Sweep::PrescanScan: {
                    if (c.phase_ == Phase::Binding || c.phase_ == Phase::Catalogue || c.phase_ == Phase::Scanning) break;
                    if (c.core && c.core->log) {
                        const auto after = RolledCount(c);
                        const std::string detail = "RarityScanFast: the prescan read " +
                            std::to_string(after > c.prescanRolledBefore_ ? after - c.prescanRolledBefore_ : 0) +
                            " more rolled groups (" + std::to_string(after) + " in all)";
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(detail));
                    }
                    if (c.phase_ != Phase::Ready || c.sweepPrescanOnly_) { c.sweep_ = Sweep::Idle; break; }
                    BeginWalk(c);
                    break;
                }
                case Sweep::Teleport: {
                    const auto index = c.sweepIndex_.load(std::memory_order_acquire);
                    if (index >= c.sweepPoints_.size()) { c.sweep_ = Sweep::Idle; break; }
                    const auto& point = c.sweepPoints_[index];
                    if (!UsablePlace(point.position)) {
                        // The place of this point is not one the player can be
                        // put on.  The walk goes on to the next point, for one
                        // place that is not usable must not stop the walk of
                        // all the others.  It is written down, for it is a
                        // thing that is worth knowing.
                        if (c.core && c.core->log) {
                            const std::string detail =
                                "RarityScanFast: the place of the sweep is not usable, the walk goes on";
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                        }
                        ++c.sweepIndex_;
                        break;
                    }
                    bool moved = false;
                    if (c.teleport) {
                        // Entity 0: the teleport resolves the local player itself.
                        CabbirdUnityPlayerWriteRequestV1 request{sizeof(request)};
                        request.position[0] = point.position[0];
                        request.position[1] = point.position[1];
                        request.position[2] = point.position[2];
                        const auto status = c.teleport->teleport(c.teleport->user, &request);
                        // NOT_FOUND: no current player sample yet; stay on this
                        // place for a bounded number of ticks.
                        if (status.code == CABBIRD_STATUS_V1_NOT_FOUND &&
                            c.sweepTeleportWaits_ < kTeleportSampleWaitTicks) {
                            ++c.sweepTeleportWaits_;
                            break;
                        }
                        c.sweepTeleportWaits_ = 0;
                        moved = Succeeded(status);
                    }
                    if (moved) {
                        ++c.sweepPoints_[c.sweepIndex_.load(std::memory_order_acquire)].visits;
                        // Wait thirty game frames after teleporting, then poll
                        // at most once every ten frames while the area settles.
                        c.sweepWait_ = 30;
                        c.sweepWaited_ = 0;
                        c.sweepLastPollFrame_ = 0;
                        c.sweepPending_ = 0;
                        c.sweepAliveStable_ = 0;
                        c.sweepSilentWait_ = 0;
                        for (const auto group : point.groups) {
                            // A group the server has already rolled needs no
                            // waiting: its rarity is known.
                            if (c.wholeMapRolled_[group]) continue;
                            ++c.sweepPending_;
                        }
                        c.sweep_ = Sweep::Wait;
                        // One line for the place of the step, at the lowest
                        // level: the step that found something is said at
                        // the usual level, and two lines for every step of
                        // a walk over hundreds of places filled the log.
                        if (c.core && c.core->log) {
                            char buffer[160]{};
                            std::snprintf(buffer, sizeof(buffer),
                                "RarityScanFast: sweep to %.0f, %.0f, %.0f (%zu/%zu) coverage %u/%u",
                                point.position[0], point.position[1], point.position[2],
                                c.sweepIndex_.load(std::memory_order_acquire) + 1, c.sweepPoints_.size(), c.petKnown_, c.petTotal_);
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_TRACE, StringView(buffer));
                        }
                    } else {
                        // This area cannot be reached; do not come back to it.
                        ++c.sweepPoints_[c.sweepIndex_.load(std::memory_order_acquire)].visits;
                        ++c.sweepIndex_;
                        if (c.core && c.core->log) {
                            const std::string detail = "RarityScanFast: sweep teleport failed at " +
                                std::to_string(point.cellId);
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(detail));
                        }
                    }
                    break;
                }
                case Sweep::Wait: {
                    // Keep the timeout in real game frames, while running the
                    // state checks and internal scans at a lower cadence.
                    ++c.sweepWaited_;
                    const bool loading = c.loading_ || c.aliveTotal_ == 0;
                    const auto waitLimit = loading ? 900u : 360u;
                    const bool outOfTime = c.sweepWaited_ >= waitLimit;
                    if (c.sweepWait_ > 0 && outOfTime && c.phase_ == Phase::Ready) {
                        c.sweepWait_ = 0;
                    } else if (c.sweepWait_ > 0 && --c.sweepWait_ > 0) {
                        break;
                    }
                    c.sweepWait_ = kSweepPollFrames;
                    if (c.phase_ != Phase::Ready) break;
                    const std::uint32_t pollDelta = c.sweepLastPollFrame_ == 0
                        ? 0 : c.sweepWaited_ - c.sweepLastPollFrame_;
                    // The scan of this place tells which of its groups have
                    // answered. A group that has answered has been rolled by
                    // the server, and its rarity is known.
                    {
                        const auto model = c.model.load();
                        if (model) {
                            for (const auto group : c.sweepPoints_[c.sweepIndex_.load(std::memory_order_acquire)].groups) {
                                if (c.sweepRolled_[group]) continue;
                                // The server rolls the rarity of a group when
                                // the player stands near it, and says so by
                                // holding the result of the roll.
                                if (!c.wholeMapRolled_[group]) continue;
                                c.sweepRolled_[group] = true;
                                --c.sweepPending_;
                                ++c.sweepRolledCount_;
                            }
                        }
                    }
                    // The walk waits for the creatures of this place to load,
                    // and not for the server to answer: the server answers
                    // about a group only when the player walks over it, and
                    // the walk does not do that.
                    //
                    // The creatures are loaded when the count of them stops
                    // changing. A tenth of a second without a change means
                    // they are all there.
                    // The pets are what the walk is for, so the wait is for
                    // them and not for the creatures of every kind.
                    if (c.sweepLastPollFrame_ == 0) {
                        c.sweepAliveLast_ = c.aliveCatchable_;
                        c.sweepLastPollFrame_ = c.sweepWaited_;
                    } else if (c.aliveCatchable_ == c.sweepAliveLast_) {
                        c.sweepAliveStable_ += pollDelta;
                    } else {
                        c.sweepAliveLast_ = c.aliveCatchable_;
                        c.sweepAliveStable_ = 0;
                    }
                    // The area is loaded when the game says it is not loading
                    // any more. The transfer of the player takes seconds
                    // when the area is far away, and the groups of the new
                    // area are not there while it runs: the walk would step
                    // over them.
                    const bool loaded = c.sweepAliveStable_ >= 15 && !loading;
                    // The groups of this place that have not said what they
                    // hold yet. A group without members is a group whose
                    // creatures have not spawned yet, and the place is not
                    // read until they are there: the walk misses the group
                    // otherwise, and the group is never read again.
                    std::uint32_t silent = 0;
                    for (const auto group : c.sweepPoints_[c.sweepIndex_.load(std::memory_order_acquire)].groups) {
                        const auto found = c.groupMembers_.find(std::make_pair(c.worldId_, group));
                        if (found == c.groupMembers_.end() || found->second.empty()) ++silent;
                    }
                    // The extra wait for the groups that have not answered.
                    // It is short: the creatures of a group spawn a moment
                    // after the group itself, and a group that never says
                    // what it holds must not hold the whole walk up.
                    if (silent > 0) c.sweepSilentWait_ += pollDelta;
                    const bool extraWait = silent > 0 && c.sweepSilentWait_ < 180;
                    c.sweepLastPollFrame_ = c.sweepWaited_;
                    // Six seconds is the longest the walk waits for one
                    // place. A place that is still loading is waited for
                    // longer, for the groups of it are not there yet.
                    if (((loaded && !extraWait) || outOfTime) && c.phase_ == Phase::Ready) {
                        if (c.sweepPending_ > 0) ++c.sweepUnanswered_;
                        // A group a merged stop left unanswered gets a stop
                        // of its own at the end, on its spawn, as the
                        // official walk would have given it.
                        if (c.sweepPending_ > 0) {
                            const auto& here = c.sweepPoints_[c.sweepIndex_.load(std::memory_order_acquire)];
                            std::vector<SweepPoint> retries;
                            if (!here.retry) {
                                for (const auto group : here.groups) {
                                    const auto rolled = c.wholeMapRolled_.find(group);
                                    if (rolled != c.wholeMapRolled_.end() && rolled->second) continue;
                                    const auto found = c.groupMembers_.find(std::make_pair(c.worldId_, group));
                                    if (found == c.groupMembers_.end() || found->second.empty()) continue;
                                    const auto& spawn = found->second.front().position;
                                    if (rarityscan::route::Distance(here.position, spawn) < 1.0) continue;
                                    SweepPoint point;
                                    point.cellId = -1;
                                    point.position[0] = spawn[0];
                                    point.position[1] = spawn[1];
                                    point.position[2] = spawn[2];
                                    point.groups.push_back(group);
                                    point.retry = true;
                                    retries.push_back(std::move(point));
                                }
                            }
                            c.sweepRetries_ += static_cast<std::uint32_t>(retries.size());
                            for (auto& point : retries) c.sweepPoints_.push_back(std::move(point));
                        }
                        if (silent) {
                            c.sweepSilent_ += silent;
                            if (c.core && c.core->log) {
                                const std::string detail = "RarityScanFast: " +
                                    std::to_string(silent) + " groups of this place did not answer";
                                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                                    StringView(detail));
                            }
                        }
                        c.sweepPending_ = 0;
                        // The server's cache is read again, for the rolls of
                        // this piece of the map are in it.
                        c.remoteWanted_ = true;
                        c.internalScan_ = true;
                        c.sweepStep_ = true;
                        c.command.store(Command::Scan);
                        c.sweep_ = Sweep::Scan;
                        break;
                    }
                    c.sweepWait_ = kSweepPollFrames;
                    c.internalScan_ = true;
                    c.sweepStep_ = true;
                    c.command.store(Command::Scan);
                    break;
                }
                case Sweep::Scan: {
                    if (c.phase_ != Phase::Ready) break;
                    ++c.sweepIndex_;
                    // The server never sends every object, so the coverage can
                    // not reach a hundred percent. The sweep is done when a few
                    // visits in a row bring nothing new.
                    const auto added = c.petKnown_ > c.sweepLastKnown_
                        ? c.petKnown_ - c.sweepLastKnown_ : 0;
                    c.sweepLastKnown_ = c.petKnown_;
                    c.sweepIdle_ = added ? 0 : c.sweepIdle_ + 1;
                    // The step is said when it found a pet: a step that found
                    // nothing says nothing, and the end of the walk sums them up.
                    if (added && c.core && c.core->log) {
                        char buffer[200]{};
                        std::snprintf(buffer, sizeof(buffer),
                            "RarityScanFast: sweep step %zu, coverage %u/%u, %u new",
                            c.sweepIndex_.load(std::memory_order_acquire), c.petKnown_, c.petTotal_, added);
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(buffer));
                    }
                    // The sweep goes over the whole map, so it is only over
                    // when every place has been walked to. The count of the
                    // steps that brought nothing new is kept, for it tells the
                    // player that the map holds nothing more.
                    const bool over = c.sweepIndex_.load(std::memory_order_acquire) >= c.sweepPoints_.size();
                    if (over) {
                        c.sweepGoBack_ = true;
                        if (c.core && c.core->log) {
                            char buffer[240]{};
                            // The pets the map holds, for the walk is only
                            // worth as much as it finds of them.
                            // The pets of this map that are known. The objects
                            // of the map are not the pets: a group holds
                            // several creatures, and some of the objects are
                            // not pets at all.
                            std::uint32_t petObjects = 0;
                            for (const auto& entry : c.known_) {
                                if (entry.second.worldId == c.worldId_) ++petObjects;
                            }
                            std::snprintf(buffer, sizeof(buffer),
                                "RarityScanFast: sweep finished after %zu steps (%u retries) in %llu s, "
                                "%zu pets of %u groups found, %u rare",
                                c.sweepIndex_.load(std::memory_order_acquire), c.sweepRetries_,
                                static_cast<unsigned long long>((GetTickCount64() - c.sweepStartTick_) / 1000),
                                c.sweepPets_.size(), petObjects,
                                static_cast<std::uint32_t>(c.sweepRareIds_.size()));
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(buffer));
                            c.sweepPets_.clear();
                            c.sweepRareIds_.clear();
                        }
                        c.sweep_ = Sweep::Idle;
                        c.sweepPoints_.clear();
                        break;
                    }
                    // Each fixed map point is visited once in this sweep.
                    // The sweep is done when every pet of the map is known.
                    if (c.petTotal_ && c.petKnown_ >= c.petTotal_) {
                        if (c.core && c.core->log) {
                            char buffer[160]{};
                            std::snprintf(buffer, sizeof(buffer),
                                "RarityScanFast: sweep finished after %zu steps, coverage %u/%u",
                                c.sweepIndex_.load(std::memory_order_acquire), c.petKnown_, c.petTotal_);
                            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(buffer));
                        }
                        c.sweep_ = Sweep::Idle;
                        c.sweepPoints_.clear();
                        break;
                    }
                    if (c.sweepIndex_ >= c.sweepPoints_.size()) c.sweepIndex_.store(0, std::memory_order_release);
                    c.sweep_ = Sweep::Teleport;
                    break;
                }
                default: break;
            }
        }
        c.sweepRunning_.store(c.sweep_ != Sweep::Idle);
        c.prescanRunning_.store(c.sweep_ == Sweep::Prescan || c.sweep_ == Sweep::PrescanScan);
        c.sweepTotal_.store(c.sweepPoints_.size());
        // The game is asked about the codex now and then, so the count of the
        // catches follows the game while it runs. A second is enough: the
        // game itself is not quicker than that.
        const bool working = c.phase_ == Phase::Binding || c.phase_ == Phase::Catalogue ||
            c.phase_ == Phase::Scanning;
        const bool catalogDue = Clock::now() - c.lastCatalogRead_ > std::chrono::seconds(1);
        if (working || catalogDue) {
            if (!Succeeded(c.il2cpp->with_runtime_v2(c.il2cpp->user, RuntimeWork, &c))) Fail(c, "runtime callback failed");
        }
        static_cast<void>(c.options.load());
    } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        cabbird::sdk::StringView("local.rarity-scan-fast"), cabbird::sdk::StringView("Rarity Scan Fast"),
        cabbird::sdk::StringView("CarolBicsi (local fork)"), cabbird::sdk::StringView("1.4.0"), Load, Start, Stop, Unload, Update, Draw};
    return {CABBIRD_STATUS_V1_OK, 0, {nullptr, 0}};
}

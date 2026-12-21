#include "prescan.hpp"
#include "prescan_packet.hpp"

#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <stdexcept>
#include <string_view>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <Windows.h>

namespace rarityscan::prescan {
using namespace cabbird::sdk;
using Runtime = il2cpp::Context;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Clock = std::chrono::steady_clock;

namespace {
// An area is left once its report has been out this long and the answer count
// has been quiet for kQuiet, and in any case after kMaxDwell. The original
// marker scan left every area after a fixed 70 ms, which drops late answers.
constexpr auto kMinDwell = std::chrono::milliseconds(70);
constexpr auto kQuiet = std::chrono::milliseconds(60);
constexpr auto kMaxDwell = std::chrono::milliseconds(400);
constexpr auto kReportTimeout = std::chrono::seconds(8);
constexpr auto kControlTimeout = std::chrono::seconds(8);
} // namespace

struct Prescan::Impl {
    static std::atomic<Impl*> active;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdHookServiceV1* hooks{};
    detail::PacketLayout packet;
    float radius{};
    bool available{}, bound{}, scanning{}, suspended{}, sent{}, needsRestore{};
    std::string initializationError, cleanupError;
    std::atomic_bool packetFailed{};
    std::int32_t mapId{};
    std::uint64_t uuid{};
    DWORD gameThread{};
    std::uint16_t opcode{};
    CabbirdGenerationHandleV1 hook{};
    std::uintptr_t original{};
    CabbirdIl2CppGCHandleV1 network{}, stateService{};
    CabbirdIl2CppClassV1* aliveClass{};
    const Method *worldCreated{}, *getWorld{}, *worldStarted{}, *getMap{}, *getScene{}, *scenePrepared{},
        *getControl{}, *getEntity{}, *getNetwork{}, *getUuid{}, *markDirty{}, *getServiceProxy{},
        *requestUpdate{}, *toServerPosition{}, *factory{}, *positionX{}, *positionY{}, *positionZ{};
    std::uintptr_t sendAddress{};
    std::vector<Point> areas;
    std::size_t index{}, answered{};
    std::size_t lastAnswers{};
    bool areaAnswered{}, primed{};
    Progress outcome{};
    Phase pendingPhase{};
    Clock::time_point pausedAt{}, armedAt{}, reportedAt{}, answeredAt{}, startedAt{};
    std::array<std::int32_t, 3> encoded{};

    Progress Current(Phase phase) const noexcept {
        return {phase, (std::min)(index, areas.size()), areas.size(), answered};
    }
    void Log(CabbirdCoreLogLevelV1 level, std::string_view detail) const noexcept {
        try {
            if (core && core->log)
                core->log(core->user, level, StringView("RarityScanFast prescan: " + std::string(detail)));
        } catch (...) {}
    }
    bool End(const Runtime& r, Phase phase, bool restore) noexcept {
        if (outcome.phase != Phase::CleanupPending) {
            outcome = Current(phase);
            pendingPhase = phase;
        }
        try {
            Finish(r, restore);
            outcome.phase = pendingPhase;
            return true;
        } catch (const std::exception& error) { LogCleanupFailure(error.what()); }
        catch (...) { LogCleanupFailure("unknown exception"); }
        outcome.phase = Phase::CleanupPending;
        return false;
    }
    void LogCleanupFailure(std::string_view detail) noexcept {
        try {
            if (cleanupError == detail) return;
            cleanupError = detail;
            Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "cleanup failed: " + cleanupError);
        } catch (...) {}
    }
    template<class T> static const T* Query(const Host& host, std::string_view id) {
        const auto service = host.Query<T>(id);
        return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
    }
    Impl(const Host& host, const Profile* profile, std::string profileError) {
        core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        try {
            if (!core || !core->read_memory || !core->write_memory || !core->log ||
                !metadata || !metadata->resolve_method || !metadata->resolve_instance_field ||
                !hooks || !hooks->create || !hooks->release || !hooks->begin_callback || !hooks->end_callback)
                throw std::runtime_error("cabbird.unity.metadata / cabbird.interop.hook unavailable");
            if (!profile) throw std::runtime_error(profileError);
            const auto& p = *profile;
            packet.objectClass = p.Value("objectClass", 64, alignof(void*));
            packet.listCount = p.Value("listCount", 256, alignof(std::int32_t));
            packet.listItems = p.Value("listItems", 256, alignof(void*));
            packet.arrayLength = p.Value("arrayLength", 128, alignof(void*));
            packet.optionalHas = p.Value("optionalHas", 7);
            packet.optionalValue = p.Value("optionalValue", 4, alignof(std::int32_t));
            packet.optionalWideValue = p.Value("optionalWideValue", 8, alignof(std::uint64_t));
            const auto metres = p.Value("prescanRadiusMeters", 1000);
            if (!metres) throw std::runtime_error("prescanRadiusMeters");
            radius = static_cast<float>(metres);
            available = true;
        } catch (const std::exception& error) {
            initializationError = error.what();
            Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "unavailable: " + initializationError);
        } catch (...) {
            initializationError = "CABBIRD_STATUS_V1_FAILED";
        }
    }
    template<class T> T Read(std::uintptr_t address) const {
        T value{};
        if (!Succeeded(core->read_memory(core->user, address,
            {reinterpret_cast<std::uint8_t*>(&value), sizeof(value)})))
            throw std::runtime_error("cabbird.core.read_memory");
        return value;
    }
    template<class T> static T Field(const Runtime& r, Object* object, const char* name, const char* type) {
        const auto& api = r.Functions();
        if (!object) throw std::runtime_error(name);
        auto* field = r.FindField(api.il2cpp_object_get_class(object), name);
        if (!field || (api.il2cpp_field_get_flags(field) & 0x10U) ||
            r.TypeName(api.il2cpp_field_get_type(field)) != type) throw std::runtime_error(name);
        T value{};
        api.il2cpp_field_get_value(object, field, &value);
        return value;
    }
    const Method* Resolve(const Runtime& r, const char* ns, const char* cls, const char* name,
        const char* result, bool isStatic, std::initializer_list<const char*> args = {},
        std::uintptr_t* address = nullptr) const {
        const std::string type = *ns ? std::string(ns) + "." + cls : cls;
        std::vector<CabbirdStringViewV1> parameters;
        for (auto* arg : args) parameters.push_back(StringView(arg));
        const CabbirdUnityMethodRequestV1 request{sizeof(request),
            static_cast<std::uint32_t>(isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE),
            StringView("GameAssembly.dll"), StringView(type), StringView(name), StringView(result),
            parameters.data(), parameters.size()};
        CabbirdUnityMethodResultV1 resolved{sizeof(resolved)};
        const auto status = metadata->resolve_method(metadata->user, &request, &resolved);
        if (!Succeeded(status)) {
            auto detail = type + "." + name + " code=" + std::to_string(status.code);
            if (status.message.data && status.message.size) detail += " " + std::string(status.message.data, status.message.size);
            throw std::runtime_error(detail);
        }
        const auto* method = r.FindMethodBySignature(r.FindClassAnyImage(ns, cls), name, args);
        if (!method) throw std::runtime_error(type + "." + name);
        if (address) *address = resolved.address;
        return method;
    }
    std::uint32_t Offset(const char* cls, const char* field, const char* type, std::uint32_t size) const {
        const CabbirdUnityFieldRequestV1 request{sizeof(request), size, StringView(cls), StringView(field), StringView(type)};
        CabbirdUnityFieldResultV1 result{sizeof(result)};
        const auto status = metadata->resolve_instance_field(metadata->user, &request, &result);
        if (!Succeeded(status)) {
            auto detail = std::string(cls) + "." + field + " code=" + std::to_string(status.code);
            if (status.message.data && status.message.size) detail += " " + std::string(status.message.data, status.message.size);
            throw std::runtime_error(detail);
        }
        return result.offset;
    }
    static Object* Invoke(const Runtime& r, const Method* method, Object* object = nullptr, void** args = nullptr) {
        Object* result{};
        if (!r.Invoke(method, object, args, &result)) throw std::runtime_error("il2cpp_runtime_invoke");
        return result;
    }
    template<class T> static T Value(const Runtime& r, Object* value) {
        if (!value) throw std::runtime_error("il2cpp_object_unbox");
        return *static_cast<const T*>(r.Functions().il2cpp_object_unbox(value));
    }
    static std::int32_t Enum(const Runtime& r, const char* ns, const char* cls, const char* name, const char* type) {
        const auto& api = r.Functions();
        auto* field = r.FindField(r.FindClassAnyImage(ns, cls), name);
        if (!field || !(api.il2cpp_field_get_flags(field) & 0x10U) ||
            r.TypeName(api.il2cpp_field_get_type(field)) != type) throw std::runtime_error(name);
        std::int32_t value{};
        api.il2cpp_field_static_get_value(field, &value);
        return value;
    }
    Object* Make(const Runtime& r, const char* cls) const {
        const auto& api = r.Functions();
        auto* typeClass = r.FindClassAnyImage("Protocal.Cs", cls);
        if (!typeClass) throw std::runtime_error(cls);
        auto* type = api.il2cpp_type_get_object(api.il2cpp_class_get_type(typeClass));
        void* args[]{type};
        return Invoke(r, factory, nullptr, args);
    }
    void Bind(const Runtime& r) {
        if (bound) return;
        worldCreated = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldCreated", "System.Boolean", true);
        getWorld = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_Instance", "Lens.Gameplay.Modules.Azur.AzurWorld", true);
        worldStarted = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldStarted", "System.Boolean", false);
        getMap = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_CurWorldId", "System.Int32", false);
        getScene = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_service", "Azur.Gameplay.World.Service.SceneService", true);
        scenePrepared = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "get_IsScenePrepared", "System.Boolean", false);
        getControl = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityManager", "get_ControllingEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", true);
        getEntity = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityHandle", "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity", false);
        getNetwork = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "AliveEntity", "get_moveNetwork", "Lens.Gameplay.Modules.BigWorld.Service.MoveNetwork", false);
        getUuid = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "get_UUID", "System.UInt64", false);
        factory = Resolve(r, "", "ProtoFactory", "Get", "System.Object", true, {"System.Type"});
        toServerPosition = Resolve(r, "", "ProtoHelper", "ToServerPos", "Protocal.Cs.Position", true, {"UnityEngine.Vector3"});
        positionX = Resolve(r, "Protocal.Cs", "Position", "get_x", "System.Int32", false);
        positionY = Resolve(r, "Protocal.Cs", "Position", "get_y", "System.Int32", false);
        positionZ = Resolve(r, "Protocal.Cs", "Position", "get_z", "System.Int32", false);
        Resolve(r, "Azur.Gameplay.Core.Net", "NetManager", "SendMsg", "System.Void", true,
            {"NetMsgData", "Lens.Framework.Managers.NetChannel"}, &sendAddress);
        markDirty = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "MarkDirty", "System.Void", false);
        getServiceProxy = Resolve(r, "", "ServiceProxy", "get_Instance", "ServiceProxy", true);
        requestUpdate = Resolve(r, "", "ServiceProxy", "RequestUpdate", "System.Void", false, {"IServiceUpdate"});
        aliveClass = r.FindClassAnyImage("Lens.Gameplay.Modules.BigWorld", "AliveEntity");
        packet.stateClass = reinterpret_cast<std::uintptr_t>(r.FindClassAnyImage("Protocal.Cs", "StateUpdate"));
        packet.opcode = Offset("NetMsgData", "<msgId>k__BackingField", "System.UInt16", 2);
        packet.data = Offset("NetMsgData", "protoData", "ProtoBuf.IExtensible", sizeof(void*));
        packet.stateMove = Offset("Protocal.Cs.StateUpdate", "<moveMsg>k__BackingField", "Protocal.Cs.MoveMsg", sizeof(void*));
        packet.moveMap = Offset("Protocal.Cs.MoveMsg", "__pbn__mapId", "System.Nullable<System.UInt32>", 8);
        packet.moves = Offset("Protocal.Cs.MoveMsg", "<moves>k__BackingField", "System.Collections.Generic.List<Protocal.Cs.MoveItem>", sizeof(void*));
        packet.itemUuid = Offset("Protocal.Cs.MoveItem", "__pbn__uuid", "System.Nullable<System.UInt64>", 16);
        packet.itemInfo = Offset("Protocal.Cs.MoveItem", "<info>k__BackingField", "Protocal.Cs.MoveInfo", sizeof(void*));
        packet.position = Offset("Protocal.Cs.MoveInfo", "<pos>k__BackingField", "Protocal.Cs.Position", sizeof(void*));
        std::size_t axis{};
        for (auto* name : {"__pbn__x", "__pbn__y", "__pbn__z"})
            packet.axes[axis++] = Offset("Protocal.Cs.Position", name, "System.Nullable<System.Int32>", 8);
        if (!aliveClass || !packet.stateClass || packet.axes[0] + 8 > packet.axes[1] ||
            packet.axes[1] + 8 > packet.axes[2] || packet.axes[2] - packet.axes[0] + 8 > 64)
            throw std::runtime_error("Protocal.Cs.Position");
        const auto state = Enum(r, "Protocal.ProtoID", "CSProtoIDType", "CSProtoStateUpdate", "Protocal.ProtoID.CSProtoIDType");
        if (state <= 0 || state > 65535) throw std::runtime_error("CSProtoStateUpdate");
        opcode = static_cast<std::uint16_t>(state);
        ValidateLayout(r);
        bound = true;
    }
    // The Profile offsets are checked against fresh protocol objects before
    // the first packet is touched.
    void ValidateLayout(const Runtime& r) {
        const auto& api = r.Functions();
        constexpr std::array names{"StateUpdate", "MoveMsg", "MoveItem", "Position"};
        std::array<Object*, names.size()> objects{};
        std::array<CabbirdIl2CppGCHandleV1, objects.size()> handles{};
        struct Roots { const CabbirdIl2CppApiV1& api; decltype(handles)& handles;
            ~Roots() { for (auto h : handles) if (h) api.il2cpp_gchandle_free(h); } } roots{api, handles};
        for (std::size_t i{}; i < objects.size(); ++i) {
            objects[i] = Make(r, names[i]);
            if (!objects[i]) throw std::runtime_error("ProtoFactory.Get");
            handles[i] = api.il2cpp_gchandle_new(objects[i], false);
            if (!handles[i]) throw std::runtime_error("il2cpp_gchandle_new");
        }
        const auto [state, move, item, position] = objects;
        if (Read<std::uintptr_t>(reinterpret_cast<std::uintptr_t>(state) + packet.objectClass) != packet.stateClass)
            throw std::runtime_error("objectClass");
        auto* list = Field<Object*>(r, move, "<moves>k__BackingField", "System.Collections.Generic.List<Protocal.Cs.MoveItem>");
        if (!list) throw std::runtime_error("MoveMsg.moves is null");
        const auto* add = r.FindMethodBySignature(api.il2cpp_object_get_class(list), "Add", {"Protocal.Cs.MoveItem"});
        if (!add || r.TypeName(api.il2cpp_method_get_return_type(add)) != "System.Void") throw std::runtime_error("List<MoveItem>.Add");
        void* args[]{item}; Invoke(r, add, list, args);
        auto* array = Field<Object*>(r, list, "_items", "Protocal.Cs.MoveItem[]");
        const auto listAddress = reinterpret_cast<std::uintptr_t>(list), arrayAddress = reinterpret_cast<std::uintptr_t>(array);
        packet.arrayHeader = static_cast<std::uint32_t>(r.ArrayElementBase());
        Object* first{};
        if (!packet.arrayHeader || Read<std::int32_t>(listAddress + packet.listCount) != 1 ||
            Read<Object*>(listAddress + packet.listItems) != array || !r.ArrayReferenceAt(array, 0, &first) || first != item ||
            Read<Object*>(arrayAddress + packet.arrayHeader) != item ||
            Read<std::uintptr_t>(arrayAddress + packet.arrayLength) != api.il2cpp_array_length(array)) throw std::runtime_error("List<MoveItem>");
        std::uint64_t value = 0x123456789ABCULL;
        void* uuidArgs[]{&value};
        Invoke(r, Resolve(r, "Protocal.Cs", "MoveItem", "set_uuid", "System.Void", false, {"System.UInt64"}), item, uuidArgs);
        const auto itemAddress = reinterpret_cast<std::uintptr_t>(item) + packet.itemUuid;
        if (Read<std::uint8_t>(itemAddress + packet.optionalHas) != 1 ||
            Read<std::uint64_t>(itemAddress + packet.optionalWideValue) != value) throw std::runtime_error("Nullable<UInt64>");
        std::int32_t coordinate = -123456;
        void* coordinateArgs[]{&coordinate};
        Invoke(r, Resolve(r, "Protocal.Cs", "Position", "set_x", "System.Void", false, {"System.Int32"}), position, coordinateArgs);
        const auto positionAddress = reinterpret_cast<std::uintptr_t>(position) + packet.axes[0];
        if (Read<std::uint8_t>(positionAddress + packet.optionalHas) != 1 ||
            Read<std::int32_t>(positionAddress + packet.optionalValue) != coordinate) throw std::runtime_error("Nullable<Int32>");
    }
    struct Scene { std::int32_t id{}; Object* control{}; bool prepared{}; };
    Object* Control(const Runtime& r) const {
        const auto& api = r.Functions();
        auto* handle = Invoke(r, getControl);
        if (!handle) return nullptr;
        auto* entity = Invoke(r, getEntity, handle);
        if (!entity || !api.il2cpp_class_is_assignable_from(aliveClass, api.il2cpp_object_get_class(entity))) return nullptr;
        return Invoke(r, getNetwork, entity);
    }
    std::int32_t CurrentMap(const Runtime& r) const {
        if (!Value<bool>(r, Invoke(r, worldCreated))) return 0;
        auto* world = Invoke(r, getWorld);
        return world ? Value<std::int32_t>(r, Invoke(r, getMap, world)) : 0;
    }
    Scene Ready(const Runtime& r, std::int32_t id) const {
        if (!id) return {};
        auto* world = Invoke(r, getWorld);
        if (!world) return {};
        auto* scene = Invoke(r, getScene);
        auto* map = scene ? Field<Object*>(r, scene, "map", "Azur.Gameplay.World.Service.Map.MapService") : nullptr;
        const bool prepared = map && Value<bool>(r, Invoke(r, worldStarted, world)) &&
            Value<bool>(r, Invoke(r, scenePrepared, map));
        return {id, Control(r), prepared};
    }
    void Begin(const Runtime& r, const Scene& scene) {
        mapId = scene.id;
        scanning = true;
        const auto& api = r.Functions();
        network = api.il2cpp_gchandle_new(scene.control, false);
        uuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
        auto* proxy = Invoke(r, getServiceProxy);
        auto* services = Field<Object*>(r, proxy, "m_ServiceData", "System.Collections.Generic.Dictionary<System.Type,IService>");
        if (!services) throw std::runtime_error("ServiceProxy.m_ServiceData is null");
        const auto* getItem = r.FindMethodBySignature(api.il2cpp_object_get_class(services), "get_Item", {"System.Type"});
        auto* serviceClass = r.FindClassAnyImage("", "StateUpdateService");
        if (!getItem || !serviceClass || r.TypeName(api.il2cpp_method_get_return_type(getItem)) != "IService")
            throw std::runtime_error("ServiceProxy.StateUpdateService");
        auto* serviceType = api.il2cpp_type_get_object(api.il2cpp_class_get_type(serviceClass));
        void* serviceArgs[]{serviceType};
        auto* service = Invoke(r, getItem, services, serviceArgs);
        if (!service || api.il2cpp_object_get_class(service) != serviceClass) throw std::runtime_error("StateUpdateService");
        stateService = api.il2cpp_gchandle_new(service, false);
        if (!network || !stateService || !uuid) throw std::runtime_error("MoveNetwork.UUID");
        gameThread = GetCurrentThreadId();
        active.store(this, std::memory_order_release);
        const CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION, sendAddress,
            reinterpret_cast<void*>(&Send), StringView("rarity-scan-fast.prescan")};
        if (!Succeeded(hooks->create(hooks->user, &request, &original, &hook))) {
            active.store(nullptr, std::memory_order_release);
            throw std::runtime_error("cabbird.interop.hook.create");
        }
        startedAt = Clock::now();
        Arm(r);
    }
    void Encode(const Runtime& r, Point position) {
        void* args[]{&position};
        auto* value = Invoke(r, toServerPosition, nullptr, args);
        if (!value) throw std::runtime_error("ProtoHelper.ToServerPos");
        const auto& api = r.Functions();
        const auto root = api.il2cpp_gchandle_new(value, false);
        if (!root) throw std::runtime_error("il2cpp_gchandle_new Position");
        struct Root { const CabbirdIl2CppApiV1& api; CabbirdIl2CppGCHandleV1 handle;
            ~Root() { api.il2cpp_gchandle_free(handle); } } guard{api, root};
        encoded = {Value<std::int32_t>(r, Invoke(r, positionX, value)),
            Value<std::int32_t>(r, Invoke(r, positionY, value)), Value<std::int32_t>(r, Invoke(r, positionZ, value))};
    }
    // Asks the game to send a state update now, instead of at its own pace.
    void Report(const Runtime& r) {
        const auto& api = r.Functions();
        auto* movement = network ? api.il2cpp_gchandle_get_target(network) : nullptr;
        if (!movement) throw std::runtime_error("MoveNetwork target is unavailable");
        auto* service = stateService ? api.il2cpp_gchandle_get_target(stateService) : nullptr;
        if (!service) throw std::runtime_error("StateUpdateService target is unavailable");
        auto* proxy = Invoke(r, getServiceProxy);
        if (!proxy) throw std::runtime_error("ServiceProxy.Instance is unavailable");
        Invoke(r, markDirty, movement);
        void* args[]{service};
        Invoke(r, requestUpdate, proxy, args);
    }
    void Arm(const Runtime& r) {
        if (index < areas.size()) Encode(r, areas[index]);
        sent = false;
        areaAnswered = false;
        armedAt = Clock::now();
        Report(r);
    }
    using SendFunction = void(CABBIRD_CALL*)(Object*, std::int32_t, const Method*);
    static void CABBIRD_CALL Send(Object* message, std::int32_t channel, const Method* method) noexcept {
        auto* self = active.load(std::memory_order_acquire);
        if (!self) return;
        CabbirdGenerationHandleV1 lease{};
        if (!Succeeded(self->hooks->begin_callback(self->hooks->user, self->hook, &lease))) return;
        struct Lease { Impl& self; CabbirdGenerationHandleV1 handle;
            ~Lease() { static_cast<void>(self.hooks->end_callback(self.hooks->user, handle)); } } guard{*self, lease};
        try {
            // Only prepared packet memory is touched here. IL2CPP calls stay in
            // the synchronous Game callback that drives Tick/Cleanup.
            if (GetCurrentThreadId() == self->gameThread && self->scanning && !self->suspended &&
                !self->packetFailed.load()) {
                const auto result = detail::ProcessReport(*self->core, self->packet,
                    reinterpret_cast<std::uintptr_t>(message), self->opcode, static_cast<std::uint32_t>(self->mapId),
                    self->uuid, self->index < self->areas.size(), self->encoded);
                if (result == detail::PacketResult::Replaced) {
                    if (!self->sent) self->reportedAt = Clock::now();
                    self->sent = true; self->needsRestore = true;
                }
                if (result == detail::PacketResult::Observed) self->needsRestore = false;
                if (result == detail::PacketResult::Failed) self->packetFailed.store(true);
            }
        } catch (...) { self->packetFailed.store(true); }
        try { reinterpret_cast<SendFunction>(self->original)(message, channel, method); }
        catch (...) { self->packetFailed.store(true); }
    }
    void Finish(const Runtime& r, bool restore) {
        scanning = false;
        if (hook.id) {
            const auto status = hooks->release(hooks->user, hook);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) {
                auto detail = "cabbird.interop.hook.release code=" + std::to_string(status.code);
                if (status.message.data && status.message.size) detail += " " + std::string(status.message.data, status.message.size);
                throw std::runtime_error(detail);
            }
            hook = {};
            active.store(nullptr, std::memory_order_release);
        }
        // The hook is gone, so this report carries the real position.
        if (restore && needsRestore) {
            try {
                const auto current = Ready(r, CurrentMap(r));
                if (current.id == mapId && current.control && Value<std::uint64_t>(r, Invoke(r, getUuid, current.control)) == uuid)
                    Report(r);
            } catch (const std::exception& error) {
                throw std::runtime_error(std::string("position report restore: ") + error.what());
            }
        }
        const auto& api = r.Functions();
        if (network) { api.il2cpp_gchandle_free(network); network = {}; }
        if (stateService) { api.il2cpp_gchandle_free(stateService); stateService = {}; }
        areas.clear();
        index = 0;
        sent = needsRestore = suspended = false;
        packetFailed.store(false);
        cleanupError.clear();
    }
    void Tick(const Runtime& r, std::size_t answers) {
        if (!scanning) return;
        const auto now = Clock::now();
        // The count before the first tick is the baseline, not an answer.
        if (!primed) { primed = true; lastAnswers = answers; }
        const auto current = CurrentMap(r);
        if (current != mapId) { End(r, Phase::MapChanged, true); return; }
        const auto scene = Ready(r, current);
        // Loading and cutscenes take the character away for a moment; the pass
        // waits and goes on from the same area.
        if (!scene.prepared || !scene.control) {
            if (!suspended) pausedAt = now;
            suspended = true;
            if (now - pausedAt >= kControlTimeout) {
                Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "character control unavailable for 8s");
                End(r, Phase::ControlTimeout, true);
            }
            return;
        }
        const auto controlUuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
        if (controlUuid != uuid) {
            const auto& api = r.Functions();
            auto replacement = api.il2cpp_gchandle_new(scene.control, false);
            if (!replacement) throw std::runtime_error("MoveNetwork.UUID");
            api.il2cpp_gchandle_free(network);
            network = replacement; uuid = controlUuid;
            suspended = true;
        }
        if (suspended) {
            suspended = false;
            lastAnswers = answers;
            Arm(r);
            return;
        }
        if (packetFailed.load()) throw std::runtime_error("cabbird.core.read_memory/write_memory");
        if (index == areas.size() && !needsRestore) {
            const auto total = areas.size();
            const auto seconds = std::chrono::duration_cast<std::chrono::milliseconds>(now - startedAt).count() / 1000.0;
            if (End(r, Phase::Complete, false)) {
                char buffer[160]{};
                std::snprintf(buffer, sizeof(buffer), "%zu areas in %.1f s, %zu answered", total, seconds, answered);
                Log(CABBIRD_CORE_LOG_LEVEL_V1_INFO, buffer);
            }
            return;
        }
        if (answers != lastAnswers) {
            lastAnswers = answers;
            answeredAt = now;
            if (sent && !areaAnswered) { areaAnswered = true; ++answered; }
        }
        if (index < areas.size() && sent) {
            const auto quietSince = (std::max)(reportedAt, areaAnswered ? answeredAt : reportedAt);
            if ((now - reportedAt >= kMinDwell && now - quietSince >= kQuiet) || now - reportedAt >= kMaxDwell) {
                ++index;
                Arm(r);
            }
        } else if (now - armedAt >= kReportTimeout) {
            throw std::runtime_error("no matching position report within 8s (CSProtoStateUpdate)");
        } else if (!sent) {
            Report(r);
        }
    }
};

std::atomic<Prescan::Impl*> Prescan::Impl::active{};

Prescan::Prescan(const Host& host, const Profile* profile, std::string profileError)
    : impl_(std::make_unique<Impl>(host, profile, std::move(profileError))) {}
Prescan::~Prescan() = default;

bool Prescan::Available() const noexcept { return impl_->available; }
const std::string& Prescan::Unavailable() const noexcept { return impl_->initializationError; }
float Prescan::Radius() const noexcept { return impl_->radius; }

bool Prescan::Start(const Runtime& r, std::vector<Point> areas) noexcept {
    auto& s = *impl_;
    if (!s.available || s.scanning || s.outcome.phase == Phase::CleanupPending || areas.empty()) return false;
    try {
        s.Bind(r);
        const auto scene = s.Ready(r, s.CurrentMap(r));
        if (!scene.prepared || !scene.control) throw std::runtime_error("the map or the controlled character is not ready");
        s.areas = std::move(areas);
        s.index = s.answered = 0;
        s.primed = false;
        s.outcome = {};
        s.Begin(r, scene);
        char buffer[96]{};
        std::snprintf(buffer, sizeof(buffer), "map %d, %zu areas, radius %.0f m", s.mapId, s.areas.size(), s.radius);
        s.Log(CABBIRD_CORE_LOG_LEVEL_V1_INFO, buffer);
        return true;
    } catch (const std::exception& error) {
        s.Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("failed to start: ") + error.what());
    } catch (...) {
        s.Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "failed to start");
    }
    s.End(r, Phase::Failed, true);
    return false;
}

void Prescan::Tick(const Runtime& r, std::size_t answers) noexcept {
    try { impl_->Tick(r, answers); return; }
    catch (const std::exception& error) { impl_->Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, std::string("failed: ") + error.what()); }
    catch (...) { impl_->Log(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "failed"); }
    if (impl_->scanning) impl_->End(r, Phase::Failed, true);
}

void Prescan::Cancel(const Runtime& r) noexcept {
    if (impl_->scanning || impl_->outcome.phase == Phase::CleanupPending) impl_->End(r, Phase::Cancelled, true);
}

CabbirdStatusV1 Prescan::Cleanup(const Runtime& r) noexcept {
    try { impl_->Finish(r, true); impl_->outcome = {}; return Ok(); }
    catch (const std::exception& error) { impl_->LogCleanupFailure(error.what()); }
    catch (...) { impl_->LogCleanupFailure("unknown exception"); }
    return {CABBIRD_STATUS_V1_FAILED, 0, StringView(impl_->cleanupError)};
}

Progress Prescan::Snapshot() const noexcept {
    return impl_->scanning ? impl_->Current(Phase::Running) : impl_->outcome;
}
bool Prescan::Running() const noexcept { return impl_->scanning; }
bool Prescan::Stopped() const noexcept { return !impl_->hook.id && !impl_->network && !impl_->stateService; }

} // namespace rarityscan::prescan

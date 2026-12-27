#include "map_scan.hpp"
#include "map_scan_geometry.hpp"
#include "map_scan_packet.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"
#include <atomic>
#include <chrono>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>

namespace special_kibo {
using namespace cabbird::sdk;
using Runtime = il2cpp::Context;
using Object = CabbirdIl2CppObjectV1;
using Method = CabbirdMethodInfoV1;
using Clock = std::chrono::steady_clock;
using Position = detail::Position;

struct MapScan::Impl {
    static std::atomic<Impl*> active;
    const Localizer& text;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdHookServiceV1* hooks{};
    detail::PacketLayout packet;
    std::uint32_t radius{};
    bool available{}, bound{}, scanning{}, collecting{}, suspended{}, sent{}, needsRestore{};
    std::string initializationError, bindingError, cleanupError;
    Clock::time_point nextBindAttempt{};
    std::atomic_bool packetFailed{};
    std::int32_t lastMap{}, mapId{};
    std::int32_t autoScanMap{};
    Clock::time_point autoScanAt{};
    std::uint64_t uuid{};
    DWORD gameThread{};
    std::uint16_t opcode{};
    CabbirdGenerationHandleV1 hook{};
    std::uintptr_t original{};
    CabbirdIl2CppGCHandleV1 network{}, worldMap{}, stateService{};
    CabbirdIl2CppClassV1* aliveClass{};
    const Method *worldCreated{}, *getWorld{}, *worldStarted{}, *getMap{}, *getScene{}, *scenePrepared{},
        *getHeroControl{}, *getEntity{}, *getNetwork{}, *getUuid{}, *getWorldMap{}, *getIds{}, *getDynamicIds{},
        *getPosition{}, *fillMoveInfo{}, *markDirty{}, *getServiceProxy{}, *requestUpdate{},
        *toServerPosition{}, *factory{}, *positionX{}, *positionY{}, *positionZ{};
    std::uintptr_t sendAddress{};
    std::vector<std::int32_t> ids;
    std::vector<Position> points, centers;
    std::optional<detail::CoveragePlanner> planner;
    Position origin;
    std::size_t cursor{}, index{}, unresolved{};
    ScanSnapshot outcome{};
    ScanPhase pendingPhase{};
    Clock::time_point pausedAt{};
    std::array<std::int32_t, 3> encoded{};
    Clock::time_point armedAt{}, reportedAt{};

    ScanSnapshot Progress(ScanPhase phase) const noexcept {
        return {phase, mapId, (std::min)(index, centers.size()), centers.size(), unresolved};
    }
    bool End(const Runtime& r, ScanPhase phase, bool restore) noexcept {
        if (outcome.phase != ScanPhase::CleanupPending) {
            outcome = Progress(phase);
            pendingPhase = phase;
        }
        try {
            Finish(r, restore);
            outcome.phase = pendingPhase;
            return true;
        } catch (const std::exception& error) { LogCleanupFailure(error.what()); }
        catch (...) { LogCleanupFailure("unknown exception"); }
        outcome.phase = ScanPhase::CleanupPending;
        return false;
    }
    template<class T> static const T* Query(const Host& host, std::string_view id) {
        const auto service = host.Query<T>(id);
        return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
    }
    Impl(const Host& host, const Localizer& localizer) : text(localizer) {
        core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        try {
            if (!core || !core->read_memory || !core->write_memory || !core->log ||
                !metadata || !metadata->resolve_method || !metadata->resolve_instance_field ||
                !hooks || !hooks->create || !hooks->release || !hooks->begin_callback || !hooks->end_callback)
                throw std::runtime_error("cabbird.interop.hook");
            auto profile = LoadProfile(host, "compatibility.profile.json",
                {"ap", "GameAssembly.dll", "il2cpp", "special-kibo-map-scan-v1"});
            if (!profile) throw std::runtime_error(profile.error());
            const auto& p = profile.value();
            packet.objectClass = p.Value("objectClass", 64, alignof(void*));
            packet.listCount = p.Value("listCount", 256, alignof(std::int32_t));
            packet.listItems = p.Value("listItems", 256, alignof(void*));
            packet.arrayLength = p.Value("arrayLength", 128, alignof(void*));
            packet.optionalHas = p.Value("optionalHas", 7);
            packet.optionalValue = p.Value("optionalValue", 4, alignof(std::int32_t));
            packet.optionalWideValue = p.Value("optionalWideValue", 8, alignof(std::uint64_t));
            radius = p.Value("coverageRadiusMeters", 1000);
            if (!radius) throw std::runtime_error("coverageRadiusMeters");
            available = true;
        } catch (const std::exception& error) { initializationError = error.what(); LogFailure(initializationError); }
        catch (...) { initializationError = "CABBIRD_STATUS_V1_FAILED"; LogFailure(initializationError); }
    }
    void LogFailure(std::string_view detail) const {
        if (!core || !core->log) return;
        const std::array args{detail};
        core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(text.Format(
            "log.scan-failed", "Special Kibo map scan failed: {0}", args)));
    }
    void LogCleanupFailure(std::string_view detail) noexcept {
        try {
            if (cleanupError == detail) return;
            cleanupError = detail;
            if (!core || !core->log) return;
            const std::array<std::string_view, 1> args{cleanupError};
            core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(text.Format(
                "log.scan-cleanup-failed", "Special Kibo scan cleanup failed: {0}", args)));
        } catch (...) {}
    }
    void LogSummary(bool finished) const {
        const auto scene = std::to_string(mapId);
        const auto count = std::to_string(finished ? outcome.total : centers.size());
        if (finished && outcome.unresolved) {
            const auto missing = std::to_string(outcome.unresolved);
            const std::array<std::string_view, 3> partial{scene, count, missing};
            core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text.Format(
                "log.scan-partial", "Map {0}: {1} areas scanned, {2} points without coordinates", partial)));
            return;
        }
        const std::array<std::string_view, 2> args{scene, count};
        core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(finished
            ? text.Format("log.scan-complete", "Special Kibo map scan completed: map {0}, {1} areas", args)
            : text.Format("log.scan-started", "Special Kibo map scan started: map {0}, {1} areas", args)));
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
        const char* result, bool isStatic, std::initializer_list<const char*> args = {}, std::uintptr_t* address = nullptr) const {
        const std::string type = *ns ? std::string(ns) + "." + cls : cls;
        std::vector<CabbirdStringViewV1> parameters;
        for (auto* arg : args) parameters.push_back(StringView(arg));
        const CabbirdUnityMethodRequestV1 request{sizeof(request), static_cast<std::uint32_t>(isStatic ? CABBIRD_UNITY_METHOD_V1_STATIC : CABBIRD_UNITY_METHOD_V1_INSTANCE),
            StringView("GameAssembly.dll"), StringView(type), StringView(name), StringView(result), parameters.data(), parameters.size()};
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
        getHeroControl = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityManager", "get_ControllingHeroEntity", "Lens.Gameplay.Modules.BigWorld.EntityHandle", true);
        getEntity = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "EntityHandle", "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity", false);
        getNetwork = Resolve(r, "Lens.Gameplay.Modules.BigWorld", "AliveEntity", "get_moveNetwork", "Lens.Gameplay.Modules.BigWorld.Service.MoveNetwork", false);
        getUuid = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "get_UUID", "System.UInt64", false);
        fillMoveInfo = Resolve(r, "Lens.Gameplay.Modules.BigWorld.Service", "MoveNetwork", "FillMoveInfo", "System.Void", false, {"Protocal.Cs.MoveInfo"});
        getWorldMap = Resolve(r, "Lens.Gameplay.Modules.Azur", "AzurWorld", "get_WorldMapMgr", "Azur.Gameplay.World.WorldMapMgr", true);
        getPosition = Resolve(r, "Azur.Gameplay.World", "WorldMapMgr", "GetWorldMapCreatePos", "System.Boolean", false, {"System.Int32", "UnityEngine.Vector3&"});
        getIds = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "GetObjectsIdByType", "System.Collections.Generic.List<System.Int32>", false, {"System.Int32", "Lens.Gameplay.Modules.Azur.EWorldObjectType"});
        getDynamicIds = Resolve(r, "Azur.Gameplay.World.Service.Map", "MapService", "GetObjectsIdByTypeFromRebornPos", "System.Collections.Generic.List<System.Int32>", false, {"Lens.Gameplay.Modules.Azur.EWorldObjectType"});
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
    struct Scene { std::int32_t id{}; Object* map{}; Object* control{}; bool prepared{}; Object* entity{}; };
    Object* Control(const Runtime& r, Object** selectedEntity = nullptr) const {
        const auto& api = r.Functions();
        // The generic controlling entity becomes a mount while riding. Resolve its rider instead.
        auto* handle = Invoke(r, getHeroControl);
        if (!handle) return nullptr;
        auto* entity = Invoke(r, getEntity, handle);
        if (!entity || !api.il2cpp_class_is_assignable_from(aliveClass, api.il2cpp_object_get_class(entity))) return nullptr;
        if (selectedEntity) *selectedEntity = entity;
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
        Object* entity{};
        auto* control = Control(r, &entity);
        return {id, map, control, prepared, entity};
    }
    void AppendIds(const Runtime& r, Object* list) {
        // ServerMap.GetDynamicObjectsIdByType returns null for an empty type.
        if (!list) return;
        const auto& api = r.Functions();
        const auto count = Field<std::int32_t>(r, list, "_size", "System.Int32");
        if (count < 0 || count > 30000) throw std::runtime_error("List<Int32>._size");
        if (!count) return;
        auto* array = Field<Object*>(r, list, "_items", "System.Int32[]");
        if (!array || api.il2cpp_array_length(array) < static_cast<std::uint32_t>(count))
            throw std::runtime_error("List<Int32>._items is null or shorter than _size");
        const auto begin = ids.size(); ids.resize(begin + count);
        if (!Succeeded(core->read_memory(core->user, reinterpret_cast<std::uintptr_t>(array) + packet.arrayHeader,
            {reinterpret_cast<std::uint8_t*>(ids.data() + begin), count * sizeof(std::int32_t)}))) throw std::runtime_error("List<Int32>._items");
    }
    void LogEntity(const Runtime& r, Object* entity) const {
        const auto& api = r.Functions();
        const auto type = r.TypeName(api.il2cpp_class_get_type(api.il2cpp_object_get_class(entity)));
        const std::array<std::string_view, 1> args{type};
        core->log(core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(text.Format(
            "log.scan-entity", "Special Kibo scan entity: {0}", args)));
    }
    void Begin(const Runtime& r, const Scene& scene) {
        mapId = lastMap = scene.id;
        scanning = collecting = true;
        const auto& api = r.Functions();
        network = api.il2cpp_gchandle_new(scene.control, false);
        uuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
        LogEntity(r, scene.entity);
        worldMap = api.il2cpp_gchandle_new(Invoke(r, getWorldMap), false);
        auto* proxy = Invoke(r, getServiceProxy);
        auto* services = Field<Object*>(r, proxy, "m_ServiceData", "System.Collections.Generic.Dictionary<System.Type,IService>");
        if (!services) throw std::runtime_error("ServiceProxy.m_ServiceData is null");
        const auto* getItem = r.FindMethodBySignature(api.il2cpp_object_get_class(services), "get_Item", {"System.Type"});
        auto* serviceClass = r.FindClassAnyImage("", "StateUpdateService");
        if (!getItem || !serviceClass || r.TypeName(api.il2cpp_method_get_return_type(getItem)) != "IService") throw std::runtime_error("ServiceProxy.StateUpdateService");
        auto* serviceType = api.il2cpp_type_get_object(api.il2cpp_class_get_type(serviceClass));
        void* serviceArgs[]{serviceType};
        auto* service = Invoke(r, getItem, services, serviceArgs);
        if (!service || api.il2cpp_object_get_class(service) != serviceClass) throw std::runtime_error("StateUpdateService");
        stateService = api.il2cpp_gchandle_new(service, false);
        if (!network || !worldMap || !stateService || !uuid) throw std::runtime_error("MoveNetwork.UUID");
        auto* info = Make(r, "MoveInfo");
        if (!info) throw std::runtime_error("ProtoFactory.Get MoveInfo");
        const auto root = api.il2cpp_gchandle_new(info, false);
        if (!root) throw std::runtime_error("il2cpp_gchandle_new MoveInfo");
        struct Root { const CabbirdIl2CppApiV1& api; CabbirdIl2CppGCHandleV1 handle;
            ~Root() { api.il2cpp_gchandle_free(handle); } } guard{api, root};
        void* args[]{info};
        Invoke(r, fillMoveInfo, scene.control, args);
        auto* position = Field<Object*>(r, info, "<pos>k__BackingField", "Protocal.Cs.Position");
        const auto* toClient = Resolve(r, "", "ProtoHelper", "ToClientPos", "UnityEngine.Vector3", true, {"Protocal.Cs.Position"});
        void* positionArgs[]{position};
        origin = Value<Position>(r, Invoke(r, toClient, nullptr, positionArgs));
        for (auto* name : {"FixedEnemies", "RandomEnemies"}) {
            auto type = Enum(r, "Lens.Gameplay.Modules.Azur", "EWorldObjectType", name, "Lens.Gameplay.Modules.Azur.EWorldObjectType");
            void* staticArgs[]{&mapId, &type}; AppendIds(r, Invoke(r, getIds, scene.map, staticArgs));
            void* dynamicArgs[]{&type}; AppendIds(r, Invoke(r, getDynamicIds, scene.map, dynamicArgs));
        }
        std::sort(ids.begin(), ids.end());
        ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    }
    void Encode(const Runtime& r, Position position) {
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
        if (index < centers.size()) Encode(r, centers[index]);
        sent = false;
        armedAt = Clock::now();
        Report(r);
    }
    void Collect(const Runtime& r) {
        if (!planner) {
            const auto deadline = Clock::now() + std::chrono::milliseconds(1);
            const auto& api = r.Functions();
            auto* owner = api.il2cpp_gchandle_get_target(worldMap);
            const auto begin = cursor;
            const auto end = (std::min)(cursor + 128, ids.size());
            // Complete at least one query; a managed call cannot be preempted.
            for (; cursor < end && (cursor == begin || Clock::now() < deadline); ++cursor) {
                auto id = ids[cursor]; Position position{}; void* args[]{&id, &position};
                if (!Value<bool>(r, Invoke(r, getPosition, owner, args))) { ++unresolved; continue; }
                if (!std::isfinite(position.x) || !std::isfinite(position.y) || !std::isfinite(position.z)) throw std::runtime_error("TDWorldmap.Position");
                points.push_back(position);
            }
            if (cursor < ids.size()) return;
            planner.emplace(std::move(points), static_cast<float>(radius), origin);
            return;
        }
        if (!planner->Step()) return;
        centers = planner->TakeCenters();
        planner.reset();
        if (centers.empty()) {
            LogFailure(text.Text("error.no-points", "Map coordinates are unavailable"));
            End(r, ScanPhase::NoPoints, false);
            return;
        }
        gameThread = GetCurrentThreadId();
        active.store(this, std::memory_order_release);
        const CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION, sendAddress,
            reinterpret_cast<void*>(&Send), StringView("special-kibo.map-scan")};
        if (const auto hs = hooks->create(hooks->user, &request, &original, &hook); !Succeeded(hs)) {
            active.store(nullptr, std::memory_order_release);
            std::string detail = "cabbird.interop.hook.create code=" + std::to_string(hs.code);
            if (hs.message.data && hs.message.size) detail += " " + std::string(hs.message.data, hs.message.size);
            throw std::runtime_error(detail);
        }
        LogSummary(false);
        collecting = false;
        Arm(r);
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
            // Hooks access prepared packet memory only. IL2CPP invocation stays
            // inside the synchronous Game callback supplied to Tick/Cleanup.
            if (GetCurrentThreadId() == self->gameThread && self->scanning && !self->collecting &&
                !self->suspended && !self->packetFailed.load()) {
                const auto result = detail::ProcessReport(*self->core, self->packet,
                    reinterpret_cast<std::uintptr_t>(message), self->opcode, self->mapId, self->uuid,
                    self->index < self->centers.size(), self->encoded);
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
    void Finish(const Runtime& r, bool refresh) {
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
        if (refresh && needsRestore) {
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
        if (worldMap) { api.il2cpp_gchandle_free(worldMap); worldMap = {}; }
        if (stateService) { api.il2cpp_gchandle_free(stateService); stateService = {}; }
        ids.clear(); points.clear(); centers.clear(); cursor = index = unresolved = 0;
        planner.reset();
        sent = needsRestore = collecting = suspended = false;
        packetFailed.store(false);
        cleanupError.clear();
        autoScanMap = 0;
    }
    void Tick(const Runtime& r, bool automatic, bool manual, bool markersReady) {
        if (manual || !automatic || !markersReady) autoScanMap = 0;
        if (outcome.phase == ScanPhase::CleanupPending) return;
        if (!available) {
            if (manual) { outcome.phase = ScanPhase::Failed; LogFailure(initializationError); }
            return;
        }
        if (!bound && !manual && Clock::now() < nextBindAttempt) return;
        Bind(r);
        bindingError.clear();
        const auto currentMap = CurrentMap(r);
        if (!currentMap) {
            if (scanning) End(r, ScanPhase::MapChanged, true);
            else if (manual) outcome = {ScanPhase::RequestFailed};
            lastMap = 0;
            autoScanMap = 0;
            return;
        }
        if (scanning && currentMap != mapId) {
            if (!End(r, ScanPhase::MapChanged, true)) return;
        }
        if (!scanning && !manual) {
            if (!automatic) { lastMap = currentMap; return; }
            if (currentMap == lastMap || !markersReady) { autoScanMap = 0; return; }
        }
        const auto scene = Ready(r, currentMap);
        // Temporary preparation/control gaps are not map visits. Keep a finished
        // map latched, and resume an unfinished route when control returns.
        if (!markersReady || !scene.prepared || !scene.control) {
            autoScanMap = 0;
            if (scanning) {
                if (!suspended) pausedAt = Clock::now();
                suspended = true;
                if (Clock::now() - pausedAt >= std::chrono::seconds(8)) {
                    LogFailure(text.Text("error.control", "Character control unavailable for 8s"));
                    End(r, ScanPhase::ControlTimeout, true);
                }
            }
            else if (manual) outcome = {ScanPhase::RequestFailed, scene.id};
            return;
        }
        if (scanning) {
            const auto controlUuid = Value<std::uint64_t>(r, Invoke(r, getUuid, scene.control));
            if (controlUuid != uuid) {
                const auto& api = r.Functions();
                auto replacement = api.il2cpp_gchandle_new(scene.control, false);
                if (!replacement) throw std::runtime_error("MoveNetwork.UUID");
                api.il2cpp_gchandle_free(network);
                network = replacement; uuid = controlUuid;
                LogEntity(r, scene.entity);
                suspended = true;
            }
        }
        if (suspended) {
            suspended = false;
            if (scanning && !collecting) Arm(r);
        }
        if (!scanning) {
            if (!manual) {
                const auto now = Clock::now();
                if (autoScanMap != currentMap) {
                    autoScanMap = currentMap;
                    autoScanAt = now + std::chrono::seconds(1);
                }
                if (now < autoScanAt) return;
            }
            autoScanMap = 0;
            Begin(r, scene);
        }
        if (collecting) { Collect(r); return; }
        if (packetFailed.load()) throw std::runtime_error("cabbird.core.read_memory/write_memory");
        if (index == centers.size() && !needsRestore) {
            const auto phase = unresolved ? ScanPhase::Partial : ScanPhase::Complete;
            if (End(r, phase, false)) LogSummary(true);
            return;
        }
        if (sent && Clock::now() - reportedAt >= std::chrono::milliseconds(70)) {
            ++index; Arm(r);
        }
        else if (Clock::now() - armedAt >= std::chrono::seconds(8))
            throw std::runtime_error(text.Text("error.report-timeout", "No matching position report within 8s (CSProtoStateUpdate)"));
        else if (!sent) Report(r);
    }
};

std::atomic<MapScan::Impl*> MapScan::Impl::active{};
MapScan::MapScan(const Host& host, const Localizer& text) : impl_(std::make_unique<Impl>(host, text)) {}
MapScan::~MapScan() = default;
void MapScan::Tick(const Runtime& r, bool automatic, bool manual, bool markersReady) noexcept {
    try { impl_->Tick(r, automatic, manual, markersReady); }
    catch (const std::exception& error) {
        try {
            if (impl_->bound || manual || impl_->bindingError != error.what()) impl_->LogFailure(error.what());
            if (!impl_->bound) {
                impl_->bindingError = error.what();
                impl_->nextBindAttempt = Clock::now() + std::chrono::seconds(2);
            }
        } catch (...) {}
        if (impl_->scanning || manual) impl_->End(r, ScanPhase::Failed, true);
    } catch (...) {
        try {
            if (impl_->bound || manual || impl_->bindingError != "CABBIRD_STATUS_V1_FAILED") impl_->LogFailure("CABBIRD_STATUS_V1_FAILED");
            if (!impl_->bound) {
                impl_->bindingError = "CABBIRD_STATUS_V1_FAILED";
                impl_->nextBindAttempt = Clock::now() + std::chrono::seconds(2);
            }
        } catch (...) {}
        if (impl_->scanning || manual) impl_->End(r, ScanPhase::Failed, true);
    }
}
void MapScan::Cancel(const Runtime& r) noexcept {
    if (impl_->scanning || impl_->outcome.phase == ScanPhase::CleanupPending)
        impl_->End(r, ScanPhase::Cancelled, true);
}
ScanSnapshot MapScan::Snapshot() const noexcept {
    if (!impl_->scanning) return impl_->outcome;
    return impl_->Progress(impl_->suspended ? ScanPhase::Suspended :
        impl_->collecting ? ScanPhase::Preparing : ScanPhase::Scanning);
}
CabbirdStatusV1 MapScan::Cleanup(const Runtime& r) noexcept {
    try { impl_->Finish(r, true); impl_->lastMap = 0; impl_->outcome = {}; return Ok(); }
    catch (const std::exception& error) { impl_->LogCleanupFailure(error.what()); }
    catch (...) { impl_->LogCleanupFailure("unknown exception"); }
    return {CABBIRD_STATUS_V1_FAILED, 0, StringView(impl_->cleanupError)};
}
bool MapScan::Stopped() const noexcept { return !impl_->hook.id && !impl_->network && !impl_->worldMap && !impl_->stateService; }
bool MapScan::InProgress() const noexcept { return impl_->scanning; }
} // namespace special_kibo

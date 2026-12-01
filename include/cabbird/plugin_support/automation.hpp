#pragma once

#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/il2cpp.hpp"
#include "cabbird/sdk/services/interop.h"
#include "cabbird/sdk/services/unity_metadata.h"

#include <algorithm>
#include <functional>
#include <map>
#include <string>
#include <vector>
#include <stdexcept>
#include <tuple>
#include <utility>

// Game-domain helpers for built-in automation. No game layout or borrowed API
// table survives a with_runtime callback; only runtime-owned metadata is cached.
namespace cabbird::plugins::automation {
using Object = CabbirdIl2CppObjectV1;
using Class = CabbirdIl2CppClassV1;
using Method = CabbirdMethodInfoV1;
using Runtime = sdk::il2cpp::Context;
using sdk::Ok;

inline void Require(bool condition, std::string_view operation) {
    if (!condition) throw std::runtime_error(std::string(operation));
}
inline bool ApiAvailable(const CabbirdIl2CppApiV1* api) {
    return api && api->struct_size >= sizeof(*api) && api->api_version == 1 &&
        api->il2cpp_class_get_methods && api->il2cpp_method_get_flags &&
        api->il2cpp_method_get_return_type && api->il2cpp_field_get_flags &&
        api->il2cpp_field_static_get_value && api->il2cpp_runtime_invoke &&
        api->il2cpp_gchandle_new && api->il2cpp_gchandle_get_target && api->il2cpp_gchandle_free;
}

class Root final {
public:
    Root(const Runtime& runtime, Object* object) : api_(&runtime.Functions()) {
        if (object) { handle_ = api_->il2cpp_gchandle_new(object, false); Require(handle_ != nullptr, "GC root unavailable"); }
    }
    Root(Root&& other) noexcept : api_(other.api_), handle_(std::exchange(other.handle_, nullptr)) {}
    Root(const Root&) = delete;
    Root& operator=(const Root&) = delete;
    ~Root() { if (handle_) api_->il2cpp_gchandle_free(handle_); }
    Object* get() const { return handle_ ? api_->il2cpp_gchandle_get_target(handle_) : nullptr; }
private:
    const CabbirdIl2CppApiV1* api_;
    CabbirdIl2CppGCHandleV1 handle_{};
};

class Metadata final {
public:
    Class* Find(const Runtime& r, std::string_view full) {
        const auto key = std::string(full);
        if (auto it = classes_.find(key); it != classes_.end()) return it->second;
        const auto dot = full.rfind('.');
        const auto ns = dot == full.npos ? std::string{} : std::string(full.substr(0, dot));
        const auto name = std::string(full.substr(dot == full.npos ? 0 : dot + 1));
        auto* cls = r.FindClassAnyImage(ns.c_str(), name.c_str());
        Require(cls != nullptr, key + " type unavailable");
        classes_.emplace(key, cls);
        return cls;
    }
    const Method* Resolve(const Runtime& r, Class* cls, const char* name, const char* result,
                          std::initializer_list<const char*> parameters = {}, bool isStatic = false) {
        std::vector<std::string> types;
        for (const auto* type : parameters) types.emplace_back(type);
        const auto key = std::make_tuple(cls, std::string(name), std::string(result), types, isStatic);
        if (auto it = methods_.find(key); it != methods_.end()) return it->second;
        const auto& api = r.Functions();
        const Method* found{};
        for (auto* owner = cls; owner && !found; owner = api.il2cpp_class_get_parent(owner)) {
            void* iterator{};
            while (const auto* method = api.il2cpp_class_get_methods(owner, &iterator)) {
                if (std::strcmp(api.il2cpp_method_get_name(method), name) ||
                    api.il2cpp_method_get_param_count(method) != types.size() ||
                    r.TypeName(api.il2cpp_method_get_return_type(method)) != result) continue;
                std::uint32_t implementation{};
                if (((api.il2cpp_method_get_flags(method, &implementation) & 0x10u) != 0) != isStatic) continue;
                bool matches = true;
                for (std::uint32_t i{}; i < types.size(); ++i)
                    if (r.TypeName(api.il2cpp_method_get_param(method, i)) != types[i]) { matches = false; break; }
                if (matches) { Require(!found, std::string(name) + " method is ambiguous"); found = method; }
            }
        }
        Require(found != nullptr, std::string(name) + " method shape unavailable");
        methods_.emplace(key, found);
        return found;
    }
    const Method* Member(const Runtime& r, Object* object, const char* name, const char* result,
                         std::initializer_list<const char*> parameters = {}) {
        Require(object != nullptr, std::string(name) + " receiver unavailable");
        return Resolve(r, r.Functions().il2cpp_object_get_class(object), name, result, parameters);
    }
    Object* CollectionValues(const Runtime& r, Object* dictionary) {
        auto* cls = r.Functions().il2cpp_object_get_class(dictionary);
        const auto* candidate = r.FindMethod(cls, "get_Values", 0);
        Require(candidate != nullptr, "Dictionary values unavailable");
        const auto result = r.TypeName(r.Functions().il2cpp_method_get_return_type(candidate));
        return Invoke(r, Resolve(r, cls, "get_Values", result.c_str()), dictionary);
    }
    Object* Invoke(const Runtime& r, const Method* method, Object* object = nullptr, void** args = nullptr) {
        Object* result{};
        Require(r.Invoke(method, object, args, &result), "Native managed invocation failed");
        return result;
    }
    template<class T> T Unbox(const Runtime& r, Object* boxed, const char* expected) {
        Require(boxed && Name(r, boxed) == expected, std::string(expected) + " result shape unavailable");
        const auto* data = r.Functions().il2cpp_object_unbox(boxed);
        Require(data != nullptr, "Boxed result storage unavailable");
        T value{}; std::memcpy(&value, data, sizeof(value)); return value;
    }
    template<class T> T Value(const Runtime& r, Object* object, const char* method, const char* type,
                              std::initializer_list<const char*> parameters = {}, void** args = nullptr) {
        return Unbox<T>(r, Invoke(r, Member(r, object, method, type, parameters), object, args), type);
    }
    std::string Name(const Runtime& r, Object* object) const {
        return object ? r.TypeName(r.Functions().il2cpp_class_get_type(r.Functions().il2cpp_object_get_class(object))) : std::string{};
    }
    template<class T> T Field(const Runtime& r, Object* object, const char* name, const char* type) {
        Require(object != nullptr, std::string(name) + " field receiver unavailable");
        auto* field = r.FindField(r.Functions().il2cpp_object_get_class(object), name);
        Require(field && !(r.Functions().il2cpp_field_get_flags(field) & 0x10u) &&
            r.TypeName(r.Functions().il2cpp_field_get_type(field)) == type, std::string(name) + " field shape unavailable");
        // field_get_value owns layout and storage addressing, including boxed structs.
        T value{}; r.Functions().il2cpp_field_get_value(object, field, &value); return value;
    }
    template<class T> T StaticField(const Runtime& r, const char* owner, const char* name, const char* type) {
        auto* field = r.FindField(Find(r, owner), name);
        Require(field && (r.Functions().il2cpp_field_get_flags(field) & 0x10u) &&
            r.TypeName(r.Functions().il2cpp_field_get_type(field)) == type, std::string(name) + " static field shape unavailable");
        T value{}; r.Functions().il2cpp_field_static_get_value(field, &value); return value;
    }
    // Snapshot before firing actions: native interactions and graph outputs can
    // remove entries from the source collection synchronously.
    std::vector<Root> List(const Runtime& r, Object* list, const char* element) {
        return SelectList(r, list, element, [](Object*) { return true; });
    }
    template<class Select> std::vector<Root> SelectList(const Runtime& r, Object* list, const char* element, Select select) {
        std::vector<Root> result;
        if (!list) return result;
        Root held(r, list);
        const auto count = Value<std::int32_t>(r, held.get(), "get_Count", "System.Int32");
        Require(count >= 0 && count <= 16384, "Managed list count is out of bounds");
        const auto* item = Member(r, held.get(), "get_Item", element, {"System.Int32"});
        for (std::int32_t i{}; i < count; ++i) {
            void* args[]{&i};
            auto* object = Invoke(r, item, held.get(), args);
            // Classification is read-only. The rooted list owns every element
            // until selection is finished; only selected entries need roots for
            // the following native actions, which may mutate the source list.
            if (select(object)) result.emplace_back(r, object);
        }
        return result;
    }
    std::vector<Root> Enumerate(const Runtime& r, Object* collection, const char* element) {
        std::vector<Root> result;
        if (!collection) return result;
        Root held(r, collection);
        // Enumerator return types are closed generic runtime identities. Validate
        // the selected zero-argument method, then its complete result shape too.
        auto* cls = r.Functions().il2cpp_object_get_class(held.get());
        const auto* candidate = r.FindMethod(cls, "GetEnumerator", 0);
        Require(candidate != nullptr, "GetEnumerator unavailable");
        const auto returned = r.TypeName(r.Functions().il2cpp_method_get_return_type(candidate));
        Root enumerator(r, Invoke(r, Resolve(r, cls, "GetEnumerator", returned.c_str()), held.get()));
        Require(enumerator.get() != nullptr, "Enumerator unavailable");
        auto* enumClass = r.Functions().il2cpp_object_get_class(enumerator.get());
        const auto* move = Resolve(r, enumClass, "MoveNext", "System.Boolean");
        const auto* current = Resolve(r, enumClass, "get_Current", element);
        const auto* parent = r.Functions().il2cpp_class_get_parent(enumClass);
        const bool valueType = parent && r.TypeName(r.Functions().il2cpp_class_get_type(const_cast<Class*>(parent))) == "System.ValueType";
        const auto receiver = [&]() {
            return valueType ? reinterpret_cast<Object*>(r.Functions().il2cpp_object_unbox(enumerator.get())) : enumerator.get();
        };
        while (Unbox<bool>(r, Invoke(r, move, receiver()), "System.Boolean")) {
            Require(result.size() < 4096, "Managed enumeration is out of bounds");
            result.emplace_back(r, Invoke(r, current, receiver()));
        }
        return result;
    }
private:
    std::map<std::string, Class*> classes_;
    using Key = std::tuple<Class*, std::string, std::string, std::vector<std::string>, bool>;
    std::map<Key, const Method*> methods_;
};

struct Vec3 { float x{}, y{}, z{}; };
static_assert(sizeof(Vec3) == 12);
inline bool InDistance(Vec3 point, const CabbirdUnityPlayerSnapshotV1& player, float distance) {
    if (!PlayerValid(player) || !std::isfinite(distance)) return false;
    const double values[]{point.x, point.y, point.z};
    if (!ValidVector(values)) return false;
    double squared{};
    for (int i{}; i < 3; ++i) { const auto d = values[i] - player.position[i]; squared += d * d; }
    return squared <= static_cast<double>(distance) * distance;
}

constexpr auto kInteraction = "Azur.Gameplay.World.WorldInteract.WorldInteractObject";
constexpr auto kAction = "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase";
constexpr auto kManager = "Azur.Gameplay.World.WorldInteract.WorldInteractManager";

// Repairs retain the native button path; loot can use its measured radius while
// preserving native action, battle, invoker and animation checks.
class Interactions final {
public:
    template<class Accept> bool Run(Metadata& m, const Runtime& r, const CabbirdUnityPlayerSnapshotV1& player,
                                   float distance, Accept accept, bool extendedDistance = false,
                                   std::int32_t* dispatchedSid = nullptr,
                                   int defaultMode = 0,
                                   std::function<bool(CabbirdIl2CppObjectV1*, std::string_view)> objectAccept = {},
                                   bool hitCollections = false) {
        if (!PlayerValid(player)) return false;
        const auto* blocked = m.Resolve(r, m.Find(r, "Lens.Gameplay.Modules.Azur.WorldAdapter"),
            "IsBlockBattleByUI", "System.Boolean", {}, true);
        if (m.Unbox<bool>(r, m.Invoke(r, blocked), "System.Boolean")) return false;
        const auto* getter = m.Resolve(r, m.Find(r, "Lens.Gameplay.Modules.Azur.AzurWorld"),
            "get_InteractMgr", kManager, {}, true);
        Root manager(r, m.Invoke(r, getter));
        if (!manager.get()) return false;
        Root dictionary(r, m.Field<Object*>(r, manager.get(), "m_AllWorldInteracts",
            "System.Collections.Generic.Dictionary<System.Int32,Azur.Gameplay.World.WorldInteract.WorldInteractObject>"));
        if (!dictionary.get()) return false;
        auto objects = m.Enumerate(r, m.CollectionValues(r, dictionary.get()), kInteraction);
        // A chest also registers a hint object of its own. It is only a fallback: the game drops it
        // beyond a fixed distance, and the object types know nothing about unloaded scenes.
        std::vector<Vec3> chestHints;
        if (defaultMode == 1) {
            for (const auto& candidate : objects) {
                auto* hint = candidate.get();
                if (!hint) continue;
                Root hintAction(r, m.Invoke(r, m.Member(r, hint, "GetAction", kAction), hint));
                if (!hintAction.get()) continue;
                if (m.Name(r, hintAction.get()).find("ChestTipsAction") == std::string::npos) continue;
                chestHints.push_back(m.Value<Vec3>(r, hint, "GetWorldPosition", "UnityEngine.Vector3"));
            }
        }
        std::optional<NativeState> state;
        // Hint/default actions can remain registered after a successful native
        // call. Rotate the start so they cannot starve other loaded pickups.
        for (std::size_t step{}; step < objects.size(); ++step) {
            const auto index = (nextObject_ + step) % objects.size();
            auto* object = objects[index].get();
            if (!object) continue;
            if (!m.Value<bool>(r, object, "get_IsEnabled", "System.Boolean") ||
                (!extendedDistance && !m.Value<bool>(r, object, "get_CanTrigger", "System.Boolean")))
                continue;
            const auto point = m.Value<Vec3>(r, object, "GetWorldPosition", "UnityEngine.Vector3");
            if (!InDistance(point, player, distance)) continue;
            Root action(r, m.Invoke(r, m.Member(r, object, "GetAction", kAction), object));
            if (!action.get()) continue;
            const auto actionName = m.Name(r, action.get());
            if (!accept(actionName)) continue;
            const auto name = m.Name(r, action.get());
            // The same object is not asked again right away: a chest or a reward page answers by
            // opening something, and asking again on every tick makes its window flicker.
            const auto objectSid = m.Value<std::int32_t>(r, object, "GetSID", "System.Int32");
            // The same object is not asked again for a moment: a chest answers by opening something,
            // and asking again on every tick makes its window flicker. The gathering nodes keep their
            // own, much shorter rhythm.
            const auto dispatchCooldown = name.ends_with(".HitCollectionAction") ? 300 : 3000;
            if (objectSid == lastDispatchSid_ && GetTickCount64() - lastDispatchTick_ < dispatchCooldown)
                continue;
            if (name == "Azur.Gameplay.World.WorldInteract.DefaultWorldInteractAction") {
                if (!m.Value<bool>(r, object, "get_HasInteractionAction", "System.Boolean")) continue;
                if (defaultMode == 1) {
                    // The object type is the primary answer; the hint is the safety net for chests
                    // whose object type is not in the list.
                    bool isChest = objectAccept && objectAccept(object, actionName);
                    for (std::size_t hintIndex{}; !isChest && hintIndex < chestHints.size(); ++hintIndex) {
                        const auto& hint = chestHints[hintIndex];
                        const auto dx = hint.x - point.x;
                        const auto dy = hint.y - point.y;
                        const auto dz = hint.z - point.z;
                        if (dx * dx + dy * dy + dz * dz <= distance * distance) isChest = true;
                    }
                    if (!isChest) continue;
                }
            }
            // A node that needs one hit with the gathering tool answers its own button only by
            // starting the process: the damage step is asked from the unit behind it, and the server
            // decides the outcome.
            if (hitCollections && name.ends_with(".HitCollectionAction")) {
                if (!m.Value<bool>(r, object, "get_CanTrigger", "System.Boolean")) continue;
                // The server only accepts a hit from inside the gathering range, so asking from the
                // pickup distance of the plugin would only be dropped.
                const auto reach = std::min<double>(distance, 5.0);
                if (!InDistance(point, player, reach)) continue;
                auto sid = m.Value<std::int32_t>(r, object, "GetSID", "System.Int32");
                const auto now = GetTickCount64();
                if (sid == lastHitSid_ && now - lastHitTick_ < 300) continue;
                // The unit behind the node is asked by its map object id, while the interaction itself
                // carries an id of its own, so both are tried.
                std::vector<std::int32_t> ids;
                if (auto* host = m.Invoke(r, m.Member(r, object, "get_Host", kHost), object)) {
                    if (auto* entity = m.Invoke(r, m.Member(r, host, "GetWorldEntity",
                                                            "Lens.Gameplay.Modules.BigWorld.WorldEntity"),
                                                host)) {
                        auto worldId = m.Value<std::int32_t>(r, entity, "GetWorldGuid", "System.Int32");
                        if (worldId > 0) ids.push_back(worldId);
                    }
                }
                ids.push_back(sid);
                bool hit{};
                for (const auto candidate : ids) {
                    if (hit) break;
                    for (const char* getter : {"GetBreakableItem", "GetBreakableItemByGuid"}) {
                        const auto* getUnit = m.Member(r, action.get(), getter,
                                                       "Azur.Gameplay.Units.World.BreakableItem",
                                                       {"System.Int32"});
                        if (getUnit == nullptr) continue;
                        auto mapId = candidate;
                        void* unitArgs[]{&mapId};
                        Root unit(r, m.Invoke(r, getUnit, action.get(), unitArgs));
                        if (!unit.get()) continue;
                        const auto* destroy = m.Member(r, unit.get(), "OnDamageToDestroy", "System.Void",
                                                       {"UnityEngine.Vector3"});
                        if (destroy == nullptr) continue;
                        auto aim = point;
                        void* destroyArgs[]{&aim};
                        Root ignored(r, m.Invoke(r, destroy, unit.get(), destroyArgs));
                        hit = true;
                        break;
                    }
                }
                if (!hit) continue;
                lastHitSid_ = sid;
                lastHitTick_ = now;
                // The rotation stays where it is: the same node is wanted again as soon as its
                // cooldown allows, while the cooldown itself lets the other objects be seen.
                lastDispatchSid_ = sid;
                lastDispatchTick_ = GetTickCount64();
                if (dispatchedSid) *dispatchedSid = sid;
                return true;
            }
            // Do not overlap an animation/callback already owned by the game.
            if (m.Field<std::int32_t>(r, action.get(), "m_InteractAnimProcessID", "System.Int32") != -1) continue;
            auto sid = m.Value<std::int32_t>(r, object, "GetSID", "System.Int32");
            if (extendedDistance) {
                if (!state) state = ReadNativeState(m, r);
                if (!ReadyAtDistance(m, r, object, action.get(), *state)) continue;
                PrepareClick(m, r, object);
                void* args[]{&clickReason_};
                // The manager button path rejects the short-range active set.
                // The object's native event retains invoker/status, animation,
                // lifecycle-version checks and the graph's interaction callback.
                m.Invoke(r, click_, object, args);
                nextObject_ = (index + 1) % objects.size();
                lastDispatchSid_ = sid;
                lastDispatchTick_ = GetTickCount64();
                if (dispatchedSid) *dispatchedSid = sid;
                return true;
            }
            void* args[]{&sid};
            if (m.Value<bool>(r, manager.get(), "TryTriggerButtonClick", "System.Boolean", {"System.Int32"}, args)) {
                nextObject_ = (index + 1) % objects.size();
                lastDispatchSid_ = sid;
                lastDispatchTick_ = GetTickCount64();
                if (dispatchedSid) *dispatchedSid = sid;
                return true;
            }
        }
        return false;
    }
private:
    static constexpr auto kData = "Azur.Gameplay.World.WorldInteract.WorldInteractData";
    static constexpr auto kHost = "Azur.Gameplay.World.WorldInteract.WorldInteractHost";
    static constexpr auto kInvoker = "Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker";
    static constexpr auto kStatus = "Azur.Gameplay.World.WorldInteract.PlayerInteractStatus";
    static constexpr auto kReason = "Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason";
    static constexpr auto kEntityHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    struct NativeState { std::int32_t playerStatus{}; bool battle{}; };
    static NativeState ReadNativeState(Metadata& m, const Runtime& r) {
        NativeState state;
        const auto* status = m.Resolve(r, m.Find(r, kInvoker), "GetPlayerStatus", kStatus, {}, true);
        state.playerStatus = m.Unbox<std::int32_t>(r, m.Invoke(r, status), kStatus);
        const auto* control = m.Resolve(r, m.Find(r, "Lens.Gameplay.Modules.BigWorld.EntityManager"),
            "get_ControllingEntity", kEntityHandle, {}, true);
        Root entity(r, m.Invoke(r, control));
        Require(entity.get() && m.Name(r, entity.get()) == kEntityHandle, "Controlling entity handle unavailable");
        auto* value = r.Functions().il2cpp_object_unbox(entity.get());
        Require(value != nullptr, "Controlling entity handle storage unavailable");
        const auto* battle = m.Resolve(r, m.Find(r, "Lens.Gameplay.Modules.BigWorld.BattleManager"),
            "IsInBattle", "System.Boolean", {kEntityHandle}, true);
        void* args[]{value};
        state.battle = m.Unbox<bool>(r, m.Invoke(r, battle, nullptr, args), "System.Boolean");
        return state;
    }
    static bool ReadyAtDistance(Metadata& m, const Runtime& r, Object* object, Object* action, NativeState state) {
        Root host(r, m.Invoke(r, m.Member(r, object, "get_Host", kHost), object));
        if (!host.get() || !m.Value<bool>(r, host.get(), "IsHostValid", "System.Boolean")) return false;
        Root data(r, m.Invoke(r, m.Member(r, object, "get_Data", kData), object));
        if (!data.get()) return false;
        // CanTrigger's first parameter is the spatial predicate. Supply the
        // already measured configured radius, rather than the collision cache.
        bool inRange = true;
        void* actionArgs[]{&inRange, data.get()};
        if (!m.Value<bool>(r, action, "CanTrigger", "System.Boolean", {"System.Boolean", kData}, actionArgs)) return false;
        void* battleArgs[]{&state.battle};
        if (!m.Value<bool>(r, object, "IsBattleStatusValid", "System.Boolean", {"System.Boolean"}, battleArgs)) return false;
        void* statusArgs[]{&state.playerStatus};
        return m.Value<bool>(r, object, "IsActionInvokerInvokable", "System.Boolean", {kStatus}, statusArgs);
    }
    void PrepareClick(Metadata& m, const Runtime& r, Object* object) {
        if (click_) return;
        const auto& api = r.Functions();
        Require(api.il2cpp_type_get_object && api.il2cpp_string_new, "Interaction enum APIs unavailable");
        const auto* click = m.Member(r, object, "TriggerInteractEvt", "System.Void", {kReason});
        Root type(r, api.il2cpp_type_get_object(api.il2cpp_method_get_param(click, 0)));
        Root name(r, api.il2cpp_string_new("BtnClick"));
        Require(type.get() && name.get(), "Interaction reason metadata unavailable");
        const auto* parse = m.Resolve(r, m.Find(r, "System.Enum"), "Parse", "System.Object",
            {"System.Type", "System.String"}, true);
        void* args[]{type.get(), name.get()};
        clickReason_ = m.Unbox<std::int32_t>(r, m.Invoke(r, parse, nullptr, args), kReason);
        click_ = click;
    }
    const Method* click_{};
    std::int32_t clickReason_{};
    std::size_t nextObject_{};
    // One hit per node per moment: the same node would otherwise be asked on every tick.
    // The object that was dispatched last, so it is not asked again while the game answers it.
    std::int32_t lastDispatchSid_{};
    std::uint64_t lastDispatchTick_{};
    std::int32_t lastHitSid_{};
    std::uint64_t lastHitTick_{};
};

struct Hook final {
    std::uintptr_t original{};
    CabbirdGenerationHandleV1 handle{};
    CabbirdStatusV1 Release(const CabbirdHookServiceV1* hooks) {
        if (!handle.id) return Ok();
        const auto status = hooks->release(hooks->user, handle);
        if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) { handle = {}; original = 0; return Ok(); }
        return status;
    }
};
class HookLease final {
public:
    HookLease(const CabbirdHookServiceV1* hooks, CabbirdGenerationHandleV1 hook) : hooks_(hooks) {
        held_ = Succeeded(hooks_->begin_callback(hooks_->user, hook, &lease_));
    }
    ~HookLease() { if (held_) static_cast<void>(hooks_->end_callback(hooks_->user, lease_)); }
    explicit operator bool() const { return held_; }
private:
    const CabbirdHookServiceV1* hooks_;
    CabbirdGenerationHandleV1 lease_{};
    bool held_{};
};
inline std::uintptr_t Native(const CabbirdUnityMetadataServiceV1* metadata, const char* owner,
                             const char* method, const char* result,
                             std::initializer_list<const char*> parameters = {}) {
    std::vector<CabbirdStringViewV1> types;
    for (const auto* type : parameters) types.push_back(StringView(type));
    CabbirdUnityMethodRequestV1 request{sizeof(request), CABBIRD_UNITY_METHOD_V1_INSTANCE,
        StringView("GameAssembly.dll"), StringView(owner), StringView(method), StringView(result), types.data(), types.size()};
    CabbirdUnityMethodResultV1 output{sizeof(output)};
    const auto status = metadata->resolve_method(metadata->user, &request, &output);
    Require(Succeeded(status) && output.address, std::string(owner) + '.' + method + " native entry unavailable");
    return output.address;
}
inline void Install(const CabbirdHookServiceV1* hooks, Hook& slot, std::uintptr_t target, void* detour, const char* label) {
    CabbirdHookRequestV1 request{sizeof(request), CABBIRD_HOOK_V1_FUNCTION, target, detour, StringView(label)};
    const auto status = hooks->create(hooks->user, &request, &slot.original, &slot.handle);
    Require(Succeeded(status) && slot.original && slot.handle.id, "Host refused automation hook");
}
inline bool HooksAvailable(const CabbirdHookServiceV1* hooks) {
    return hooks && hooks->create && hooks->release && hooks->begin_callback && hooks->end_callback;
}

class WindowFrame final {
public:
    WindowFrame(const CabbirdWindowServiceV1* windows, CabbirdGenerationHandleV1 handle)
        : windows_(windows), handle_(handle) {
        Require(Succeeded(windows_->begin(windows_->user, handle_, 0, &visible_)), "Window begin failed");
    }
    ~WindowFrame() { static_cast<void>(windows_->end(windows_->user, handle_)); }
    explicit operator bool() const { return visible_ != 0; }
private:
    const CabbirdWindowServiceV1* windows_;
    CabbirdGenerationHandleV1 handle_;
    std::int32_t visible_{};
};
} // namespace cabbird::plugins::automation

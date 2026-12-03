#include "cabbird/plugin_support/automation.hpp"
#include <cstring>
#include <unordered_set>
#include <vector>

namespace {
namespace sdk = cabbird::sdk;
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using sdk::StringView;
using sdk::Succeeded;
constexpr auto kId = "cabbird.auto-loot";
constexpr float kMaximumGather = 40.f;
constexpr float kMaximumDistance = 200.f;

struct Settings {
    int enabled{};
    float distance{kMaximumDistance};
    // Chopping and mining reach further than a pickup, so they have their own slider.
    float gatherDistance{12.f};
    // Chests, collections, astraxioms and every default interaction. The last one is off: it is
    // the switch that also clicks what is not a chest.
    std::array<int, 4> categories{1, 1, 1, 0};
    bool operator==(const Settings&) const = default;
};
// Written by hand: an older build stored five switches, and the fourth one (chest hints) is gone.
// Reading it by meaning keeps the switches a player already chose instead of resetting them.
void to_json(Json& j, const Settings& s) {
    j = {{"enabled", s.enabled}, {"distance", s.distance}, {"gatherDistance", s.gatherDistance},
         {"categories", s.categories}};
}
void from_json(const Json& j, Settings& s) {
    s.enabled = j.value("enabled", s.enabled);
    s.distance = j.value("distance", s.distance);
    s.gatherDistance = j.value("gatherDistance", 12.f);
    const auto found = j.find("categories");
    if (found == j.end() || !found->is_array()) return;
    const auto& stored = *found;
    if (stored.size() == 4) {
        for (std::size_t index{}; index < 4; ++index) s.categories[index] = stored[index].get<int>();
    } else if (stored.size() == 5) {
        // 0 chests, 1 collections, 2 astraxioms, 3 chest hints (dropped), 4 all default interactions.
        s.categories[0] = stored[0].get<int>();
        s.categories[1] = stored[1].get<int>();
        s.categories[2] = stored[2].get<int>();
        s.categories[3] = stored[4].get<int>();
    }
}
Json Schema() {
    return ObjectSchema({{"enabled", ToggleSchema()}, {"distance", NumberSchema(1, kMaximumDistance)},
        {"categories", ArraySchema(4, ToggleSchema())}, {"gatherDistance", NumberSchema(1, kMaximumGather)}});
}
bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Range(s.distance, 1, kMaximumDistance) && std::all_of(s.categories.begin(), s.categories.end(), Toggle);
}
// The two plain classes are the ones the plugin has always taken; world chests arrive as the
// default class instead, and chest-specific classes all end with `ChestAction`.
constexpr auto kCollectionAction = "Azur.Gameplay.World.WorldInteract.SimpleCollectionAction";
constexpr auto kAstraxiomAction = "Azur.Gameplay.World.WorldInteract.PickupAstraxiomAction";
constexpr auto kDefaultAction = "Azur.Gameplay.World.WorldInteract.DefaultWorldInteractAction";
bool EndsWith(std::string_view text, std::string_view suffix) {
    return text.size() >= suffix.size() && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}
bool Accept(const Settings& s, std::string_view action) {
    // A gathering node answers a hit rather than a button, but it is collected all the same.
    if (action == kCollectionAction || action.ends_with(".HitCollectionAction")) return s.categories[1] != 0;
    if (action == kAstraxiomAction) return s.categories[2] != 0;
    // The default class carries the world chests as well as the plain interactions, so both the
    // chest switch and the "all default interactions" switch reach it.
    if (action == kDefaultAction) return s.categories[0] != 0 || s.categories[3] != 0;
    // A chest that answers by opening a reward page asks the player to choose, so it is left to the
    // player: clicking it only makes its window appear again and again.
    for (const char* ui : {"RandomChestAction", "DungeonChestAction", "WorldBossChestAction",
                           "SuYaDungeonChestAction"}) {
        if (EndsWith(action, ui)) return false;
    }
    // Enemy chests have a class of their own, and the plain ones end with `ChestAction`.
    if (EndsWith(action, "ChestAction") || EndsWith(action, "ChestEnemyAction"))
        return s.categories[0] != 0;
    return false;
}
// Chests are told apart from the other default interactions by the map's own object type, the same
// way the Collectibles plugin does it: every chest kind is asked for the ids of its objects in the
// current scene, so neither a hint object nor a distance is involved.
// Tells a chest interaction apart from the other default interactions of the world. Four readings
// answer it, cheapest first, because the game names a chest differently depending on how it was
// spawned: by the id of its map object, by the type of the unit behind it, by standing on the place
// of a known chest, or by the model name its objects carry.
class ChestObjects final {
public:
    bool Bind(Metadata& m, const Runtime& r) {
        const auto& api = r.Functions();
        auto* kinds = m.Find(r, "Lens.Gameplay.Modules.Azur.EWorldObjectType");
        auto* local = m.Find(r, "Azur.Gameplay.World.Service.Map.LocalMap");
        auto* object = m.Find(r, "Azur.Gameplay.World.WorldInteract.WorldInteractObject");
        auto* host = m.Find(r, "Azur.Gameplay.World.WorldInteract.WorldInteractHost");
        auto* entity = m.Find(r, "Lens.Gameplay.Modules.BigWorld.WorldEntity");
        auto* scene = m.Find(r, "Lens.Gameplay.Modules.Azur.AzurWorld");
        if (!kinds || !local || !object || !host || !entity || !scene) return false;
        byType_ = m.Resolve(r, local, "GetObjectsIdByType", kIntList,
                            {"Lens.Gameplay.Modules.Azur.EWorldObjectType"}, false);
        host_ = m.Resolve(r, object, "get_Host", "Azur.Gameplay.World.WorldInteract.WorldInteractHost", {}, false);
        entity_ = m.Resolve(r, host, "GetWorldEntity", "Lens.Gameplay.Modules.BigWorld.WorldEntity", {}, false);
        guid_ = m.Resolve(r, entity, "GetWorldGuid", "System.Int32", {}, false);
        service_ = m.Resolve(r, scene, "get_service", "Azur.Gameplay.World.Service.SceneService", {}, true);
        if (!byType_ || !host_ || !entity_ || !guid_ || !service_) return false;
        for (const char* name : {"Chest", "ChestWooden", "ChestSilver", "ChestIron", "ChestGold",
                                 "PuzzleChestItem", "ChestEnemies"}) {
            auto* field = api.il2cpp_class_get_field_from_name(kinds, name);
            if (field == nullptr) continue;
            std::int32_t value{};
            api.il2cpp_field_static_get_value(field, &value);
            types_.push_back(value);
        }
        ready_ = !types_.empty();
        return ready_;
    }
    bool Ready() const { return ready_; }
    void Refresh(Metadata& m, const Runtime& r) {
        ids_.clear();
        auto* sceneService = m.Invoke(r, service_, nullptr, nullptr);
        if (sceneService == nullptr) return;
        auto* map = m.Field<CabbirdIl2CppObjectV1*>(r, sceneService, "map",
                                                    "Azur.Gameplay.World.Service.Map.MapService");
        if (map == nullptr) return;
        auto* local = m.Field<CabbirdIl2CppObjectV1*>(r, map, "m_Local",
                                                     "Azur.Gameplay.World.Service.Map.LocalMap");
        if (local == nullptr) return;
        const auto& api = r.Functions();
        for (const auto type : types_) {
            auto argument = type;
            void* args[]{&argument};
            auto* list = m.Invoke(r, byType_, local, args);
            if (list == nullptr) continue;
            const auto size = m.Field<std::int32_t>(r, list, "_size", "System.Int32");
            auto* items = m.Field<CabbirdIl2CppObjectV1*>(r, list, "_items", "System.Int32[]");
            if (items == nullptr) continue;
            const auto* base =
                reinterpret_cast<const std::uint8_t*>(items) + api.il2cpp_array_object_header_size();
            for (std::int32_t index{}; index < size && index < 4096; ++index) {
                std::int32_t id{};
                std::memcpy(&id, base + static_cast<std::size_t>(index) * sizeof(std::int32_t), sizeof(id));
                if (id > 0) ids_.insert(id);
            }
        }
        if (placesLocal_ == reinterpret_cast<std::uintptr_t>(local)) return;
        // The place of an object does not change while the scene stays, so one walk per scene is
        // enough. Both calls are taken by name only: the return type of `get_MapMgr` does not match
        // the name the metadata carries, so a shape-checked resolve refuses it.
        places_.clear();
        placesLocal_ = reinterpret_cast<std::uintptr_t>(local);
        auto* world = m.Find(r, "Lens.Gameplay.Modules.Azur.AzurWorld");
        auto* getMapMgr = world != nullptr
            ? api.il2cpp_class_get_method_from_name(world, "get_MapMgr", 0)
            : nullptr;
        auto* mapClass = m.Find(r, "Azur.Gameplay.World.WorldMapMgr");
        const auto* place = mapClass != nullptr
            ? api.il2cpp_class_get_method_from_name(mapClass, "GetWorldMapCreatePos", 2)
            : nullptr;
        if (getMapMgr == nullptr || place == nullptr) return;
        CabbirdIl2CppObjectV1* exception = nullptr;
        auto* manager = api.il2cpp_runtime_invoke(getMapMgr, nullptr, nullptr, &exception);
        if (manager == nullptr || exception != nullptr) return;
        for (const auto id : ids_) {
            if (places_.size() >= 256) break;
            auto value = id;
            std::array<float, 3> position{};
            void* arguments[]{&value, position.data()};
            exception = nullptr;
            auto* boxed = api.il2cpp_runtime_invoke(place, manager, arguments, &exception);
            if (boxed == nullptr || exception != nullptr) continue;
            if (!*static_cast<bool*>(api.il2cpp_object_unbox(boxed))) continue;
            places_.push_back({position[0], position[1], position[2]});
        }
    }
    // The map object the interaction belongs to, or 0 when the game cannot name one.
    std::int32_t IdOf(Metadata& m, const Runtime& r, CabbirdIl2CppObjectV1* interaction) const {
        if (interaction == nullptr) return 0;
        auto* host = m.Invoke(r, host_, interaction, nullptr);
        if (host == nullptr) return 0;
        auto* entity = m.Invoke(r, entity_, host, nullptr);
        if (entity == nullptr) return 0;
        return m.Value<std::int32_t>(r, entity, "GetWorldGuid", "System.Int32");
    }
    bool Contains(std::int32_t id) const { return id > 0 && ids_.count(id) != 0; }
    // Some interactions carry a unit id instead of a map object id. The unit registry can answer for
    // them: a unit is a chest when its object type is one of the chest kinds.
    bool MatchesUnit(Metadata& m, const Runtime& r, std::int32_t id) const {
        if (id <= 0) return false;
        CabbirdIl2CppObjectV1* unit = nullptr;
        if (!FindUnit(m, r, id, unit) || unit == nullptr) return false;
        std::int32_t objectType{};
        auto* typeField = r.Functions().il2cpp_class_get_field_from_name(
            r.Functions().il2cpp_object_get_class(unit), "ObjectType");
        if (typeField == nullptr) return false;
        r.Functions().il2cpp_field_get_value(unit, typeField, &objectType);
        return std::find(types_.begin(), types_.end(), objectType) != types_.end();
    }
    // True when the place is the place of a chest object of this scene.
    bool NearChest(const std::array<double, 3>& point, double radius) const {
        for (const auto& place : places_) {
            const auto dx = place[0] - point[0];
            const auto dy = place[1] - point[1];
            const auto dz = place[2] - point[2];
            if (dx * dx + dy * dy + dz * dz <= radius * radius) return true;
        }
        return false;
    }
    // The four readings, with their answer kept for a moment: the model name walk costs several
    // Unity calls and the unit registry walk costs a dictionary, and neither changes every frame.
    bool MatchesAny(Metadata& m, const Runtime& r, CabbirdIl2CppObjectV1* interaction,
                    std::string* reason = nullptr) {
        const auto sid = m.Value<std::int32_t>(r, interaction, "GetSID", "System.Int32");
        const auto now = GetTickCount64();
        if (const auto found = cache_.find(sid); found != cache_.end() && now - found->second.second < 5000) {
            if (reason != nullptr) *reason = found->second.first ? "cached" : "";
            return found->second.first;
        }
        const auto id = IdOf(m, r, interaction);
        std::string why;
        bool chest{};
        if (Contains(id)) { chest = true; why = "map-id"; }
        else if (MatchesUnit(m, r, id)) { chest = true; why = "unit"; }
        else {
            const auto point = m.Value<Vec3>(r, interaction, "GetWorldPosition", "UnityEngine.Vector3");
            if (NearChest({point.x, point.y, point.z}, 2.5)) { chest = true; why = "place"; }
            else if (NamedAsChest(m, r, interaction)) { chest = true; why = "name"; }
        }
        if (cache_.size() < 256) cache_[sid] = {chest, now};
        if (reason != nullptr) *reason = why;
        return chest;
    }
    // True when the interaction or the objects under it are named after a chest model.
    bool NamedAsChest(Metadata& m, const Runtime& r, CabbirdIl2CppObjectV1* interaction) const {
        CabbirdIl2CppObjectV1* host = m.Invoke(r, host_, interaction, nullptr);
        if (host == nullptr) return false;
        const auto& api = r.Functions();
        auto* goField = api.il2cpp_class_get_field_from_name(api.il2cpp_object_get_class(host), "m_Go");
        if (goField == nullptr) return false;
        CabbirdIl2CppObjectV1* gameObject = nullptr;
        api.il2cpp_field_get_value(host, goField, &gameObject);
        if (gameObject == nullptr) return false;
        if (ObjectName(r, gameObject).find("hest") != std::string::npos) return true;
        const auto* getTransform = api.il2cpp_class_get_method_from_name(
            api.il2cpp_object_get_class(gameObject), "get_transform", 0);
        if (getTransform == nullptr) return false;
        CabbirdIl2CppObjectV1* exception = nullptr;
        auto* transform = api.il2cpp_runtime_invoke(getTransform, gameObject, nullptr, &exception);
        if (transform == nullptr || exception != nullptr) return false;
        auto* transformClass = api.il2cpp_object_get_class(transform);
        const auto* getCount = api.il2cpp_class_get_method_from_name(transformClass, "get_childCount", 0);
        const auto* getChild = api.il2cpp_class_get_method_from_name(transformClass, "GetChild", 1);
        if (getCount == nullptr || getChild == nullptr) return false;
        exception = nullptr;
        auto* boxed = api.il2cpp_runtime_invoke(getCount, transform, nullptr, &exception);
        if (boxed == nullptr || exception != nullptr) return false;
        auto count = *static_cast<std::int32_t*>(api.il2cpp_object_unbox(boxed));
        if (count > 8) count = 8;
        for (std::int32_t index{}; index < count; ++index) {
            void* args[]{&index};
            exception = nullptr;
            auto* child = api.il2cpp_runtime_invoke(getChild, transform, args, &exception);
            if (child == nullptr || exception != nullptr) continue;
            if (ObjectName(r, child).find("hest") != std::string::npos) return true;
        }
        return false;
    }
private:
    static constexpr auto kIntList = "System.Collections.Generic.List<System.Int32>";
    static std::string ObjectName(const Runtime& r, CabbirdIl2CppObjectV1* object) {
        const auto& api = r.Functions();
        const auto* getName = api.il2cpp_class_get_method_from_name(
            api.il2cpp_object_get_class(object), "get_name", 0);
        if (getName == nullptr) return {};
        CabbirdIl2CppObjectV1* exception = nullptr;
        auto* text = api.il2cpp_runtime_invoke(getName, object, nullptr, &exception);
        if (text == nullptr || exception != nullptr) return {};
        const auto length = api.il2cpp_string_length(text);
        auto* chars = api.il2cpp_string_chars(text);
        std::string out;
        for (std::int32_t index{}; chars != nullptr && index < length && index < 64; ++index) {
            const auto code = chars[index];
            out.push_back(code < 0x80 ? static_cast<char>(code) : '?');
        }
        return out;
    }
    bool FindUnit(Metadata& m, const Runtime& r, std::int32_t id, CabbirdIl2CppObjectV1*& unit) const {
        const auto& api = r.Functions();
        auto* world = m.Find(r, "Lens.Gameplay.Modules.Azur.AzurWorld");
        if (world == nullptr) return false;
        auto* managerField = api.il2cpp_class_get_field_from_name(world, "<worldUnitMgr>k__BackingField");
        if (managerField == nullptr) return false;
        CabbirdIl2CppObjectV1* manager = nullptr;
        api.il2cpp_field_static_get_value(managerField, &manager);
        if (manager == nullptr) return false;
        auto* dictField = api.il2cpp_class_get_field_from_name(
            api.il2cpp_object_get_class(manager), "m_ValidUnitDict");
        if (dictField == nullptr) return false;
        CabbirdIl2CppObjectV1* dictionary = nullptr;
        api.il2cpp_field_get_value(manager, dictField, &dictionary);
        if (dictionary == nullptr) return false;
        auto* dictionaryClass = api.il2cpp_object_get_class(dictionary);
        auto* countField = api.il2cpp_class_get_field_from_name(dictionaryClass, "_count");
        auto* entriesField = api.il2cpp_class_get_field_from_name(dictionaryClass, "_entries");
        if (countField == nullptr || entriesField == nullptr) return false;
        std::int32_t count{};
        api.il2cpp_field_get_value(dictionary, countField, &count);
        CabbirdIl2CppObjectV1* entries = nullptr;
        api.il2cpp_field_get_value(dictionary, entriesField, &entries);
        if (entries == nullptr || count <= 0) return false;
        const auto* base =
            reinterpret_cast<const std::uint8_t*>(entries) + api.il2cpp_array_object_header_size();
        const auto wanted = static_cast<std::uint64_t>(id);
        for (std::int32_t row{}; row < count; ++row) {
            // Dictionary entry of a ulong key: hash, next, key, value.
            const auto* item = base + static_cast<std::size_t>(row) * 24;
            std::int32_t hash{};
            std::uint64_t key{};
            CabbirdIl2CppObjectV1* candidate = nullptr;
            std::memcpy(&hash, item, sizeof(hash));
            std::memcpy(&key, item + 8, sizeof(key));
            std::memcpy(&candidate, item + 16, sizeof(candidate));
            if (hash < 0 || candidate == nullptr || key != wanted) continue;
            unit = candidate;
            return true;
        }
        return false;
    }
    const CabbirdMethodInfoV1* byType_{};
    const CabbirdMethodInfoV1* host_{};
    const CabbirdMethodInfoV1* entity_{};
    const CabbirdMethodInfoV1* guid_{};
    const CabbirdMethodInfoV1* service_{};
    std::vector<std::int32_t> types_;
    std::unordered_set<std::int32_t> ids_;
    std::vector<std::array<double, 3>> places_;
    std::unordered_map<std::int32_t, std::pair<bool, std::uint64_t>> cache_;
    std::uintptr_t placesLocal_{};
    bool ready_{};
};
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    sdk::Localizer text;
    ConfigStore config;
    Settings settings;
    std::atomic<std::shared_ptr<const Settings>> options;
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV1* il2cpp{};
    const CabbirdUnityMetadataServiceV1* metadata{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdHookServiceV1* hooks{};
    const CabbirdWindowServiceV1* windows{};
    CabbirdGenerationHandleV1 window{};
    Metadata methods;
    ChestObjects chests;
    bool chestsTried{};
    ULONGLONG chestsNext{};
    Interactions interactions;
    Hook update;
    std::atomic<bool> running{}, updated{};
    ULONGLONG next{};
    ULONGLONG reportNext{};
    std::mutex logMutex;
    std::string lastFailure;
};
std::atomic<Context*> g_active{};
void Failure(Context& c, std::string_view reason) {
    std::scoped_lock lock(c.logMutex);
    if (c.lastFailure == reason) return;
    c.lastFailure = reason;
    const auto line = std::string("Auto Loot: UNAVAILABLE: ") + std::string(reason);
    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(line));
}
using UpdateFn = void(CABBIRD_CALL*)(Object*, float, const Method*);
void CABBIRD_CALL InteractUpdate(Object* self, float delta, const Method* method) noexcept {
    try {
        auto* c = g_active.load(std::memory_order_acquire);
        if (!c) return;
        const HookLease lease(c->hooks, c->update.handle);
        if (!lease) return;
        reinterpret_cast<UpdateFn>(c->update.original)(self, delta, method);
        // Never borrow IL2CPP here or retain self across frames. on_update gets
        // the current world's manager afresh after its native update completed.
        if (c->running.load(std::memory_order_acquire)) c->updated.store(true, std::memory_order_release);
    } catch (...) {}
}
CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV1* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(ApiAvailable(api), "IL2CPP API unavailable");
        const Runtime runtime(*api);
        if (!c.update.handle.id) {
            const auto target = Native(c.metadata, kManager, "OnUpdate", "System.Void", {"System.Single"});
            Install(c.hooks, c.update, target, reinterpret_cast<void*>(&InteractUpdate), "cabbird.auto-loot.update");
        }
        if (!c.updated.exchange(false, std::memory_order_acq_rel)) return Ok();
        const auto options = c.options.load();
        if (!options || !options->enabled) return Ok();
        const auto player = ReadPlayer(c.player);
        if (!c.chests.Ready() && !c.chestsTried) {
            c.chestsTried = true;
            if (!c.chests.Bind(c.methods, runtime)) {
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    StringView("Auto Loot: the chest object types of the map are unavailable"));
            }
        }
        if (c.chests.Ready() && GetTickCount64() >= c.chestsNext) {
            c.chestsNext = GetTickCount64() + 2000;
            c.chests.Refresh(c.methods, runtime);

        }

        std::int32_t sid{};

        if (c.interactions.Run(c.methods, runtime, player, std::clamp(options->distance, 1.f, kMaximumDistance),
            [&](std::string_view action) { return Accept(*options, action); }, true, &sid,
            options->categories[3] != 0 ? 2 : 1,
            [&](CabbirdIl2CppObjectV1* object, std::string_view) {
                return c.chests.MatchesAny(c.methods, runtime, object);
            }, options->categories[1] != 0, options->gatherDistance)) {
            const auto message = "Auto Loot: native interaction dispatched sid=" + std::to_string(sid);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                StringView(message));
        }

        return Ok();
    } catch (const std::exception& e) { Failure(c, e.what()); }
      catch (...) { Failure(c, "Unexpected Game callback failure"); }
    return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
}
CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->il2cpp = Query<CabbirdIl2CppServiceV1>(host, CABBIRD_IL2CPP_SERVICE_V1_ID);
        c->metadata = Query<CabbirdUnityMetadataServiceV1>(host, CABBIRD_UNITY_METADATA_SERVICE_V1_ID);
        c->player = Query<CabbirdUnityPlayerServiceV1>(host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        c->hooks = Query<CabbirdHookServiceV1>(host, CABBIRD_HOOK_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime ||
            !c->player || !c->player->snapshot || !c->metadata || !c->metadata->resolve_method ||
            !HooksAvailable(c->hooks) || !c->windows || !c->windows->register_window ||
            !c->windows->release_window || !c->windows->begin || !c->windows->end)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto bound = c->config.Bind(host, "auto-loot-settings", Schema());
        if (!Succeeded(bound)) return bound;
        try {
            if (const auto document = c->config.Read()) {
                const auto loaded = document->get<Settings>();
                if (Valid(loaded)) c->settings = loaded;
                else Failure(*c, "Saved settings failed validation");
            }
        } catch (...) { Failure(*c, "Saved settings could not be restored"); }
        c->options.store(std::make_shared<const Settings>(c->settings));
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec); spec.id = StringView(kId);
        const auto title = c.text.Text("window.title", "Auto Loot"); spec.title = StringView(title);
        spec.initial_width = 360; spec.initial_height = 290; spec.minimum_width = 280; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        g_active.store(&c, std::memory_order_release); c.running.store(true, std::memory_order_release);
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw); c.running.store(false, std::memory_order_release);
        auto status = c.update.Release(c.hooks);
        if (!c.config.Stop()) { Failure(c, "Settings could not be saved"); status = Status(CABBIRD_STATUS_V1_FAILED); }
        if (c.window.id) {
            const auto released = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(released) || released.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else status = released;
        }
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    g_active.store(nullptr, std::memory_order_release);
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto options = c.options.load();
        if (!c.running.load() || !options || !options->enabled) return;
        const auto now = GetTickCount64();
        if (now < c.next) return;
        c.next = now + 250;
        const auto status = c.il2cpp->with_runtime(c.il2cpp->user, Tick, &c);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_UNAVAILABLE) Failure(c, "Game runtime callback was refused");
    } catch (...) {}
}
void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->slider_float || !c.window.id) return;
        const auto before = c.settings;
        const WindowFrame window(c.windows, c.window);
        if (window) {
            ui->checkbox(ui->user, StringView(c.text.Text("settings.enabled", "Enable auto loot")), &c.settings.enabled);
            ui->slider_float(ui->user, StringView(c.text.Text("settings.distance", "Distance (m)")), &c.settings.distance, 1.f, kMaximumDistance);
    c.settings.gatherDistance = std::clamp(c.settings.gatherDistance, 1.f, kMaximumGather);
    ui->slider_float(ui->user,
                     StringView(c.text.Text("settings.gather_distance", "Gathering distance (m)")),
                     &c.settings.gatherDistance, 1.f, kMaximumGather);
            c.settings.distance = std::clamp(c.settings.distance, 1.f, kMaximumDistance);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.chests", "Enemy chests")), &c.settings.categories[0]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.collections", "Collections")), &c.settings.categories[1]);
            ui->checkbox(ui->user, StringView(c.text.Text("settings.astraxioms", "Astraxioms")), &c.settings.categories[2]);


    ui->checkbox(ui->user, StringView(c.text.Text("settings.default-all", "All default interactions")),
        &c.settings.categories[3]);
        }
        if (before != c.settings) {
            c.options.store(std::make_shared<const Settings>(c.settings));
            if (!c.config.Queue(Json(c.settings))) Failure(c, "Settings could not be queued for saving");
        }
    } catch (...) {}
}
} // namespace
CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d)) return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        cabbird::sdk::StringView(kId), cabbird::sdk::StringView("Auto Loot"), cabbird::sdk::StringView("Cabbird"),
        cabbird::sdk::StringView("1.0.0"), Load, Start, Stop, Unload, Update, Draw};
    return cabbird::sdk::Ok();
}

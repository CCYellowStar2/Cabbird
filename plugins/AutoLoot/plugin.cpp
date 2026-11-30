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
constexpr float kMaximumDistance = 200.f;

struct Settings {
    int enabled{};
    float distance{kMaximumDistance};
    // Chest hints only announce a chest; they are off by default now that the chest itself opens.
    std::array<int, 5> categories{1, 1, 1, 0, 0};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Settings, enabled, distance, categories)
Json Schema() {
    return ObjectSchema({{"enabled", ToggleSchema()}, {"distance", NumberSchema(1, kMaximumDistance)},
        {"categories", ArraySchema(5, ToggleSchema())}});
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
    if (action == kCollectionAction) return s.categories[1] != 0;
    if (action == kAstraxiomAction) return s.categories[2] != 0;
    // The default class carries the world chests as well as the plain interactions, so both the
    // chest switch and the "all default interactions" switch reach it.
    if (action == kDefaultAction) return s.categories[0] != 0 || s.categories[3] != 0;
    // Enemy, dungeon, world boss and random chests each have their own class. `ChestEnemyAction` is
    // the odd one: it ends with `ChestEnemyAction`, not with `ChestAction`.
    if (EndsWith(action, "ChestAction") || EndsWith(action, "ChestEnemyAction"))
        return s.categories[0] != 0;
    return false;
}
// Chests are told apart from the other default interactions by the map's own object type, the same
// way the Collectibles plugin does it: every chest kind is asked for the ids of its objects in the
// current scene, so neither a hint object nor a distance is involved.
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
                                 "PuzzleChestItem"}) {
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
    }
    bool Contains(std::int32_t id) const { return id > 0 && ids_.count(id) != 0; }
    // The map object the interaction belongs to, or 0 when the game cannot name one.
    std::int32_t IdOf(Metadata& m, const Runtime& r, CabbirdIl2CppObjectV1* interaction) const {
        if (interaction == nullptr) return 0;
        auto* host = m.Invoke(r, host_, interaction, nullptr);
        if (host == nullptr) return 0;
        auto* entity = m.Invoke(r, entity_, host, nullptr);
        if (entity == nullptr) return 0;
        return m.Value<std::int32_t>(r, entity, "GetWorldGuid", "System.Int32");
    }
private:
    static constexpr auto kIntList = "System.Collections.Generic.List<System.Int32>";
    const CabbirdMethodInfoV1* byType_{};
    const CabbirdMethodInfoV1* host_{};
    const CabbirdMethodInfoV1* entity_{};
    const CabbirdMethodInfoV1* guid_{};
    const CabbirdMethodInfoV1* service_{};
    std::vector<std::int32_t> types_;
    std::unordered_set<std::int32_t> ids_;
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
    ULONGLONG rejectLogNext{};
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
            options->categories[4] != 0 ? 2 : 1,
            [&](CabbirdIl2CppObjectV1* object, std::string_view) {
                return c.chests.Contains(c.chests.IdOf(c.methods, runtime, object));
            })) {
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

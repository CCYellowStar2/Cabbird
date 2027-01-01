// Auto Dungeon - automatically spends stamina on unlocked material dungeons
// with native auto-battle, native damage aura, or manual-assist combat,
// stamina chest claiming, and in-place restart.
#include "dungeon_runtime.hpp"

#include "cabbird/sdk/config_save_queue.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"
#include "cabbird/sdk/services/platform.h"
#include "cabbird/sdk/services/ui.h"
#include "cabbird/sdk/services/unity.h"

#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

using namespace cabbird::sdk;
using namespace cabbird::plugins;
using namespace auto_dungeon;
using Clock = std::chrono::steady_clock;
using Json = nlohmann::json;

enum CombatMode : int {
    kCombatNativeAuto = 0,
    kCombatAura = 1,
    kCombatAssistOnly = 2,
};

enum MultiplierMode : int {
    kMultAuto = 0,
    kMultX1 = 1,
    kMultX2 = 2,
    kMultX3 = 3,
};

enum class Phase : int {
    Idle = 0,
    PreCheck,
    EnterDungeon,
    WaitReady,
    Activate,
    Fight,
    WaitChest,
    ClaimReward,
    PostClaim,
    Restart,
    WaitRestart,
    ExitDungeon,
};

struct Settings {
    std::int32_t selectedTagId{0};
    std::int32_t selectedTypeId{0};
    std::int32_t selectedMaterialId{0};
    int combatMode{kCombatNativeAuto};
    int rewardMultiplierMode{kMultAuto};
    std::uint32_t reserveStamina{0};
    std::uint32_t maxRuns{0};
    int autoExitWhenDone{1};
    float auraInterval{0.5f};
    std::uint32_t auraMaxHits{24};
    bool operator==(const Settings&) const = default;
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    Settings,
    selectedTagId,
    selectedTypeId,
    selectedMaterialId,
    combatMode,
    rewardMultiplierMode,
    reserveStamina,
    maxRuns,
    autoExitWhenDone,
    auraInterval,
    auraMaxHits)

Json Schema() {
    Json properties = {
        {"selectedTagId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000}}},
        {"selectedTypeId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000}}},
        {"selectedMaterialId", {{"type", "integer"}, {"minimum", 0}, {"maximum", 10000000}}},
        {"combatMode", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
        {"rewardMultiplierMode", {{"type", "integer"}, {"minimum", 0}, {"maximum", 3}}},
        {"reserveStamina", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1000}}},
        {"maxRuns", {{"type", "integer"}, {"minimum", 0}, {"maximum", 999}}},
        {"autoExitWhenDone", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}},
        {"auraInterval", {{"type", "number"}, {"minimum", 0.2}, {"maximum", 2.0}}},
        {"auraMaxHits", {{"type", "integer"}, {"minimum", 1}, {"maximum", 64}}},
    };
    Json required = Json::array();
    for (const auto& item : properties.items()) required.push_back(item.key());
    return {{"type", "object"},
            {"properties", std::move(properties)},
            {"required", std::move(required)},
            {"additionalProperties", false}};
}

bool Valid(const Settings& s) {
    return s.selectedTagId >= 0 && s.selectedTypeId >= 0 && s.selectedMaterialId >= 0 &&
        s.combatMode >= 0 && s.combatMode <= 2 &&
        s.rewardMultiplierMode >= 0 && s.rewardMultiplierMode <= 3 &&
        s.reserveStamina <= 1000 && s.maxRuns <= 999 &&
        (s.autoExitWhenDone == 0 || s.autoExitWhenDone == 1) &&
        std::isfinite(s.auraInterval) && s.auraInterval >= 0.2f && s.auraInterval <= 2.0f &&
        s.auraMaxHits >= 1 && s.auraMaxHits <= 64;
}

CabbirdStatusV1 Status(std::uint32_t code) noexcept { return {code, 0, {}}; }

template <class T>
const T* QueryService(const CabbirdHostApiV1* host, std::string_view id,
                      std::uint32_t version = 1) {
    const auto service = Host(host).Query<T>(id, version);
    return service && service->struct_size >= sizeof(T) ? service.get() : nullptr;
}

class ConfigStore final {
public:
    CabbirdStatusV1 Bind(const CabbirdHostApiV1* host, std::string_view id, const Json& schema) {
        const auto config = Host(host).Query<CabbirdConfigServiceV1>(CABBIRD_CONFIG_SERVICE_V1_ID);
        config_ = config && config->struct_size >= sizeof(CabbirdConfigServiceV1)
            ? config.get() : nullptr;
        if (!config_ || !config_->register_schema || !config_->read || !config_->write_atomic)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        id_ = id;
        const auto text = schema.dump();
        CabbirdGenerationHandleV1 handle{};
        const auto status = config_->register_schema(
            config_->user, StringView(id_), kSchemaVersion,
            {reinterpret_cast<const std::uint8_t*>(text.data()), text.size()}, &handle);
        if (Succeeded(status)) queue_.Bind(host, config_, id_, kSchemaVersion);
        return status;
    }

    std::optional<Json> Read() const {
        if (!config_) return {};
        std::size_t size{};
        std::uint32_t version{};
        if (!Succeeded(config_->read(config_->user, StringView(id_), &version, {nullptr, 0}, &size)) ||
            version != kSchemaVersion || size == 0 || size > 64 * 1024)
            return {};
        std::string document(size, '\0');
        if (!Succeeded(config_->read(
                config_->user, StringView(id_), &version,
                {reinterpret_cast<std::uint8_t*>(document.data()), document.size()}, &size)) ||
            version != kSchemaVersion || size > document.size())
            return {};
        try { return Json::parse(document.begin(), document.begin() + static_cast<std::ptrdiff_t>(size)); }
        catch (...) { return {}; }
    }

    bool Queue(const Json& value) { return queue_.Queue(value.dump()); }
    bool Stop() noexcept { return queue_.Flush(); }

private:
    static constexpr std::uint32_t kSchemaVersion = 1;
    const CabbirdConfigServiceV1* config_{};
    std::string id_;
    ConfigSaveQueue queue_;
};

struct ProfileConfig {
    std::uint32_t elementId{};
    std::uint32_t formulaId{};
    std::int32_t staminaCurrencyId{};
    std::int32_t startTriggerConfigId{};
};

std::optional<ProfileConfig> LoadProfileConfig(const CabbirdHostApiV1* host, std::string& error) {
    constexpr ProfileContract kContract{
        "ap", "GameAssembly.dll", "il2cpp", "ccyellowstar2.auto-dungeon.v1"};
    const auto loaded = LoadProfile(Host(host), "compatibility.profile.json", kContract);
    if (!loaded) {
        error = loaded.error();
        return {};
    }
    try {
        const auto& p = loaded.value();
        constexpr auto kMaxI32 = static_cast<std::uint32_t>(INT32_MAX);
        ProfileConfig cfg{};
        cfg.elementId = p.Value("elementId", kMaxI32);
        cfg.formulaId = p.Value("formulaId", kMaxI32);
        const auto staminaId = p.Value("staminaCurrencyId", kMaxI32);
        const auto triggerId = p.Value("startTriggerConfigId", kMaxI32);
        if (cfg.elementId == 0 || cfg.formulaId == 0 || staminaId == 0 || triggerId == 0) {
            error = "profile layout fields must be positive integers";
            return {};
        }
        cfg.staminaCurrencyId = static_cast<std::int32_t>(staminaId);
        cfg.startTriggerConfigId = static_cast<std::int32_t>(triggerId);
        return cfg;
    } catch (const std::exception& e) {
        error = e.what();
        return {};
    }
}

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}

    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdUnityPlayerServiceV1* player{};
    const CabbirdUnityPlayerTeleportServiceV1* teleport{};
    Localizer text;
    ConfigStore config;
    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 cleanup{};

    ProfileConfig profile{};
    bool profileLoaded{};
    bool auraReady{};
    native_aura::Aura aura;
    n::Cache runtimeCache;

    std::mutex mutex;
    Settings settings;
    std::shared_ptr<const std::vector<MaterialCategory>> catalog{
        std::make_shared<const std::vector<MaterialCategory>>()};
    std::atomic<bool> hasStamina{false};
    std::atomic<std::int64_t> stamina{0};
    std::uint32_t runsCompleted{};
    std::uint64_t staminaSpent{};
    Phase phase{Phase::Idle};
    std::string noticeText;
    bool noticeIsError{};
    std::string devDiag;

    // Worker / UI -> Game commands
    std::atomic<bool> running{false};
    std::atomic<bool> refreshRequested{true};
    std::atomic<bool> startRequested{false};
    std::atomic<bool> stopRequested{false};
    std::atomic<bool> cleanupDone{false};

    // Active run state (Game thread only, guarded by mutex when updating UI-visible fields)
    MaterialDifficulty activeTarget{};
    Clock::time_point phaseEntered{};
    Clock::time_point readySince{};
    Clock::time_point lastPoll{};
    Clock::time_point lastAuraTick{};
    Clock::time_point lastActivateAttempt{};
    Clock::time_point lastStoryEnd{};
    bool wasInStory{};
    struct TargetTrack {
        float lastHp{-1.f};
        float lastTotalHp{-1.f};
        std::int32_t lastDmgCount{-1};
        int noDamageTicks{};
        Clock::time_point cooldownUntil{};
    };
    std::unordered_map<std::int32_t, TargetTrack> enemyTracks;

    bool enterSent{};
    int activateAttemptCount{};
    bool activateTeleported{};
    bool dungeonUsesStartTrigger{};
    std::optional<Vec3> lastStartTriggerPos;
    int fightReanchorCount{};
    bool claimSent{};
    bool claimTeleportTried{};
    int claimChestMissingTicks{};
    Clock::time_point lastClaimAttempt{};
    std::uint32_t claimBoxId{};
    std::uint32_t claimTimes{};
    std::uint32_t claimBeforeNum{};
    std::int64_t staminaBeforeClaim{};
    std::int64_t staminaAtRunStart{};
    bool restartSent{};
    bool restartSawReset{};
    bool exitSent{};
    bool exitFallbackSent{};
    bool exitToEnter{};
    NativeAutoBattleSnapshot nativeAutoSnap{};
};

void Log(const Context& c, std::uint32_t level, std::string_view message) noexcept {
    if (c.core && c.core->log)
        c.core->log(c.core->user, level, StringView(message));
}

double ElapsedSec(Clock::time_point since, Clock::time_point now) noexcept {
    return std::chrono::duration<double>(now - since).count();
}

void SetPhaseLocked(Context& c, Phase next, Clock::time_point now) {
    c.phase = next;
    c.phaseEntered = now;
    if (next == Phase::EnterDungeon) {
        c.enterSent = false;
        c.exitToEnter = false;
        c.enemyTracks.clear();
    } else if (next == Phase::WaitReady) {
        c.readySince = {};
        c.enemyTracks.clear();
    } else if (next == Phase::Activate) {
        c.activateAttemptCount = 0;
        c.activateTeleported = false;
        c.lastActivateAttempt = {};
        c.enemyTracks.clear();
    } else if (next == Phase::Fight) {
        c.lastAuraTick = {};
        c.fightReanchorCount = 0;
    } else if (next == Phase::ClaimReward) {
        c.claimSent = false;
        c.claimTeleportTried = false;
        c.claimChestMissingTicks = 0;
        c.lastClaimAttempt = {};
    } else if (next == Phase::Restart) {
        c.restartSent = false;
    } else if (next == Phase::WaitRestart) {
        c.restartSawReset = false;
        c.readySince = {};
    } else if (next == Phase::ExitDungeon) {
        c.exitSent = false;
        c.exitFallbackSent = false;
    }
}

void StopRunLocked(Context& c, std::string message, bool isError) {
    c.running.store(false, std::memory_order_release);
    c.phase = Phase::Idle;
    c.exitToEnter = false;
    c.dungeonUsesStartTrigger = false;
    c.lastStartTriggerPos.reset();
    c.noticeText = std::move(message);
    c.noticeIsError = isError;
}

void NormalizeSelectionLocked(Context& c) {
    if (!c.catalog || c.catalog->empty()) return;
    const auto& catalog = *c.catalog;
    auto catIt = std::find_if(catalog.begin(), catalog.end(), [&](const MaterialCategory& cat) {
        return cat.tagId == c.settings.selectedTagId;
    });
    if (catIt == catalog.end()) {
        catIt = catalog.begin();
        c.settings.selectedTagId = catIt->tagId;
    }
    auto typeIt = std::find_if(catIt->types.begin(), catIt->types.end(),
        [&](const MaterialTypeGroup& t) { return t.typeId == c.settings.selectedTypeId; });
    if (typeIt == catIt->types.end()) {
        typeIt = catIt->types.begin();
        c.settings.selectedTypeId = typeIt->typeId;
    }
    auto diffIt = std::find_if(typeIt->difficulties.begin(), typeIt->difficulties.end(),
        [&](const MaterialDifficulty& d) { return d.materialId == c.settings.selectedMaterialId; });
    if (diffIt == typeIt->difficulties.end()) {
        // Default to the highest unlocked difficulty in this type.
        const MaterialDifficulty* best = &typeIt->difficulties.back();
        for (auto it = typeIt->difficulties.rbegin(); it != typeIt->difficulties.rend(); ++it) {
            if (it->unlocked) { best = &(*it); break; }
        }
        c.settings.selectedMaterialId = best->materialId;
    }
}

std::optional<MaterialDifficulty> FindSelectedLocked(const Context& c) {
    if (!c.catalog) return {};
    for (const auto& cat : *c.catalog) {
        for (const auto& grp : cat.types) {
            for (const auto& diff : grp.difficulties) {
                if (diff.materialId == c.settings.selectedMaterialId) return diff;
            }
        }
    }
    return {};
}

std::uint32_t ComputeClaimTimes(std::int64_t stamina, std::int32_t cost, const Settings& s) {
    if (cost <= 0) return 0;
    const std::int64_t usable = stamina - static_cast<std::int64_t>(s.reserveStamina);
    if (usable < cost) return 0;
    const auto maxAffordable = static_cast<std::uint32_t>(usable / cost);
    if (s.rewardMultiplierMode == kMultAuto) {
        return std::clamp<std::uint32_t>(maxAffordable, 1u, 3u);
    }
    const auto wanted = static_cast<std::uint32_t>(std::clamp(s.rewardMultiplierMode, 1, 3));
    return maxAffordable >= wanted ? wanted : 0u;
}

std::int32_t RequiredStaminaForNextRun(std::int32_t cost, const Settings& s) {
    if (cost <= 0) return 0;
    if (s.rewardMultiplierMode == kMultAuto) return cost;
    return cost * std::clamp(s.rewardMultiplierMode, 1, 3);
}

std::optional<double> PlayerHorizontalDist(const Context& c, const Vec3& target) noexcept {
    if (!c.player || !c.player->snapshot) return {};
    CabbirdUnityPlayerSnapshotV1 snap{};
    snap.struct_size = sizeof(snap);
    if (!Succeeded(c.player->snapshot(c.player->user, &snap)) || snap.entity_id == 0) return {};
    const double dx = snap.position[0] - target.x;
    const double dz = snap.position[2] - target.z;
    if (!std::isfinite(dx) || !std::isfinite(dz)) return {};
    return std::hypot(dx, dz);
}

void RequestMoveTo(Context& c, Bridge& bridge, Vec3 pos) {
    if (!std::isfinite(pos.x) || !std::isfinite(pos.y) || !std::isfinite(pos.z)) return;
    if (std::fabs(pos.x) < 0.01 && std::fabs(pos.y) < 0.01 && std::fabs(pos.z) < 0.01) return;
    pos.y += 0.35;
    std::string moveErr;
    bool movedDirect = false;
    try {
        movedDirect = bridge.MovePlayerDirect(pos);
    } catch (const std::exception& e) {
        moveErr = std::string("MovePlayerDirect: ") + e.what();
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AutoDungeon " + moveErr);
    }
    if (c.teleport && c.teleport->teleport) {
        CabbirdUnityPlayerWriteRequestV1 req{};
        req.struct_size = sizeof(req);
        req.flags = CABBIRD_UNITY_PLAYER_WRITE_V1_NONE;
        if (c.player && c.player->snapshot) {
            CabbirdUnityPlayerSnapshotV1 snap{};
            snap.struct_size = sizeof(snap);
            if (Succeeded(c.player->snapshot(c.player->user, &snap)) && snap.entity_id != 0)
                req.entity_id = snap.entity_id;
        }
        req.position[0] = pos.x;
        req.position[1] = pos.y;
        req.position[2] = pos.z;
        const auto st = c.teleport->teleport(c.teleport->user, &req);
        if (!Succeeded(st) && !movedDirect) {
            const auto err = moveErr.empty()
                ? ("Teleport rejected: " + std::to_string(st.code))
                : (moveErr + " / tp=" + std::to_string(st.code));
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AutoDungeon " + err);
            std::scoped_lock lk(c.mutex);
            c.devDiag += " | " + err;
        }
    } else if (!movedDirect && !moveErr.empty()) {
        std::scoped_lock lk(c.mutex);
        c.devDiag += " | " + moveErr;
    }
}

NativeAutoBattleResult EnableNativeAutoTracked(
    Context& c, Bridge& bridge, std::int32_t dungeonId) {
    if (!c.nativeAutoSnap.valid || c.nativeAutoSnap.dungeonId != dungeonId) {
        c.nativeAutoSnap = bridge.CaptureNativeAutoBattle(dungeonId);
    }
    return bridge.SetNativeAutoBattle(dungeonId, true);
}

void RestoreNativeAutoIfNeeded(Context& c, Bridge& bridge) {
    if (!c.nativeAutoSnap.valid) return;
    const auto snap = c.nativeAutoSnap;
    c.nativeAutoSnap = {};
    try {
        bridge.RestoreNativeAutoBattle(snap);
    } catch (const std::exception& e) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            std::string("AutoDungeon restore native auto: ") + e.what());
    }
}

void StepGame(Context& c, const CabbirdIl2CppApiV2& api) {
    const auto now = Clock::now();
    const bool isRunning = c.running.load(std::memory_order_acquire);
    const bool wantRefresh = c.refreshRequested.exchange(false, std::memory_order_acq_rel);
    const bool wantStart = c.startRequested.exchange(false, std::memory_order_acq_rel);
    const bool wantStop = c.stopRequested.exchange(false, std::memory_order_acq_rel);

    if (wantStop) {
        c.aura.Stop(api);
        if (c.nativeAutoSnap.valid) {
            n::Runtime runtime(api, &c.runtimeCache);
            Bridge bridge(runtime, c.profileLoaded ? c.profile.startTriggerConfigId : 0);
            RestoreNativeAutoIfNeeded(c, bridge);
        }
        std::scoped_lock lk(c.mutex);
        StopRunLocked(c, {}, false);
        return;
    }

    const double pollInterval = isRunning ? 0.10 : 1.5;
    if (!wantRefresh && !wantStart && ElapsedSec(c.lastPoll, now) < pollInterval) return;
    c.lastPoll = now;

    n::Runtime runtime(api, &c.runtimeCache);
    Bridge bridge(runtime, c.profileLoaded ? c.profile.startTriggerConfigId : 0);
    struct RestoreGuard {
        Context& c;
        Bridge& bridge;
        ~RestoreGuard() {
            if (!c.running.load(std::memory_order_acquire) && c.nativeAutoSnap.valid) {
                RestoreNativeAutoIfNeeded(c, bridge);
            }
        }
    } restoreGuard{c, bridge};

    const auto live = bridge.QueryLiveState(c.profileLoaded ? c.profile.staminaCurrencyId : 0);

    if (live.inStory) {
        c.wasInStory = true;
    } else if (c.wasInStory) {
        c.wasInStory = false;
        c.lastStoryEnd = now;
    }

    bool catalogEmpty{};
    if (live.hasStamina) {
        c.stamina.store(live.stamina, std::memory_order_release);
        c.hasStamina.store(true, std::memory_order_release);
    }
    {
        std::scoped_lock lk(c.mutex);
        catalogEmpty = !c.catalog || c.catalog->empty();
        c.devDiag = "multi=" + std::to_string(live.inMultiDungeon ? 1 : 0) +
            " did=" + std::to_string(live.dungeonId) +
            " stage=" + std::to_string(live.serverStage) +
            " story=" + std::to_string(live.inStory ? 1 : 0) +
            " trig=" + std::to_string(live.hasStartTrigger ? 1 : 0) +
            " chest=" + std::to_string(live.activeChestBoxId) +
            " open=" + std::to_string(live.isChestOpened ? 1 : 0);
    }

    if (wantRefresh || (catalogEmpty && live.worldReady && !live.inLoading)) {
        if (live.worldReady && !live.inLoading) {
            auto scanned = bridge.ScanMaterialCatalog();
            if (!scanned.empty()) {
                auto shared = std::make_shared<const std::vector<MaterialCategory>>(
                    std::move(scanned));
                std::scoped_lock lk(c.mutex);
                c.catalog = std::move(shared);
                NormalizeSelectionLocked(c);
            }
        }
    }

    if (wantStart) {
        std::scoped_lock lk(c.mutex);
        if (!c.profileLoaded) {
            StopRunLocked(c, c.text.Text("error.no_profile",
                "Compatibility profile is unavailable; stamina ID and aura are disabled"), true);
            return;
        }
        const auto target = FindSelectedLocked(c);
        if (!target) {
            StopRunLocked(c, c.text.Text("error.no_dungeon",
                "Refresh and select a target dungeon first"), true);
            return;
        }
        if (!target->unlocked) {
            StopRunLocked(c, c.text.Text("error.locked",
                "Selected difficulty is not unlocked"), true);
            return;
        }
        if (c.settings.combatMode == kCombatNativeAuto && !target->autoBattleUnlocked) {
            StopRunLocked(c, c.text.Text("error.native_auto_locked",
                "Native auto-battle is not unlocked for this stage; clear 3 stars or switch combat mode"),
                true);
            return;
        }
        if (c.settings.combatMode == kCombatAura && !c.auraReady) {
            StopRunLocked(c, c.text.Text("error.aura_unavailable",
                "Damage aura is unavailable; check compatibility profile"), true);
            return;
        }
        const auto needed = RequiredStaminaForNextRun(target->stamina, c.settings);
        const auto avail = live.hasStamina
            ? live.stamina : c.stamina.load(std::memory_order_acquire);
        if (avail - static_cast<std::int64_t>(c.settings.reserveStamina) < needed) {
            const std::array<std::string_view, 3> args{
                std::to_string(avail), std::to_string(needed),
                std::to_string(c.settings.reserveStamina)};
            StopRunLocked(c, c.text.Format("error.stamina_low",
                "Not enough stamina (current {0}, need {1}, reserve {2})", args), true);
            return;
        }

        c.activeTarget = *target;
        c.runsCompleted = 0;
        c.staminaSpent = 0;
        c.staminaAtRunStart = avail;
        c.wasInStory = false;
        c.lastStoryEnd = {};
        c.dungeonUsesStartTrigger = false;
        c.lastStartTriggerPos.reset();
        c.noticeText.clear();
        c.noticeIsError = false;
        c.running.store(true, std::memory_order_release);
        SetPhaseLocked(c, Phase::PreCheck, now);
    }

    if (!c.running.load(std::memory_order_acquire)) return;

    Phase phase{};
    Settings settings{};
    MaterialDifficulty target{};
    Clock::time_point phaseEntered{};
    {
        std::scoped_lock lk(c.mutex);
        phase = c.phase;
        settings = c.settings;
        target = c.activeTarget;
        phaseEntered = c.phaseEntered;
    }

    const double elapsed = ElapsedSec(phaseEntered, now);

    switch (phase) {
    case Phase::Idle:
        return;

    case Phase::PreCheck: {
        if (!live.worldReady || live.inLoading) return;
        std::scoped_lock lk(c.mutex);
        if (live.inMultiDungeon && live.dungeonId == target.dungeonId) {
            if (live.isWin) {
                SetPhaseLocked(c, live.isChestOpened ? Phase::PostClaim : Phase::WaitChest, now);
            } else {
                SetPhaseLocked(c, Phase::WaitReady, now);
            }
        } else if (live.inMultiDungeon) {
            c.exitToEnter = true;
            SetPhaseLocked(c, Phase::ExitDungeon, now);
        } else {
            SetPhaseLocked(c, Phase::EnterDungeon, now);
        }
        return;
    }

    case Phase::EnterDungeon: {
        if (live.inMultiDungeon) {
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, Phase::WaitReady, now);
            return;
        }
        if (!c.enterSent) {
            bridge.CloseCommonPopups();
            if (settings.combatMode == kCombatNativeAuto) {
                try {
                    EnableNativeAutoTracked(c, bridge, target.dungeonId);
                } catch (const std::exception& e) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        std::string("AutoDungeon pre-enter native auto: ") + e.what());
                }
            }
            c.enterSent = bridge.EnterMultiDungeon(target.dungeonId);
            if (!c.enterSent) {
                std::scoped_lock lk(c.mutex);
                StopRunLocked(c, c.text.Text("error.enter_timeout", "Timed out entering dungeon"),
                    true);
            }
            return;
        }
        if (elapsed >= 25.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.enter_timeout", "Timed out entering dungeon"), true);
        }
        return;
    }

    case Phase::WaitReady: {
        if (live.hasStartTrigger) c.dungeonUsesStartTrigger = true;
        if (live.inMultiDungeon && !live.inLoading && live.ctrlValid) {
            if (c.readySince == Clock::time_point{}) {
                c.readySince = now;
                return;
            }
            const double settleSec = live.hasStartTrigger ? 0.25 : 0.50;
            if (ElapsedSec(c.readySince, now) >= settleSec) {
                if (settings.combatMode == kCombatNativeAuto) {
                    try {
                        EnableNativeAutoTracked(c, bridge, target.dungeonId);
                    } catch (const std::exception& e) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            std::string("AutoDungeon wait-ready native auto: ") + e.what());
                    }
                }
                std::scoped_lock lk(c.mutex);
                c.staminaAtRunStart = live.hasStamina
                    ? live.stamina : c.stamina.load(std::memory_order_acquire);
                SetPhaseLocked(c, live.isWin ? Phase::WaitChest : Phase::Activate, now);
                return;
            }
        } else {
            c.readySince = {};
        }
        if (elapsed >= 25.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.ready_timeout",
                "Timed out waiting for dungeon scene"), true);
        }
        return;
    }

    case Phase::Activate: {
        if (!live.inMultiDungeon && !live.inLoading) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.left_dungeon",
                "Left dungeon unexpectedly during battle"), true);
            return;
        }
        if (live.inStory) {
            std::scoped_lock lk(c.mutex);
            c.phaseEntered = now;
            return;
        }
        if (live.isWin) {
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, Phase::WaitChest, now);
            return;
        }
        if (!live.hasStartTrigger) {
            if (c.activateAttemptCount > 0 || c.activateTeleported) {
                if (ElapsedSec(c.lastActivateAttempt, now) >= 0.35) {
                    std::scoped_lock lk(c.mutex);
                    SetPhaseLocked(c, Phase::Fight, now);
                }
                return;
            }
            // If this dungeon used a start trigger on a previous round, never skip into Fight
            // before the new round's trigger spawns (otherwise Aura can hit unactivated mobs
            // from spawn and soft-lock the dungeon).
            if (c.dungeonUsesStartTrigger) {
                if (elapsed >= 15.0) {
                    std::scoped_lock lk(c.mutex);
                    StopRunLocked(c, c.text.Text("error.activate_timeout",
                        "Timed out triggering combat start"), true);
                }
                return;
            }
            if (elapsed >= 2.5) {
                std::scoped_lock lk(c.mutex);
                SetPhaseLocked(c, Phase::Fight, now);
            }
            return;
        }
        c.dungeonUsesStartTrigger = true;
        if (!c.activateTeleported) {
            c.activateTeleported = true;
            c.lastActivateAttempt = now;
            try {
                if (const auto pos = bridge.FindStartTriggerPosition()) {
                    c.lastStartTriggerPos = *pos;
                    RequestMoveTo(c, bridge, *pos);
                }
            } catch (const std::exception& e) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    std::string("AutoDungeon activate teleport: ") + e.what());
            }
            return;
        }
        const double retryGap = (c.activateAttemptCount == 0) ? 0.30 : 0.45;
        if (ElapsedSec(c.lastActivateAttempt, now) >= retryGap) {
            c.lastActivateAttempt = now;
            try {
                if (const auto pos = bridge.FindStartTriggerPosition()) {
                    c.lastStartTriggerPos = *pos;
                    const auto dist = PlayerHorizontalDist(c, *pos);
                    if (!dist || *dist > 6.0) {
                        RequestMoveTo(c, bridge, *pos);
                        // Wait one settle interval if a restart-spawn pulled the player back.
                        if (dist && *dist > 12.0 && elapsed < 5.0) return;
                    }
                }
                const int attempt = c.activateAttemptCount++;
                bridge.TriggerStartInteract((attempt % 2) == 1);
            } catch (const std::exception& e) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    std::string("AutoDungeon activate: ") + e.what());
            }
            return;
        }
        if (elapsed >= 15.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.activate_timeout",
                "Timed out triggering combat start"), true);
        }
        return;
    }

    case Phase::Fight: {
        if (!live.inMultiDungeon && !live.inLoading) {
            c.aura.Stop(api);
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.left_dungeon",
                "Left dungeon unexpectedly during battle"), true);
            return;
        }
        if (live.allTeamDead) {
            c.aura.Stop(api);
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.team_dead", "Team wiped; stopped farming"), true);
            return;
        }
        if (live.isLose) {
            c.aura.Stop(api);
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.battle_lost", "Dungeon failed; stopped farming"),
                true);
            return;
        }
        if (live.isWin) {
            c.aura.Stop(api);
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, live.isChestOpened ? Phase::PostClaim : Phase::WaitChest, now);
            return;
        }
        if (live.inStory) {
            return;
        }
        if (live.hasStartTrigger) {
            c.aura.Stop(api);
            c.dungeonUsesStartTrigger = true;
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, Phase::Activate, now);
            return;
        }
        if (elapsed >= 300.0) {
            c.aura.Stop(api);
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.fight_timeout", "Dungeon combat timed out"), true);
            return;
        }

        if (settings.combatMode == kCombatNativeAuto) {
            if (c.lastAuraTick == Clock::time_point{} || ElapsedSec(c.lastAuraTick, now) >= 1.5) {
                c.lastAuraTick = now;
                try {
                    const auto ar = EnableNativeAutoTracked(c, bridge, target.dungeonId);
                    std::scoped_lock lk(c.mutex);
                    c.devDiag += " | autoUI=" + std::to_string(ar.uiFound ? 1 : 0) +
                        "/" + std::to_string(ar.uiOpen ? 1 : 0) +
                        "/" + std::to_string(ar.checkOpen ? 1 : 0);
                } catch (const std::exception& e) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        std::string("AutoDungeon native auto: ") + e.what());
                    std::scoped_lock lk(c.mutex);
                    c.devDiag += std::string(" | autoErr=") + e.what();
                }
            }
        } else if (settings.combatMode == kCombatAura && c.auraReady) {
            if (elapsed < 0.40) return;
            // Wait briefly after a boss intro cutscene finishes so server invulnerability drops.
            if (c.lastStoryEnd != Clock::time_point{} && ElapsedSec(c.lastStoryEnd, now) < 1.5)
                return;
            if (ElapsedSec(c.lastAuraTick, now) >= settings.auraInterval) {
                c.lastAuraTick = now;
                // Never fire Aura from entrance spawn if a delayed restart-spawn pulled the player
                // out of the arena; re-anchor to the known trigger position first.
                if (c.lastStartTriggerPos) {
                    if (const auto dist = PlayerHorizontalDist(c, *c.lastStartTriggerPos);
                        dist && *dist > 25.0) {
                        if (c.fightReanchorCount < 3) {
                            ++c.fightReanchorCount;
                            try { RequestMoveTo(c, bridge, *c.lastStartTriggerPos); } catch (...) {}
                            return;
                        }
                    }
                }
                const auto enemies = bridge.ScanAliveEnemies(32);
                if (enemies.empty()) return;

                const bool hasMultiBarBoss = std::any_of(enemies.begin(), enemies.end(),
                    [](const EnemySnapshot& e) { return e.hpCount > 1; });

                if (!hasMultiBarBoss) {
                    // Ordinary mob stages: use native_aura::Aura::Pass directly for full-room
                    // AoE clearing (up to 20 targets per pass, full configured auraMaxHits).
                    native_aura::Options opts{};
                    opts.radius = 80.f;
                    opts.targets = 20;
                    opts.maxHits = settings.auraMaxHits;
                    opts.includeShiny = true;
                    opts.includeColorful = true;
                    opts.avoidMimics = false;
                    opts.keepHp = false;
                    const auto res = c.aura.Pass(api, opts);
                    if (!res.error.empty()) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AutoDungeon aura: " + res.error);
                        std::scoped_lock lk(c.mutex);
                        c.devDiag += " | auraErr=" + res.error;
                    }
                    return;
                }

                // Multi-bar boss stages: track HP progress per target so invulnerability /
                // phase transitions back off instead of flooding m_damageIndexMap, while still
                // honoring the configured auraMaxHits when damage is landing.
                std::vector<std::int32_t> activeIds;
                std::vector<std::int32_t> probeIds;
                for (const auto& e : enemies) {
                    auto& tr = c.enemyTracks[e.entityId];
                    if (tr.lastHp >= 0.f) {
                        const bool hpDropped =
                            (e.hp < tr.lastHp - 0.5f) || (e.totalHp < tr.lastTotalHp - 0.5f);
                        const bool dmgQueued = e.damageIndexCount > tr.lastDmgCount;
                        if (hpDropped) {
                            tr.noDamageTicks = 0;
                        } else if (dmgQueued) {
                            ++tr.noDamageTicks;
                            if (tr.noDamageTicks >= 2) {
                                tr.cooldownUntil = now + std::chrono::seconds(2);
                                tr.noDamageTicks = 1;
                            }
                        }
                    }
                    tr.lastHp = e.hp;
                    tr.lastTotalHp = e.totalHp;
                    tr.lastDmgCount = e.damageIndexCount;

                    if (now < tr.cooldownUntil) continue;
                    if (tr.noDamageTicks >= 1) {
                        probeIds.push_back(e.entityId);
                    } else {
                        activeIds.push_back(e.entityId);
                    }
                }

                const auto runStrike = [&](const std::vector<std::int32_t>& ids,
                                           std::uint32_t maxHits) {
                    if (ids.empty()) return;
                    const auto res = c.aura.Strike(api, ids, maxHits);
                    if (!res.error.empty()) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AutoDungeon aura: " + res.error);
                        std::scoped_lock lk(c.mutex);
                        c.devDiag += " | auraErr=" + res.error;
                    }
                };

                runStrike(activeIds, settings.auraMaxHits);
                runStrike(probeIds, 1u);
            }
        }
        return;
    }

    case Phase::WaitChest: {
        if (live.isChestOpened || live.rewardClaimedNum > 0) {
            std::scoped_lock lk(c.mutex);
            ++c.runsCompleted;
            if (live.hasStamina && c.staminaAtRunStart > live.stamina) {
                c.staminaSpent += static_cast<std::uint64_t>(c.staminaAtRunStart - live.stamina);
            }
            SetPhaseLocked(c, Phase::PostClaim, now);
            return;
        }
        if (live.activeChestBoxId > 0 && elapsed >= 0.4) {
            const auto avail = live.hasStamina
            ? live.stamina : c.stamina.load(std::memory_order_acquire);
            const auto times = ComputeClaimTimes(avail, target.stamina, settings);
            if (times == 0) {
                std::scoped_lock lk(c.mutex);
                if (settings.autoExitWhenDone) {
                    const std::array<std::string_view, 1> args{std::to_string(avail)};
                    c.noticeText = c.text.Format("done.stamina_spent",
                        "Remaining stamina is below next run ({0}); stopped", args);
                    c.noticeIsError = false;
                    SetPhaseLocked(c, Phase::ExitDungeon, now);
                } else {
                    const std::array<std::string_view, 1> args{std::to_string(avail)};
                    StopRunLocked(c, c.text.Format("done.stamina_spent",
                        "Remaining stamina is below next run ({0}); stopped", args), false);
                }
                return;
            }
            c.claimBoxId = live.activeChestBoxId;
            c.claimTimes = times;
            c.claimBeforeNum = live.rewardClaimedNum;
            c.staminaBeforeClaim = avail;
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, Phase::ClaimReward, now);
            return;
        }
        if (elapsed >= 15.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.chest_timeout",
                "Timed out waiting for stamina chest"), true);
        }
        return;
    }

    case Phase::ClaimReward: {
        const bool staminaDropped = live.hasStamina && live.stamina < c.staminaBeforeClaim;
        if (c.claimSent && live.activeChestBoxId == 0) {
            ++c.claimChestMissingTicks;
        } else {
            c.claimChestMissingTicks = 0;
        }
        const bool chestConfirmedGone = c.claimSent && live.activeChestBoxId == 0 &&
            elapsed >= 0.6 && (staminaDropped || c.claimChestMissingTicks >= 6);
        if (live.isChestOpened || live.rewardClaimedNum > c.claimBeforeNum || chestConfirmedGone) {
            std::scoped_lock lk(c.mutex);
            ++c.runsCompleted;
            if (live.hasStamina && c.staminaBeforeClaim > live.stamina) {
                c.staminaSpent += static_cast<std::uint64_t>(c.staminaBeforeClaim - live.stamina);
            } else {
                c.staminaSpent += static_cast<std::uint64_t>(target.stamina) * c.claimTimes;
            }
            SetPhaseLocked(c, Phase::PostClaim, now);
            return;
        }
        if (!c.claimSent && !staminaDropped) {
            if (c.lastClaimAttempt == Clock::time_point{} ||
                ElapsedSec(c.lastClaimAttempt, now) >= 1.0) {
                c.lastClaimAttempt = now;
                try {
                    if (bridge.SendStaminaBoxGet(c.claimBoxId, c.claimTimes)) {
                        c.claimSent = true;
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "AutoDungeon: sent CSProtoStaminaBoxGet boxId=" +
                                std::to_string(c.claimBoxId) +
                            " times=" + std::to_string(c.claimTimes));
                    }
                } catch (const std::exception& e) {
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        std::string("AutoDungeon claim error: ") + e.what());
                }
            }
            return;
        }
        if (!c.claimTeleportTried && elapsed >= 2.5) {
            c.claimTeleportTried = true;
            if (!staminaDropped && live.activeChestBoxId != 0) {
                if (const auto pos = bridge.FindDungeonChestPosition()) {
                    RequestMoveTo(c, bridge, *pos);
                }
                try {
                    if (bridge.SendStaminaBoxGet(c.claimBoxId, c.claimTimes)) {
                        c.claimSent = true;
                    }
                } catch (...) {}
            }
            return;
        }
        if (elapsed >= 10.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.claim_failed",
                "Failed or timed out claiming stamina chest"), true);
        }
        return;
    }

    case Phase::PostClaim: {
        // Wait briefly for the settlement page to open so OnQuitBtnClick / OnRestartBtnClick
        // and HasEnoughInventorySpace can run cleanly without racing the reward animation.
        if (!live.settlementOpen && elapsed < 2.2) return;
        if (live.settlementOpen && elapsed < 0.5) return;
        if (live.settlementOpen && !bridge.CheckSettlementInventorySpace()) {
            std::scoped_lock lk(c.mutex);
            if (settings.autoExitWhenDone) {
                c.noticeText = c.text.Text("error.inventory_full",
                    "Inventory is full; stopped farming");
                c.noticeIsError = true;
                SetPhaseLocked(c, Phase::ExitDungeon, now);
            } else {
                StopRunLocked(c, c.text.Text("error.inventory_full",
                    "Inventory is full; stopped farming"), true);
            }
            return;
        }

        std::uint32_t doneRuns{};
        {
            std::scoped_lock lk(c.mutex);
            doneRuns = c.runsCompleted;
        }
        if (settings.maxRuns > 0 && doneRuns >= settings.maxRuns) {
            std::scoped_lock lk(c.mutex);
            const std::array<std::string_view, 1> args{std::to_string(doneRuns)};
            auto msg = c.text.Format("done.runs_reached", "Reached target runs ({0})", args);
            if (settings.autoExitWhenDone) {
                c.noticeText = std::move(msg);
                c.noticeIsError = false;
                SetPhaseLocked(c, Phase::ExitDungeon, now);
            } else {
                StopRunLocked(c, std::move(msg), false);
            }
            return;
        }

        const auto avail = live.hasStamina
            ? live.stamina : c.stamina.load(std::memory_order_acquire);
        const auto needed = RequiredStaminaForNextRun(target.stamina, settings);
        if (avail - static_cast<std::int64_t>(settings.reserveStamina) < needed) {
            std::scoped_lock lk(c.mutex);
            const std::array<std::string_view, 1> args{std::to_string(avail)};
            auto msg = c.text.Format("done.stamina_spent",
                "Remaining stamina is below next run ({0}); stopped", args);
            if (settings.autoExitWhenDone) {
                c.noticeText = std::move(msg);
                c.noticeIsError = false;
                SetPhaseLocked(c, Phase::ExitDungeon, now);
            } else {
                StopRunLocked(c, std::move(msg), false);
            }
            return;
        }

        std::scoped_lock lk(c.mutex);
        SetPhaseLocked(c, Phase::Restart, now);
        return;
    }

    case Phase::Restart: {
        if (!c.restartSent) {
            c.restartSent = true;
            try {
                bridge.RestartMultiDungeon();
            } catch (const std::exception& e) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    std::string("AutoDungeon restart error: ") + e.what());
            }
            std::scoped_lock lk(c.mutex);
            SetPhaseLocked(c, Phase::WaitRestart, now);
        }
        return;
    }

    case Phase::WaitRestart: {
        if (live.hasStartTrigger) c.dungeonUsesStartTrigger = true;
        if (live.inLoading || !live.ctrlValid || !live.isWin || !live.isChestOpened) {
            c.restartSawReset = true;
        }
        const bool triggerReady =
            !c.dungeonUsesStartTrigger || live.hasStartTrigger || elapsed >= 10.0;
        if (c.restartSawReset && live.inMultiDungeon && !live.inLoading && live.ctrlValid &&
            !live.isWin && !live.isChestOpened && !live.settlementOpen && triggerReady) {
            if (c.readySince == Clock::time_point{}) {
                c.readySince = now;
                return;
            }
            const double settleSec = live.hasStartTrigger ? 0.50 : 1.00;
            if (ElapsedSec(c.readySince, now) >= settleSec) {
                if (settings.combatMode == kCombatNativeAuto) {
                    try {
                        EnableNativeAutoTracked(c, bridge, target.dungeonId);
                    } catch (const std::exception& e) {
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                            std::string("AutoDungeon restart native auto: ") + e.what());
                    }
                }
                std::scoped_lock lk(c.mutex);
                c.staminaAtRunStart = live.hasStamina
                    ? live.stamina : c.stamina.load(std::memory_order_acquire);
                SetPhaseLocked(c, Phase::Activate, now);
                return;
            }
        } else {
            c.readySince = {};
        }
        if (elapsed >= 25.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.restart_timeout",
                "Timed out waiting for next round"), true);
        }
        return;
    }

    case Phase::ExitDungeon: {
        if (!live.inMultiDungeon && !live.inLoading) {
            std::scoped_lock lk(c.mutex);
            if (c.exitToEnter) {
                c.exitToEnter = false;
                SetPhaseLocked(c, Phase::EnterDungeon, now);
                return;
            }
            auto keepMsg = c.noticeText;
            const bool keepErr = c.noticeIsError;
            StopRunLocked(c, std::move(keepMsg), keepErr);
            return;
        }
        if (!c.exitSent) {
            c.exitSent = true;
            if (!c.exitToEnter) {
                RestoreNativeAutoIfNeeded(c, bridge);
            }
            try { bridge.ExitMultiDungeon(false); } catch (...) {}
            return;
        }
        if (!c.exitFallbackSent && !live.inLoading && elapsed >= 4.5) {
            c.exitFallbackSent = true;
            try { bridge.ExitMultiDungeon(true); } catch (...) {}
            return;
        }
        if (elapsed >= 25.0) {
            std::scoped_lock lk(c.mutex);
            StopRunLocked(c, c.text.Text("error.exit_timeout", "Timed out exiting dungeon"), true);
        }
        return;
    }
    }
}

CabbirdStatusV1 CABBIRD_CALL GameTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    if (!raw || !api) return Ok();
    auto& c = *static_cast<Context*>(raw);
    try {
        StepGame(c, *api);
    } catch (const std::exception& e) {
        const std::string what = e.what();
        if (!c.running.load(std::memory_order_acquire) &&
            what.find("Managed type unavailable") != std::string::npos) {
            return Ok();
        }
        const std::string msg = "AutoDungeon tick: " + what;
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, msg);
        std::scoped_lock lk(c.mutex);
        c.devDiag = msg;
    } catch (...) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "AutoDungeon tick failed");
    }
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL CleanupTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    if (!raw) return Ok();
    auto& c = *static_cast<Context*>(raw);
    try {
        if (api) {
            c.aura.Stop(*api);
            if (c.nativeAutoSnap.valid) {
                n::Runtime runtime(*api, &c.runtimeCache);
                Bridge bridge(runtime, c.profileLoaded ? c.profile.startTriggerConfigId : 0);
                RestoreNativeAutoIfNeeded(c, bridge);
            }
            c.cleanupDone.store(true, std::memory_order_release);
        }
    } catch (...) {}
    return Ok();
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    if (!raw) return Ok();
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.il2cpp && c.il2cpp->with_runtime_v2)
            return c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupTick, &c);
    } catch (...) {}
    return Ok();
}

std::string PhaseText(const Localizer& text, Phase p) {
    switch (p) {
    case Phase::Idle: return text.Text("phase.idle", "Idle");
    case Phase::PreCheck: return text.Text("phase.precheck", "Checking stamina & stage");
    case Phase::EnterDungeon: return text.Text("phase.enter", "Entering dungeon");
    case Phase::WaitReady: return text.Text("phase.wait_ready", "Waiting for dungeon load");
    case Phase::Activate: return text.Text("phase.activate", "Activating combat trigger");
    case Phase::Fight: return text.Text("phase.fight", "In combat");
    case Phase::WaitChest: return text.Text("phase.wait_chest", "Waiting for stamina chest");
    case Phase::ClaimReward: return text.Text("phase.claim", "Claiming stamina chest");
    case Phase::PostClaim: return text.Text("phase.post_claim", "Checking settlement & stamina");
    case Phase::Restart: return text.Text("phase.restart", "Restarting dungeon");
    case Phase::WaitRestart: return text.Text("phase.wait_restart", "Waiting for next round");
    case Phase::ExitDungeon: return text.Text("phase.exit", "Exiting dungeon");
    }
    return text.Text("phase.idle", "Idle");
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    if (!raw) return;
    auto& c = *static_cast<Context*>(raw);
    try {
        if (c.il2cpp && c.il2cpp->with_runtime_v2)
            static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, GameTick, &c));
    } catch (...) {}
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* uiArg) noexcept {
    if (!raw) return;
    auto& c = *static_cast<Context*>(raw);
    const auto* ui = uiArg ? uiArg : c.ui;
    if (!ui || !c.windows || c.window.id == 0) return;
    try {
        std::int32_t visible = 0;
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0u, &visible)))
            return;
        struct EndWindow {
            const CabbirdWindowServiceV1* svc;
            CabbirdGenerationHandleV1 handle;
            ~EndWindow() { static_cast<void>(svc->end(svc->user, handle)); }
        } endWin{c.windows, c.window};
        if (!visible) return;

        Settings s{};
        std::shared_ptr<const std::vector<MaterialCategory>> catalogPtr;
        const bool hasStamina = c.hasStamina.load(std::memory_order_acquire);
        const std::int64_t stamina = c.stamina.load(std::memory_order_acquire);
        std::uint32_t runsCompleted{};
        std::uint64_t staminaSpent{};
        Phase phase{};
        std::string notice;
        std::string devDiag;
        {
            std::scoped_lock lk(c.mutex);
            s = c.settings;
            catalogPtr = c.catalog;
            runsCompleted = c.runsCompleted;
            staminaSpent = c.staminaSpent;
            phase = c.phase;
            notice = c.noticeText;
            devDiag = c.devDiag;
        }
        const std::vector<MaterialCategory> emptyCatalog;
        const auto& catalog = catalogPtr ? *catalogPtr : emptyCatalog;
        const bool isRunning = c.running.load(std::memory_order_acquire);
        bool changed = false;

        // Top summary row
        if (hasStamina) {
            const auto stStr = std::to_string(stamina);
            const std::array<std::string_view, 1> args{stStr};
            const auto line = c.text.Format("label.stamina", "Stamina: {0}", args);
            ui->text(ui->user, StringView(line));
        } else {
            const auto line = c.text.Text("label.stamina_unknown", "Stamina: --");
            ui->text(ui->user, StringView(line));
        }

        const auto runsStr = std::to_string(runsCompleted);
        const auto spentStr = std::to_string(staminaSpent);
        const std::array<std::string_view, 2> statArgs{runsStr, spentStr};
        const auto statLine = c.text.Format("label.stats",
            "Completed: {0} runs  |  Stamina spent: {1}", statArgs);
        ui->text(ui->user, StringView(statLine));

        const auto pText = PhaseText(c.text, phase);
        const std::array<std::string_view, 1> statusArgs{pText};
        const auto statusLine = c.text.Format("label.status", "Status: {0}", statusArgs);
        ui->text(ui->user, StringView(statusLine));

        if (!notice.empty()) {
            ui->text_wrapped(ui->user, StringView(notice));
        }
        if (ui->developer_mode_enabled && ui->developer_mode_enabled(ui->user) &&
            !devDiag.empty()) {
            ui->text(ui->user, StringView(devDiag));
        }

        ui->separator(ui->user);

        // Action bar
        const auto refreshLabel = c.text.Text("action.refresh", "Refresh Dungeons");
        if (ui->button_enabled(ui->user, StringView(refreshLabel), 0, 0, isRunning ? 0 : 1)) {
            c.refreshRequested.store(true, std::memory_order_release);
        }
        ui->same_line(ui->user, 0.f, 8.f);
        if (!isRunning) {
            const auto startLabel = c.text.Text("action.start", "Start Farming");
            if (ui->button_enabled(ui->user, StringView(startLabel), 0, 0,
                    catalog.empty() ? 0 : 1)) {
                c.startRequested.store(true, std::memory_order_release);
            }
        } else {
            const auto stopLabel = c.text.Text("action.stop", "Stop");
            if (ui->button(ui->user, StringView(stopLabel), 0, 0)) {
                c.stopRequested.store(true, std::memory_order_release);
            }
        }

        ui->separator(ui->user);

        // Dungeon selector (Category -> Dungeon Type -> Difficulty)
        if (!catalog.empty() && ui->combo) {
            std::size_t catIdx = 0;
            std::vector<CabbirdStringViewV1> catViews;
            catViews.reserve(catalog.size());
            for (std::size_t i = 0; i < catalog.size(); ++i) {
                catViews.push_back(StringView(catalog[i].name));
                if (catalog[i].tagId == s.selectedTagId) catIdx = i;
            }
            const auto catLabel = c.text.Text("label.category", "Category");
            if (ui->combo(ui->user, StringView(catLabel), catViews.data(), catViews.size(),
                    &catIdx) && !isRunning) {
                s.selectedTagId = catalog[catIdx].tagId;
                s.selectedTypeId = catalog[catIdx].types.front().typeId;
                s.selectedMaterialId = 0;
                changed = true;
            }

            const auto& cat = catalog[catIdx];
            std::size_t typeIdx = 0;
            std::vector<CabbirdStringViewV1> typeViews;
            typeViews.reserve(cat.types.size());
            for (std::size_t i = 0; i < cat.types.size(); ++i) {
                typeViews.push_back(StringView(cat.types[i].name));
                if (cat.types[i].typeId == s.selectedTypeId) typeIdx = i;
            }
            const auto typeLabel = c.text.Text("label.dungeon", "Dungeon");
            if (ui->combo(ui->user, StringView(typeLabel), typeViews.data(), typeViews.size(),
                    &typeIdx) && !isRunning) {
                s.selectedTypeId = cat.types[typeIdx].typeId;
                s.selectedMaterialId = 0;
                changed = true;
            }

            const auto& grp = cat.types[typeIdx];
            std::size_t diffIdx = 0;
            std::vector<std::string> diffLabels;
            std::vector<CabbirdStringViewV1> diffViews;
            diffLabels.reserve(grp.difficulties.size());
            diffViews.reserve(grp.difficulties.size());
            const auto tagLocked = c.text.Text("diff.tag_locked", " [Locked]");
            const auto tagNoAuto = c.text.Text("diff.tag_no_auto", " [No Auto]");
            for (std::size_t i = 0; i < grp.difficulties.size(); ++i) {
                const auto& d = grp.difficulties[i];
                const auto dStr = std::to_string(d.diff);
                const auto lvStr = std::to_string(d.level);
                const auto stStr = std::to_string(d.stamina);
                const std::array<std::string_view, 5> dArgs{
                    dStr, lvStr, stStr,
                    d.unlocked ? std::string_view{} : std::string_view(tagLocked),
                    (d.unlocked && !d.autoBattleUnlocked)
                        ? std::string_view(tagNoAuto) : std::string_view{}};
                diffLabels.push_back(c.text.Format("diff.entry",
                    "Diff {0} · Lv.{1} · {2} Stamina{3}{4}", dArgs));
                diffViews.push_back(StringView(diffLabels.back()));
                if (d.materialId == s.selectedMaterialId) diffIdx = i;
            }
            const auto diffLabel = c.text.Text("label.difficulty", "Difficulty");
            if (ui->combo(ui->user, StringView(diffLabel), diffViews.data(), diffViews.size(),
                    &diffIdx) && !isRunning) {
                s.selectedMaterialId = grp.difficulties[diffIdx].materialId;
                changed = true;
            }
        }

        ui->separator(ui->user);

        // Strategy controls
        if (ui->combo) {
            const auto m0 = c.text.Text("combat.native_auto", "Native Auto-Battle");
            const auto m1 = c.text.Text("combat.aura", "Damage Aura Clear");
            const auto m2 = c.text.Text("combat.assist_only", "Enter & Claim Only (Manual/Rotation)");
            const std::array<CabbirdStringViewV1, 3> modeItems{
                StringView(m0), StringView(m1), StringView(m2)};
            auto modeIdx = static_cast<std::size_t>(std::clamp(s.combatMode, 0, 2));
            const auto modeLabel = c.text.Text("label.combat_mode", "Combat Mode");
            if (ui->combo(ui->user, StringView(modeLabel), modeItems.data(), modeItems.size(),
                    &modeIdx) && !isRunning) {
                s.combatMode = static_cast<int>(modeIdx);
                changed = true;
            }

            const auto r0 = c.text.Text("mult.auto", "Auto Max Multiplier");
            const auto r1 = c.text.Text("mult.x1", "Fixed 1x");
            const auto r2 = c.text.Text("mult.x2", "Fixed 2x");
            const auto r3 = c.text.Text("mult.x3", "Fixed 3x");
            const std::array<CabbirdStringViewV1, 4> multItems{
                StringView(r0), StringView(r1), StringView(r2), StringView(r3)};
            auto multIdx = static_cast<std::size_t>(std::clamp(s.rewardMultiplierMode, 0, 3));
            const auto multLabel = c.text.Text("label.multiplier", "Reward Multiplier");
            if (ui->combo(ui->user, StringView(multLabel), multItems.data(), multItems.size(),
                    &multIdx) && !isRunning) {
                s.rewardMultiplierMode = static_cast<int>(multIdx);
                changed = true;
            }
        }

        const auto reserveLabel = c.text.Text("label.reserve_stamina", "Reserve Stamina");
        std::uint32_t reserve = s.reserveStamina;
        if (ui->input_uint32(ui->user, StringView(reserveLabel), &reserve, 10, 30) &&
            !isRunning) {
            s.reserveStamina = std::min<std::uint32_t>(reserve, 1000u);
            changed = true;
        }

        const auto runsLabel = c.text.Text("label.max_runs", "Max Runs (0 = unlimited)");
        std::uint32_t maxRuns = s.maxRuns;
        if (ui->input_uint32(ui->user, StringView(runsLabel), &maxRuns, 1, 5) && !isRunning) {
            s.maxRuns = std::min<std::uint32_t>(maxRuns, 999u);
            changed = true;
        }

        const auto exitLabel = c.text.Text("label.auto_exit", "Exit Dungeon When Done");
        int autoExit = s.autoExitWhenDone;
        if (ui->checkbox(ui->user, StringView(exitLabel), &autoExit) && !isRunning) {
            s.autoExitWhenDone = autoExit ? 1 : 0;
            changed = true;
        }

        if (s.combatMode == kCombatAura) {
            const auto intervalLabel = c.text.Text("label.aura_interval", "Aura Interval (s)");
            float interval = s.auraInterval;
            if (ui->slider_float(ui->user, StringView(intervalLabel), &interval, 0.2f, 2.0f) &&
                !isRunning) {
                s.auraInterval = std::clamp(interval, 0.2f, 2.0f);
                changed = true;
            }
            const auto hitsLabel = c.text.Text("label.aura_max_hits", "Max Hits Per Tick");
            std::uint32_t hits = s.auraMaxHits;
            if (ui->input_uint32(ui->user, StringView(hitsLabel), &hits, 1, 8) && !isRunning) {
                s.auraMaxHits = std::clamp<std::uint32_t>(hits, 1u, 64u);
                changed = true;
            }
        }

        if (changed && Valid(s)) {
            std::scoped_lock lk(c.mutex);
            if (!(c.settings == s)) {
                c.settings = s;
                NormalizeSelectionLocked(c);
                c.config.Queue(c.settings);
            }
        }
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** out) noexcept {
    if (!host || !out) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *out = nullptr;
    try {
        auto ctx = std::make_unique<Context>(host);
        ctx->core = QueryService<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        ctx->ui = QueryService<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        ctx->windows = QueryService<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        ctx->il2cpp = QueryService<CabbirdIl2CppServiceV2>(host, CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        ctx->lifecycle = QueryService<CabbirdGameLifecycleServiceV1>(
            host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        ctx->player = QueryService<CabbirdUnityPlayerServiceV1>(
            host, CABBIRD_UNITY_PLAYER_SERVICE_V1_ID);
        ctx->teleport = QueryService<CabbirdUnityPlayerTeleportServiceV1>(
            host, CABBIRD_UNITY_PLAYER_TELEPORT_SERVICE_V1_ID);

        if (!ctx->core || !ctx->core->log || !ctx->ui || !ctx->ui->text ||
            !ctx->ui->text_wrapped || !ctx->ui->button || !ctx->ui->button_enabled ||
            !ctx->ui->checkbox || !ctx->ui->slider_float || !ctx->ui->input_uint32 ||
            !ctx->ui->separator || !ctx->ui->same_line || !ctx->windows ||
            !ctx->windows->register_window || !ctx->windows->release_window ||
            !ctx->windows->begin || !ctx->windows->end || !ctx->il2cpp ||
            !ctx->il2cpp->with_runtime_v2 || !ctx->lifecycle ||
            !ctx->lifecycle->register_stop_cleanup || !ctx->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        const auto cfgStatus = ctx->config.Bind(host, "auto-dungeon-settings", Schema());
        if (!Succeeded(cfgStatus)) return cfgStatus;
        if (const auto saved = ctx->config.Read()) {
            try {
                const auto loaded = saved->get<Settings>();
                if (Valid(loaded)) ctx->settings = loaded;
            } catch (...) {}
        }

        std::string profileErr;
        if (const auto prof = LoadProfileConfig(host, profileErr)) {
            ctx->profile = *prof;
            ctx->profileLoaded = true;
            try {
                ctx->aura.Configure({prof->elementId, prof->formulaId, 0, 0, 0});
                ctx->auraReady = true;
            } catch (const std::exception& e) {
                Log(*ctx, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    std::string("AutoDungeon aura configure failed: ") + e.what());
            }
        } else {
            if (!profileErr.empty()) {
                Log(*ctx, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    "AutoDungeon profile load failed: " + profileErr);
            }
            ctx->noticeText = ctx->text.Text("error.no_profile",
                "Compatibility profile is unavailable; stamina ID and aura are disabled");
            ctx->noticeIsError = true;
        }

        const auto cleanupStatus = ctx->lifecycle->register_stop_cleanup(
            ctx->lifecycle->user, Cleanup, ctx.get(), &ctx->cleanup);
        if (!Succeeded(cleanupStatus)) return cleanupStatus;

        *out = ctx.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    if (!raw) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto title = c.text.Text("window.title", "Auto Dungeon");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("auto-dungeon");
        spec.title = StringView(title);
        spec.initial_width = 440;
        spec.initial_height = 420;
        spec.minimum_width = 320;
        spec.minimum_height = 240;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    if (!raw) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    auto& c = *static_cast<Context*>(raw);
    try {
        {
            std::scoped_lock lk(c.mutex);
            c.running.store(false, std::memory_order_release);
            c.startRequested.store(false, std::memory_order_release);
            c.stopRequested.store(false, std::memory_order_release);
            c.refreshRequested.store(false, std::memory_order_release);
            c.phase = Phase::Idle;
            c.exitToEnter = false;
            c.dungeonUsesStartTrigger = false;
            c.lastStartTriggerPos.reset();
            c.activateTeleported = false;
            c.fightReanchorCount = 0;
            c.wasInStory = false;
            c.lastStoryEnd = {};
            c.enemyTracks.clear();
        }
        auto result = c.config.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (c.window.id != 0) {
            const auto st = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(st) || st.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else result = st;
        }
        if (c.cleanup.id != 0) {
            if (!c.cleanupDone.load(std::memory_order_acquire))
                static_cast<void>(Cleanup(raw));
            const auto st = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(st) || st.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
            else result = st;
        }
        return result;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}

} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor))
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *descriptor = {
        sizeof(*descriptor),
        CABBIRD_PLUGIN_API_V1_MAJOR,
        CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("ccyellowstar2.auto-dungeon"),
        StringView("Auto Dungeon"),
        StringView("CCYellowStar2"),
        StringView("0.1.0"),
        Load,
        Start,
        Stop,
        Unload,
        Update,
        Draw,
    };
    return {CABBIRD_STATUS_V1_OK, 0, {}};
}

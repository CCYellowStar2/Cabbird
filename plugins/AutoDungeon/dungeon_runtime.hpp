#pragma once

#include "cabbird/plugin_support/native_aura.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace auto_dungeon {

namespace n = cabbird::plugins::native;
using Object = CabbirdIl2CppObjectV1;

constexpr auto kAzurWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kGameFlow = "Azur.Gameplay.Flows.GameFlow";
constexpr auto kEntityManager = "Lens.Gameplay.Modules.BigWorld.EntityManager";
constexpr auto kEntityHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
constexpr auto kMonsterList =
    "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>";
constexpr auto kCampType = "Lens.Gameplay.Modules.BigWorld.ECampType";
constexpr auto kAliveState = "Lens.Gameplay.Modules.BigWorld.EEntityAliveState";
constexpr auto kDungeonMgr = "Azur.Gameplay.Dungeon.DungeonManager";
constexpr auto kMultiDungeonMgr = "Azur.Gameplay.Dungeon.MultipleDungeonManager";
constexpr auto kEntrustMgr = "Lens.Gameplay.Managers.DungeonEntrust.DungeonEntrustManager";
constexpr auto kManagedBattleMgr = "Azur.Gameplay.PlayerModule.ManagedBattleManger";
constexpr auto kStaminaChestMgr = "Lens.Gameplay.Modules.Azur.StaminaChestManager";
constexpr auto kPlayerMgr = "Azur.Gameplay.PlayerModule.PlayerManager";
constexpr auto kInteractMgr = "Azur.Gameplay.World.WorldInteract.WorldInteractManager";
constexpr auto kInteractObj = "Azur.Gameplay.World.WorldInteract.WorldInteractObject";
constexpr auto kInteractAction = "Azur.Gameplay.World.WorldInteract.WorldInteractActionBase";
constexpr auto kInteractReason =
    "Azur.Gameplay.World.WorldInteract.WorldInteractActionInvoker.InteractReason";
constexpr auto kUiManager = "Azur.Gameplay.UI.UIManager";
constexpr auto kNetManager = "Azur.Gameplay.Core.Net.NetManager";
constexpr auto kProtoIdType = "Protocal.ProtoID.CSProtoIDType";
constexpr auto kNetChannel = "Lens.Framework.Managers.NetChannel";
constexpr auto kStaminaBoxGet = "Protocal.Cs.CSStaminaBoxGet";
constexpr auto kMultiStatus = "Protocal.Cs.MultiCampaignStatus";
constexpr auto kSettlementPage = "Lens.Gameplay.UI.PageEntrustDungeonSettlement";
constexpr auto kPageChallengeMain = "Lens.Gameplay.UI.PageChallengeMain";
constexpr auto kModuleChallengeAutoBattle = "Lens.Gameplay.UI.ModuleChallengeAutoBattle";
constexpr auto kMaterialTagTable = "Azur.Gameplay.Table.TDDungeonMaterialTagTable";
constexpr auto kMaterialTable = "Azur.Gameplay.Table.TDDungeonMaterialTable";

struct NativeAutoBattleResult {
    bool persistedOk{};
    bool uiFound{};
    bool uiOpen{};
    bool checkOpen{};
};

struct NativeAutoBattleSnapshot {
    bool valid{};
    std::int32_t dungeonId{};
    bool managedWasOpen{};
    std::int32_t savedStateWas{};
};

struct MaterialDifficulty {
    std::int32_t materialId{};
    std::int32_t typeId{};
    std::int32_t tagId{};
    std::int32_t dungeonId{};
    std::int32_t diff{};
    std::int32_t level{};
    std::int32_t stamina{};
    bool unlocked{};
    bool autoBattleUnlocked{};
    std::string name;
};

struct MaterialTypeGroup {
    std::int32_t typeId{};
    std::int32_t tagId{};
    std::string name;
    std::vector<MaterialDifficulty> difficulties;
};

struct MaterialCategory {
    std::int32_t tagId{};
    std::string name;
    std::vector<MaterialTypeGroup> types;
};

struct EnemySnapshot {
    std::int32_t entityId{};
    float hp{};
    float totalHp{};
    std::int32_t hpCount{};
    std::int32_t damageIndexCount{};
};

struct LiveDungeonState {
    bool worldReady{};
    bool inLoading{};
    bool inStory{};
    bool ctrlValid{};
    bool inMultiDungeon{};
    bool isWin{};
    bool isLose{};
    bool allTeamDead{};
    bool isChestOpened{};
    std::int32_t dungeonId{};
    std::int32_t serverStage{};
    std::uint32_t rewardClaimedNum{};
    std::uint32_t activeChestBoxId{};
    bool hasStartTrigger{};
    bool settlementOpen{};
    bool rewardPopupOpen{};
    bool hasStamina{};
    std::int64_t stamina{};
};

struct Vec3 {
    double x{}, y{}, z{};
};

class Bridge final {
public:
    explicit Bridge(n::Runtime& r, std::int32_t startTriggerConfigId = 0)
        : r_(r), startTriggerConfigId_(startTriggerConfigId) {}

    bool IsWorldReady() {
        auto* inst = StaticProp(kAzurWorld, "get_Instance", kAzurWorld);
        if (!inst) return false;
        const auto created = r_.Value<bool>(
            r_.Invoke(r_.Method(kAzurWorld, "get_WorldCreated", "System.Boolean", {}, true)));
        if (!created) return false;
        auto* service = StaticProp(kAzurWorld, "get_service", "Azur.Gameplay.World.Service.SceneService");
        if (!service) return false;
        return r_.Value<bool>(r_.Invoke(
            r_.Method("Azur.Gameplay.World.Service.SceneService", "get_inScene", "System.Boolean"),
            service));
    }

    bool IsInLoading() {
        return r_.Value<bool>(
            r_.Invoke(r_.Method(kGameFlow, "get_inLoading", "System.Boolean", {}, true)));
    }

    bool IsControlValid() {
        auto* handle = r_.Invoke(
            r_.Method(kEntityManager, "get_ControllingHeroEntity", kEntityHandle, {}, true));
        if (!handle) return false;
        return r_.Value<bool>(
            r_.Invoke(r_.Method(kEntityHandle, "IsValid", "System.Boolean"), handle));
    }

    std::optional<std::int64_t> ReadStamina(std::int32_t currencyId) {
        if (currencyId <= 0) return {};
        auto* pmgr = StaticProp(kAzurWorld, "get_playerMgr", kPlayerMgr);
        if (!pmgr) return {};
        auto* myData = r_.Invoke(
            r_.Method(kPlayerMgr, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData"),
            pmgr);
        if (!myData) return {};
        auto cid = currencyId;
        return r_.Value<std::int64_t>(r_.Invoke(
            r_.Method("Azur.Gameplay.PlayerModule.MyPlayerData", "GetCurrencyNum", "System.Int64",
                      {"System.Int32"}),
            myData, {&cid}));
    }

    std::vector<MaterialCategory> ScanMaterialCatalog() {
        std::vector<MaterialCategory> categories;
        auto* entrustMgr = StaticProp(kAzurWorld, "get_DungeonEntrustManager", kEntrustMgr);
        if (!entrustMgr) return categories;
        auto* managedMgr = StaticProp(kAzurWorld, "get_ManagedBattleMgr", kManagedBattleMgr);

        auto* tagsDict = r_.Ref(entrustMgr, "m_dungeonMaterials", "@ref");
        if (!tagsDict) return categories;

        auto* tagKeys = r_.Invoke(
            r_.Method(ClassOf(tagsDict), "get_Keys", "@ref"), tagsDict);
        std::vector<std::int32_t> tagIds = r_.Ints(tagKeys, 64);
        std::sort(tagIds.begin(), tagIds.end());

        const auto* getTagTypes = r_.Method(
            kEntrustMgr, "GetDungeonMaterialTypeInfo",
            "System.Collections.Generic.Dictionary<System.Int32,System.Collections.Generic.List<System.Int32>>",
            {"System.Int32"});
        const auto* getMatList = r_.Method(
            kEntrustMgr, "GetDungeonMaterialList",
            "System.Collections.Generic.List<System.Int32>",
            {"System.Int32", "System.Int32"});
        const auto* isDiffUnlock = r_.Method(
            kEntrustMgr, "IsDungeonMaterialDiffUnlock", "System.Boolean", {"System.Int32"});
        const auto* isAutoUnlock = managedMgr
            ? r_.TryMethod(kManagedBattleMgr, "IsUnLockAutoBattle", "System.Boolean", {"System.Int32"})
            : nullptr;

        const auto* getTagRow = r_.Method(
            kMaterialTagTable, "GetData", "Azur.Gameplay.Table.TDDungeonMaterialTag",
            {"System.Int32", "System.Boolean"}, true);
        const auto* getMatRow = r_.Method(
            kMaterialTable, "GetData", "Azur.Gameplay.Table.TDDungeonMaterial",
            {"System.Int32", "System.Boolean"}, true);

        bool noTips = false;
        constexpr std::size_t kMaxCatalogRows = 512;
        std::size_t totalRows = 0;
        for (std::int32_t tagId : tagIds) {
            if (totalRows >= kMaxCatalogRows) break;
            MaterialCategory cat;
            cat.tagId = tagId;
            try {
                auto tid = tagId;
                auto* tagRow = r_.Invoke(getTagRow, nullptr, {&tid, &noTips});
                if (tagRow) cat.name = ReadLangProp(tagRow, "get_name");
            } catch (...) {}
            if (cat.name.empty()) cat.name = "Tag #" + std::to_string(tagId);

            auto tid = tagId;
            auto* typeDict = r_.Invoke(getTagTypes, entrustMgr, {&tid});
            if (!typeDict) continue;
            auto* typeKeys = r_.Invoke(r_.Method(ClassOf(typeDict), "get_Keys", "@ref"), typeDict);
            std::vector<std::int32_t> typeIds = r_.Ints(typeKeys, 256);
            std::sort(typeIds.begin(), typeIds.end());

            for (std::int32_t typeId : typeIds) {
                if (totalRows >= kMaxCatalogRows) break;
                MaterialTypeGroup grp;
                grp.typeId = typeId;
                grp.tagId = tagId;

                auto t1 = tagId;
                auto t2 = typeId;
                auto* matList = r_.Invoke(getMatList, entrustMgr, {&t1, &t2});
                if (!matList) continue;
                std::vector<std::int32_t> matIds = r_.Ints(matList, 64);

                for (std::int32_t matId : matIds) {
                    if (totalRows >= kMaxCatalogRows) break;
                    ++totalRows;
                    try {
                        auto mid = matId;
                        auto* row = r_.Invoke(getMatRow, nullptr, {&mid, &noTips});
                        if (!row) continue;
                        MaterialDifficulty d;
                        d.materialId = matId;
                        d.typeId = typeId;
                        d.tagId = tagId;
                        d.dungeonId = PropInt32(row, "get_dungeonId");
                        d.diff = PropInt32(row, "get_diff");
                        d.level = PropInt32(row, "get_level");
                        d.stamina = PropInt32(row, "get_stamina");
                        d.name = ReadLangProp(row, "get_name");
                        if (d.dungeonId <= 0) continue;

                        auto uMid = matId;
                        d.unlocked = r_.Value<bool>(r_.Invoke(isDiffUnlock, entrustMgr, {&uMid}));
                        if (managedMgr && isAutoUnlock) {
                            auto did = d.dungeonId;
                            d.autoBattleUnlocked =
                                r_.Value<bool>(r_.Invoke(isAutoUnlock, managedMgr, {&did}));
                        }
                        if (grp.name.empty() && !d.name.empty()) grp.name = d.name;
                        grp.difficulties.push_back(std::move(d));
                    } catch (...) {}
                }

                if (!grp.difficulties.empty()) {
                    std::sort(grp.difficulties.begin(), grp.difficulties.end(),
                        [](const MaterialDifficulty& a, const MaterialDifficulty& b) {
                            if (a.diff != b.diff) return a.diff < b.diff;
                            return a.materialId < b.materialId;
                        });
                    if (grp.name.empty()) grp.name = "Type #" + std::to_string(typeId);
                    cat.types.push_back(std::move(grp));
                }
            }

            if (!cat.types.empty()) categories.push_back(std::move(cat));
        }
        return categories;
    }

    LiveDungeonState QueryLiveState(std::int32_t staminaCurrencyId) {
        LiveDungeonState s;
        s.worldReady = IsWorldReady();
        s.inLoading = IsInLoading();
        if (!s.worldReady) return s;

        s.ctrlValid = IsControlValid();
        try {
            if (auto* story = StaticProp(kAzurWorld, "get_StoryMgr",
                                         "Lens.Gameplay.Story.StoryManager")) {
                s.inStory = r_.Value<bool>(r_.Invoke(
                    r_.Method("Lens.Gameplay.Story.StoryManager", "get_IsPlaying",
                              "System.Boolean"),
                    story));
            }
        } catch (...) {}
        if (!s.inStory) {
            try {
                if (auto* tl = StaticProp(kAzurWorld, "get_OnLookTimelineMgr",
                                          "Lens.Gameplay.Story.OnLookTimeline.OnLookTimelineManager")) {
                    if (auto* insts = r_.Ref(tl, "m_Instances", "@ref")) {
                        const auto cnt = r_.Value<std::int32_t>(
                            r_.Invoke(r_.Method(ClassOf(insts), "get_Count", "System.Int32"), insts));
                        if (cnt > 0) s.inStory = true;
                    }
                }
            } catch (...) {}
        }
        if (const auto st = ReadStamina(staminaCurrencyId)) {
            s.hasStamina = true;
            s.stamina = *st;
        }

        auto* multiMgr = StaticProp(kAzurWorld, "get_MultipleDungeonMgr", kMultiDungeonMgr);
        if (multiMgr) {
            s.inMultiDungeon = r_.Value<bool>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "get_IsBattleSceneActive", "System.Boolean"),
                          multiMgr));
            s.allTeamDead = r_.Value<bool>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "get_isAllTeamDead", "System.Boolean"),
                          multiMgr));
            s.isChestOpened = r_.Value<bool>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "get_IsChestOpened", "System.Boolean"),
                          multiMgr));
            s.dungeonId = r_.Value<std::int32_t>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "GetDungeonID", "System.Int32"), multiMgr));
            s.rewardClaimedNum = r_.Value<std::uint32_t>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "GetRewardClaimedNum", "System.UInt32"),
                          multiMgr));
            s.isWin = r_.Value<bool>(
                r_.Invoke(r_.Method(kMultiDungeonMgr, "CheckIsWin", "System.Boolean"), multiMgr));

            auto* pdata = r_.Invoke(
                r_.Method(kMultiDungeonMgr, "GetMultiplePlayingData",
                          "Azur.Gameplay.Dungeon.MultiplePlayingData"),
                multiMgr);
            if (pdata) {
                s.serverStage = r_.Value<std::int32_t>(
                    r_.Invoke(r_.Method("Azur.Gameplay.Dungeon.MultiplePlayingData",
                                        "get_GetServerStage", kMultiStatus),
                              pdata),
                    kMultiStatus);
                const auto winEnum = r_.Enum(kMultiStatus, "McstWin");
                const auto loseEnum = r_.Enum(kMultiStatus, "McstLose");
                if (s.serverStage == winEnum) s.isWin = true;
                if (s.serverStage == loseEnum) s.isLose = true;
                if (!s.inStory) {
                    try {
                        if (const auto* storyFn = r_.TryMethod(
                                "Azur.Gameplay.Dungeon.MultiplePlayingData",
                                "get_GetDungeonStoryId", "System.Int32")) {
                            if (r_.Value<std::int32_t>(r_.Invoke(storyFn, pdata)) > 0)
                                s.inStory = true;
                        }
                    } catch (...) {}
                }
            }

            if (s.inMultiDungeon) {
                if (s.isWin && !s.isChestOpened) {
                    const auto chestId = FindActiveStaminaChestBoxId(s.dungeonId);
                    if (chestId > 0) {
                        s.activeChestBoxId = chestId;
                    } else {
                        const auto fallbackId = r_.Value<std::int32_t>(r_.Invoke(
                            r_.Method(kMultiDungeonMgr, "GetStaminaChestID", "System.Int32"),
                            multiMgr));
                        if (fallbackId > 0)
                            s.activeChestBoxId = static_cast<std::uint32_t>(fallbackId);
                    }
                }
                if (!s.isWin) {
                    s.hasStartTrigger = FindInteractByActionSuffix(".SetWorldObjComplete") != nullptr;
                }
            }
        }

        s.settlementOpen = IsPageOpen("pageEntrustDungeonSettlement");
        s.rewardPopupOpen = IsPageOpen("pageDungeonReward") || IsPageOpen("pageReward");
        return s;
    }

    bool EnterMultiDungeon(std::int32_t dungeonId) {
        cabbird::plugins::xlua::Values v(r_);
        auto* store = v.GetGlobal("L_MultiDungeonStore");
        if (!v.IsTable(store)) return false;
        auto* fn = v.Get(store, "req_CSProtoMultiCampaignCreate");
        if (!v.IsFunction(fn)) return false;
        v.CallMethod(store, "req_CSProtoMultiCampaignCreate", {v.Box<std::int32_t>(dungeonId), nullptr});
        return true;
    }

    NativeAutoBattleSnapshot CaptureNativeAutoBattle(std::int32_t dungeonId) {
        NativeAutoBattleSnapshot snap{};
        snap.dungeonId = dungeonId;
        auto did = dungeonId;
        try {
            if (auto* mgr = StaticProp(kAzurWorld, "get_ManagedBattleMgr", kManagedBattleMgr)) {
                const bool unlocked = r_.Value<bool>(r_.Invoke(
                    r_.Method(kManagedBattleMgr, "IsUnLockAutoBattle", "System.Boolean",
                              {"System.Int32"}),
                    mgr, {&did}));
                if (unlocked) {
                    snap.managedWasOpen = r_.Value<bool>(r_.Invoke(
                        r_.Method(kManagedBattleMgr, "IsOpenAutoBattle", "System.Boolean",
                                  {"System.Int32"}),
                        mgr, {&did}));
                }
            }
        } catch (...) {}
        if (const auto* loadFn = r_.TryMethod(
                kModuleChallengeAutoBattle, "LoadSetState", "System.Int32",
                {"System.Int32"}, true)) {
            try {
                snap.savedStateWas =
                    r_.Value<std::int32_t>(r_.Invoke(loadFn, nullptr, {&did}));
            } catch (...) {}
        }
        snap.valid = true;
        return snap;
    }

    void RestoreNativeAutoBattle(const NativeAutoBattleSnapshot& snap) {
        if (!snap.valid || snap.dungeonId <= 0) return;
        auto did = snap.dungeonId;

        try {
            if (auto* mgr = StaticProp(kAzurWorld, "get_ManagedBattleMgr", kManagedBattleMgr)) {
                const bool unlocked = r_.Value<bool>(r_.Invoke(
                    r_.Method(kManagedBattleMgr, "IsUnLockAutoBattle", "System.Boolean",
                              {"System.Int32"}),
                    mgr, {&did}));
                if (unlocked) {
                    const bool curOpen = r_.Value<bool>(r_.Invoke(
                        r_.Method(kManagedBattleMgr, "IsOpenAutoBattle", "System.Boolean",
                                  {"System.Int32"}),
                        mgr, {&did}));
                    if (curOpen != snap.managedWasOpen) {
                        auto flag = snap.managedWasOpen;
                        r_.Invoke(
                            r_.Method(kManagedBattleMgr, "SetDungeonAutoBattle", "System.Void",
                                      {"System.Int32", "System.Boolean"}),
                            mgr, {&did, &flag});
                    }
                }
            }
        } catch (...) {}

        if (const auto* saveFn = r_.TryMethod(
                kModuleChallengeAutoBattle, "SaveSetState", "System.Void",
                {"System.Int32", "System.Int32"}, true)) {
            bool needSave = true;
            if (const auto* loadFn = r_.TryMethod(
                    kModuleChallengeAutoBattle, "LoadSetState", "System.Int32",
                    {"System.Int32"}, true)) {
                try {
                    const auto curSaved =
                        r_.Value<std::int32_t>(r_.Invoke(loadFn, nullptr, {&did}));
                    needSave = (curSaved != snap.savedStateWas);
                } catch (...) {}
            }
            if (needSave) {
                auto st = snap.savedStateWas;
                try {
                    r_.Invoke(saveFn, nullptr, {&did, &st});
                } catch (...) {}
            }
        }

        const bool wantLiveOpen = (snap.savedStateWas != 0);
        ApplyLiveAutoBattleUi(wantLiveOpen);
    }

    NativeAutoBattleResult SetNativeAutoBattle(std::int32_t dungeonId, bool enable) {
        NativeAutoBattleResult res{};
        auto did = dungeonId;

        // 1. Update ManagedBattleMgr persisted flag when unlocked.
        if (auto* mgr = StaticProp(kAzurWorld, "get_ManagedBattleMgr", kManagedBattleMgr)) {
            const bool unlocked = r_.Value<bool>(r_.Invoke(
                r_.Method(kManagedBattleMgr, "IsUnLockAutoBattle", "System.Boolean",
                          {"System.Int32"}),
                mgr, {&did}));
            if (unlocked) {
                const bool already = r_.Value<bool>(r_.Invoke(
                    r_.Method(kManagedBattleMgr, "IsOpenAutoBattle", "System.Boolean",
                              {"System.Int32"}),
                    mgr, {&did}));
                if (already != enable) {
                    auto flag = enable;
                    r_.Invoke(
                        r_.Method(kManagedBattleMgr, "SetDungeonAutoBattle", "System.Void",
                                  {"System.Int32", "System.Boolean"}),
                        mgr, {&did, &flag});
                }
                res.persistedOk = true;
            }
        }

        // 2. Persist ModuleChallengeAutoBattle per-dungeon saved state (read on dungeon UI open).
        if (const auto* saveFn = r_.TryMethod(
                kModuleChallengeAutoBattle, "SaveSetState", "System.Void",
                {"System.Int32", "System.Int32"}, true)) {
            const std::int32_t wantState = enable ? 1 : 0;
            bool needSave = true;
            if (const auto* loadFn = r_.TryMethod(
                    kModuleChallengeAutoBattle, "LoadSetState", "System.Int32",
                    {"System.Int32"}, true)) {
                try {
                    const auto curSaved =
                        r_.Value<std::int32_t>(r_.Invoke(loadFn, nullptr, {&did}));
                    needSave = (curSaved != wantState);
                } catch (...) {}
            }
            if (needSave) {
                auto st = wantState;
                try {
                    r_.Invoke(saveFn, nullptr, {&did, &st});
                } catch (...) {}
            }
        }

        // 3. Drive the live in-dungeon ModuleChallengeAutoBattle controller (owned by
        //    PageChallengeMain.m_AutoBattle), which dispatches ChallengeAutoBattleCheckOpen
        //    to PlayerAFKCheckSystem and syncs CSBattleAutoFightSync.
        const auto uiRes = ApplyLiveAutoBattleUi(enable);
        res.uiFound = uiRes.uiFound;
        res.uiOpen = uiRes.uiOpen;
        res.checkOpen = uiRes.checkOpen;
        return res;
    }

    NativeAutoBattleResult ApplyLiveAutoBattleUi(bool enable) {
        NativeAutoBattleResult res{};
        if (auto* page = GetPage("pageChallengeMain")) {
            CabbirdIl2CppClassV1* pageCls = nullptr;
            CabbirdIl2CppClassV1* modCls = nullptr;
            try {
                pageCls = r_.Class(kPageChallengeMain);
                modCls = r_.Class(kModuleChallengeAutoBattle);
            } catch (...) {}
            if (pageCls && modCls && r_.Is(page, pageCls)) {
                if (auto* autoMod = r_.Ref(page, "m_AutoBattle", "@ref");
                    autoMod && r_.Is(autoMod, modCls)) {
                    bool modOpen = true;
                    if (const auto* getOpen = r_.TryMethod(ClassOf(autoMod), "get_bOpen",
                                                           "System.Boolean")) {
                        modOpen = r_.Value<bool>(r_.Invoke(getOpen, autoMod));
                    }
                    if (modOpen) {
                        res.uiFound = true;
                        bool curOpen = r_.Read<bool>(autoMod, "m_openState", "System.Boolean");
                        if (curOpen != enable) {
                            auto flag = enable;
                            if (const auto* switchFn = r_.TryMethod(
                                    kModuleChallengeAutoBattle, "SwitchState", "System.Void",
                                    {"System.Boolean"})) {
                                r_.Invoke(switchFn, autoMod, {&flag});
                                curOpen = r_.Read<bool>(autoMod, "m_openState", "System.Boolean");
                            }
                            if (curOpen != enable) {
                                if (const auto* setFn = r_.TryMethod(
                                        kModuleChallengeAutoBattle, "SetAutoState", "System.Void",
                                        {"System.Boolean"})) {
                                    r_.Invoke(setFn, autoMod, {&flag});
                                    curOpen =
                                        r_.Read<bool>(autoMod, "m_openState", "System.Boolean");
                                }
                            }
                            if (curOpen != enable) {
                                if (const auto* clickFn = r_.TryMethod(
                                        kModuleChallengeAutoBattle, "OnOffClick", "System.Void")) {
                                    r_.Invoke(clickFn, autoMod);
                                    curOpen =
                                        r_.Read<bool>(autoMod, "m_openState", "System.Boolean");
                                }
                            }
                        }
                        bool curCheck = r_.Read<bool>(autoMod, "m_isCheckOpen", "System.Boolean");
                        if ((enable && curOpen && !curCheck) ||
                            (!enable && !curOpen && curCheck)) {
                            if (const auto* setCheckFn = r_.TryMethod(
                                    kModuleChallengeAutoBattle, "SetCheckState", "System.Void",
                                    {"System.Boolean"})) {
                                auto checkFlag = enable;
                                r_.Invoke(setCheckFn, autoMod, {&checkFlag});
                                curCheck =
                                    r_.Read<bool>(autoMod, "m_isCheckOpen", "System.Boolean");
                            }
                        }
                        res.uiOpen = curOpen;
                        res.checkOpen = curCheck;
                    }
                }
            }
        }
        return res;
    }

    bool MovePlayerDirect(const Vec3& target) {
        auto* handle = r_.Invoke(
            r_.Method(kEntityManager, "get_ControllingHeroEntity", kEntityHandle, {}, true));
        if (!handle || !r_.Value<bool>(
                r_.Invoke(r_.Method(kEntityHandle, "IsValid", "System.Boolean"), handle)))
            return false;
        auto* entity = r_.Invoke(
            r_.Method(kEntityHandle, "get_entity", "Lens.Gameplay.Modules.BigWorld.Entity"),
            handle);
        if (!entity) return false;

        struct Vec3f { float x, y, z; };
        Vec3f pos{static_cast<float>(target.x), static_cast<float>(target.y),
                  static_cast<float>(target.z)};

        bool moved = false;
        auto* entCls = ClassOf(entity);
        if (const auto* safeSet = r_.TryMethod(
                entCls, "SafeSetPosition", "System.Boolean",
                {"UnityEngine.Vector3", "System.Boolean", "System.Boolean"})) {
            bool forceMove = true;
            bool forceGround = true;
            try {
                moved = r_.Value<bool>(r_.Invoke(safeSet, entity, {&pos, &forceMove, &forceGround}));
            } catch (...) {}
        }

        auto* aliveCls = r_.Class("Lens.Gameplay.Modules.BigWorld.AliveEntity");
        if (r_.Is(entity, aliveCls)) {
            auto* data = r_.Ref(entity, "data", "@ref");
            auto* movement = r_.Invoke(
                r_.Method(aliveCls, "get_characterMovement",
                          "Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement"),
                entity);
            if (data && movement) {
                Vec3f zero{0.f, 0.f, 0.f};
                bool updateGround = false;
                auto* movCls =
                    r_.Class("Lens.Gameplay.Modules.BigWorld.CharacterMovement.CharacterMovement");
                const auto* getInterp = r_.TryMethod(
                    movCls, "get_interpolation", "UnityEngine.RigidbodyInterpolation");
                const auto* setInterp = r_.TryMethod(
                    movCls, "set_interpolation", "System.Void",
                    {"UnityEngine.RigidbodyInterpolation"});
                std::int32_t savedInterp = 0;
                bool hasInterp = false;
                if (getInterp && setInterp) {
                    try {
                        savedInterp = r_.Value<std::int32_t>(
                            r_.Invoke(getInterp, movement), "UnityEngine.RigidbodyInterpolation");
                        std::int32_t none = 0;
                        r_.Invoke(setInterp, movement, {&none});
                        hasInterp = true;
                    } catch (...) {}
                }
                try {
                    r_.Invoke(
                        r_.Method(movCls, "set_velocity", "System.Void", {"UnityEngine.Vector3"}),
                        movement, {&zero});
                    r_.Invoke(r_.Method(movCls, "ClearAccumulatedForces", "System.Void"), movement);
                    r_.Invoke(
                        r_.Method(movCls, "SetPosition", "System.Void",
                                  {"UnityEngine.Vector3", "System.Boolean"}),
                        movement, {&pos, &updateGround});
                    if (auto* pmgr = StaticProp(kAzurWorld, "get_positionMgr",
                                                "Azur.Gameplay.PlayerModule.PositionManager")) {
                        if (const auto* setFn = r_.TryMethod(
                                "Azur.Gameplay.PlayerModule.PositionManager", "Set", "System.Void",
                                {"Azur.Gameplay.PlayerModule.EPosLedgerSource",
                                 "UnityEngine.Vector3"})) {
                            auto source = r_.Enum(
                                "Azur.Gameplay.PlayerModule.EPosLedgerSource", "LiveControlling");
                            r_.Invoke(setFn, pmgr, {&source, &pos});
                        }
                    }
                    r_.Invoke(
                        r_.Method("Lens.Gameplay.Modules.BigWorld.BaseData", "SetPosition",
                                  "System.Void", {"UnityEngine.Vector3"}),
                        data, {&pos});
                    moved = true;
                } catch (...) {
                    if (hasInterp) {
                        try { r_.Invoke(setInterp, movement, {&savedInterp}); } catch (...) {}
                    }
                    throw;
                }
                if (hasInterp) {
                    try { r_.Invoke(setInterp, movement, {&savedInterp}); } catch (...) {}
                }
            }
        }
        return moved;
    }

    std::optional<Vec3> FindStartTriggerPosition() {
        auto* obj = FindInteractByActionSuffix(".SetWorldObjComplete");
        if (!obj) return {};
        auto* box = r_.Invoke(
            r_.Method(kInteractObj, "GetWorldPosition", "UnityEngine.Vector3"), obj);
        if (!box) return {};
        return Vec3{
            static_cast<double>(r_.Read<float>(box, "x", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "y", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "z", "System.Single"))};
    }

    bool TriggerStartInteract(bool useClick) {
        auto* obj = FindInteractByActionSuffix(".SetWorldObjComplete");
        if (!obj) return false;
        auto reason = r_.Enum(kInteractReason, useClick ? "BtnClick" : "Enter");
        r_.Invoke(r_.Method(kInteractObj, "TriggerInteractEvt", "System.Void", {kInteractReason}),
                  obj, {&reason});
        return true;
    }

    std::vector<EnemySnapshot> ScanAliveEnemies(std::size_t limit = 64) {
        std::vector<EnemySnapshot> out;
        auto* list = r_.Invoke(
            r_.Method(kEntityManager, "GetAllMonsters", kMonsterList, {}, true));
        if (!list) return out;
        const auto aliveEnum = r_.Enum(kAliveState, "Alive");
        const auto campMonster = r_.Enum(kCampType, "Monster");
        const auto campMonster2 = r_.Enum(kCampType, "Monster2");
        for (auto* handle : SnapshotList(list, 128)) {
            if (!handle) continue;
            try {
                if (!r_.Value<bool>(
                        r_.Invoke(r_.Method(kEntityHandle, "IsValid", "System.Boolean"), handle)))
                    continue;
                auto* entity = r_.Invoke(
                    r_.Method(kEntityHandle, "get_entity",
                              "Lens.Gameplay.Modules.BigWorld.Entity"),
                    handle);
                auto* data = entity ? r_.Ref(entity, "data", "@ref") : nullptr;
                if (!data) continue;
                auto* cls = ClassOf(data);
                const auto alive = r_.Value<std::int32_t>(
                    r_.Invoke(r_.Method(cls, "get_aliveState", kAliveState), data), kAliveState);
                if (alive != aliveEnum) continue;
                const auto camp = r_.Value<std::int32_t>(
                    r_.Invoke(r_.Method(cls, "get_campType", kCampType), data), kCampType);
                if (camp != campMonster && camp != campMonster2) continue;
                const auto entityId = r_.Value<std::int32_t>(
                    r_.Invoke(r_.Method(cls, "get_entityId", "System.Int32"), data));
                if (entityId <= 0) continue;

                EnemySnapshot snap{};
                snap.entityId = entityId;
                auto* ap = r_.Invoke(
                    r_.Method(cls, "get_aliveProperty",
                              "Lens.Gameplay.Modules.BigWorld.AliveProperty"),
                    data);
                if (ap) {
                    auto* apCls = ClassOf(ap);
                    snap.hp = r_.Read<float>(ap, "m_hp", "System.Single");
                    snap.totalHp = snap.hp;
                    if (const auto* totalFn = r_.TryMethod(apCls, "get_TotalHp", "System.Single")) {
                        snap.totalHp = r_.Value<float>(r_.Invoke(totalFn, ap));
                    }
                    if (const auto* hcFn = r_.TryMethod(apCls, "get_hpCount", "System.Int32")) {
                        snap.hpCount = r_.Value<std::int32_t>(r_.Invoke(hcFn, ap));
                    }
                    if (auto* dmgMap = r_.Ref(ap, "m_damageIndexMap", "@ref")) {
                        snap.damageIndexCount = r_.Value<std::int32_t>(r_.Invoke(
                            r_.Method(ClassOf(dmgMap), "get_Count", "System.Int32"), dmgMap));
                    }
                }
                if (snap.hp <= 0.f && snap.totalHp <= 0.f) continue;
                out.push_back(snap);
                if (out.size() >= limit) break;
            } catch (...) {}
        }
        return out;
    }

    bool SendStaminaBoxGet(std::uint32_t boxId, std::uint32_t times) {
        if (boxId == 0 || times == 0) return false;
        auto* msg = r_.New(kStaminaBoxGet, true);
        auto b = boxId;
        auto t = times;
        r_.Invoke(r_.Method(kStaminaBoxGet, "set_boxId", "System.Void", {"System.UInt32"}),
                  msg, {&b});
        r_.Invoke(r_.Method(kStaminaBoxGet, "set_times", "System.Void", {"System.UInt32"}),
                  msg, {&t});

        auto* protoBox = r_.Invoke(
            r_.Method("System.Enum", "Parse", "System.Object", {"System.Type", "System.String"},
                      true),
            nullptr, {r_.SystemType(kProtoIdType), r_.String("CSProtoStaminaBoxGet")});
        n::Require(protoBox != nullptr, "CSProtoStaminaBoxGet enum value unavailable");
        void* protoPayload = r_.Payload(protoBox);

        bool isMask = false;
        auto channel = r_.Enum(kNetChannel, "Main");
        r_.Invoke(
            r_.Method(kNetManager, "SendMessage", "System.Void",
                      {kProtoIdType, "ProtoBuf.IExtensible",
                       "Azur.Gameplay.Core.Net.OnNetMsgCallback", "System.Boolean", kNetChannel},
                      true),
            nullptr, {protoPayload, msg, nullptr, &isMask, &channel});
        return true;
    }

    std::optional<Vec3> FindDungeonChestPosition() {
        auto* obj = FindInteractByActionSuffix(".DungeonChestAction");
        if (!obj) return {};
        auto* box = r_.Invoke(
            r_.Method(kInteractObj, "GetWorldPosition", "UnityEngine.Vector3"), obj);
        if (!box) return {};
        return Vec3{
            static_cast<double>(r_.Read<float>(box, "x", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "y", "System.Single")),
            static_cast<double>(r_.Read<float>(box, "z", "System.Single"))};
    }

    bool CheckSettlementInventorySpace() {
        auto* page = GetPage("pageEntrustDungeonSettlement");
        if (!page) return true;
        auto* cls = ClassOf(page);
        const auto* fn = r_.TryMethod(cls, "HasEnoughInventorySpace", "System.Boolean");
        if (!fn) return true;
        return r_.Value<bool>(r_.Invoke(fn, page));
    }

    bool RestartMultiDungeon() {
        ClosePage("pageDungeonReward");
        ClosePage("pageReward");
        if (auto* page = GetPage("pageEntrustDungeonSettlement")) {
            auto* cls = ClassOf(page);
            if (const auto* fn = r_.TryMethod(cls, "OnRestartBtnClick", "System.Void")) {
                r_.Invoke(fn, page);
                return true;
            }
        }
        auto* dmgr = StaticProp(kAzurWorld, "get_DungeonMgr", kDungeonMgr);
        if (!dmgr) return false;
        r_.Invoke(r_.Method(kDungeonMgr, "ReqMultiCampaignRestart", "System.Void"), dmgr);
        return true;
    }

    bool ExitMultiDungeon(bool fallbackNative) {
        ClosePage("pageDungeonReward");
        ClosePage("pageReward");
        if (!fallbackNative) {
            if (auto* page = GetPage("pageEntrustDungeonSettlement")) {
                auto* cls = ClassOf(page);
                if (const auto* fn = r_.TryMethod(cls, "OnQuitBtnClick", "System.Void")) {
                    r_.Invoke(fn, page);
                    return true;
                }
            }
            try {
                cabbird::plugins::xlua::Values v(r_);
                auto* store = v.GetGlobal("L_MultiDungeonStore");
                if (v.IsTable(store) &&
                    v.IsFunction(v.Get(store, "req_CSProtoMultiCampaignQuit"))) {
                    v.CallMethod(store, "req_CSProtoMultiCampaignQuit", {nullptr});
                    return true;
                }
            } catch (...) {}
            return false;
        }
        if (auto* multiMgr = StaticProp(kAzurWorld, "get_MultipleDungeonMgr", kMultiDungeonMgr)) {
            if (const auto* quitFn = r_.TryMethod(
                    kMultiDungeonMgr, "QuitDungeon", "System.Boolean",
                    {"System.Boolean", "System.Boolean"})) {
                bool imm = false;
                bool clearTeam = false;
                r_.Invoke(quitFn, multiMgr, {&imm, &clearTeam});
                return true;
            }
        }
        return false;
    }

    void CloseCommonPopups() {
        ClosePage("pageDungeonReward");
        ClosePage("pageReward");
    }

    bool IsPageOpen(std::string_view name) {
        auto* s = r_.String(name);
        const bool showed = r_.Value<bool>(r_.Invoke(
            r_.Method(kUiManager, "IsPageShowed", "System.Boolean", {"System.String"}, true),
            nullptr, {s}));
        if (showed) return true;
        return r_.Value<bool>(r_.Invoke(
            r_.Method(kUiManager, "IsPageOpeningOrOpened", "System.Boolean", {"System.String"},
                      true),
            nullptr, {s}));
    }

    void ClosePage(std::string_view name) {
        if (!IsPageOpen(name)) return;
        bool ignoreAnim = false;
        r_.Invoke(
            r_.Method(kUiManager, "Close", "System.Void",
                      {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action",
                       "System.Boolean"},
                      true),
            nullptr, {r_.String(name), nullptr, nullptr, &ignoreAnim});
    }

private:
    CabbirdIl2CppClassV1* ClassOf(Object* obj) const {
        return obj ? r_.Api().v1.il2cpp_object_get_class(obj) : nullptr;
    }

    Object* StaticProp(std::string_view type, std::string_view getter, std::string_view retType) {
        return r_.Invoke(r_.Method(type, getter, retType, {}, true));
    }

    std::int32_t PropInt32(Object* obj, std::string_view getter) {
        return r_.Value<std::int32_t>(
            r_.Invoke(r_.Method(ClassOf(obj), getter, "System.Int32"), obj));
    }

    std::string ReadLangProp(Object* obj, std::string_view getter) {
        auto* lang = r_.Invoke(
            r_.Method(ClassOf(obj), getter, "Lens.Gameplay.Modules.BigWorld.Config.LangString"),
            obj);
        if (!lang) return {};
        auto* str = r_.Invoke(r_.Method(ClassOf(lang), "ToString", "System.String"), lang);
        if (!str) return {};
        const auto text = r_.View().ReadString(str);
        return text ? *text : std::string{};
    }

    Object* GetPage(std::string_view name) {
        if (!IsPageOpen(name)) return nullptr;
        return r_.Invoke(
            r_.Method(kUiManager, "GetPage", "Azur.Gameplay.UI.Page", {"System.String"}, true),
            nullptr, {r_.String(name)});
    }

    std::uint32_t FindActiveStaminaChestBoxId(std::int32_t dungeonId) {
        auto* mgr = StaticProp(kAzurWorld, "get_StaminaChestMgr", kStaminaChestMgr);
        if (!mgr) return 0;
        auto* dict = r_.Ref(mgr, "m_ChestDic", "@ref");
        if (!dict) return 0;
        std::uint32_t firstBoxId = 0;
        bool sawOwnerDungeonId = false;
        for (auto* chestObj : r_.Items(dict, 32)) {
            if (!chestObj) continue;
            try {
                const auto boxId = r_.Read<std::uint32_t>(chestObj, "m_BoxId", "System.UInt32");
                if (boxId == 0) continue;
                if (firstBoxId == 0) firstBoxId = boxId;
                if (auto* data = r_.Ref(chestObj, "data", "@ref")) {
                    const auto ownerDid =
                        r_.Read<std::int32_t>(data, "ownerDungeonId", "System.Int32");
                    if (ownerDid > 0) sawOwnerDungeonId = true;
                    if (dungeonId > 0 && ownerDid == dungeonId) return boxId;
                }
            } catch (...) {}
        }
        return (dungeonId > 0 && sawOwnerDungeonId) ? 0 : firstBoxId;
    }

    std::vector<Object*> SnapshotList(Object* list, std::int32_t maxCount = 128) {
        std::vector<Object*> out;
        if (!list) return out;
        auto* cls = ClassOf(list);
        const auto count = r_.Value<std::int32_t>(
            r_.Invoke(r_.Method(cls, "get_Count", "System.Int32"), list));
        if (count <= 0) return out;
        const auto limit = std::min(count, maxCount);
        const auto* getItem = r_.TryMethod(cls, "get_Item", "@ref", {"System.Int32"});
        if (!getItem) getItem = r_.TryMethod(cls, "get_Item", "@value", {"System.Int32"});
        if (!getItem) return out;
        out.reserve(static_cast<std::size_t>(limit));
        for (std::int32_t i = 0; i < limit; ++i) {
            if (auto* elem = r_.Invoke(getItem, list, {&i})) out.push_back(elem);
        }
        return out;
    }

    std::vector<Object*> CollectAllWorldInteracts() {
        std::vector<Object*> items;
        auto* wim = StaticProp(kAzurWorld, "get_InteractMgr", kInteractMgr);
        if (!wim) return items;

        // 1. Direct read of m_AllWorldInteracts (Dictionary<int, WorldInteractObject>)
        //    because GetAllWorldInteracts may only include currently active/in-range entries.
        if (auto* dict = r_.Ref(wim, "m_AllWorldInteracts", "@ref")) {
            auto* dictCls = ClassOf(dict);
            const auto* containsKey =
                r_.TryMethod(dictCls, "ContainsKey", "System.Boolean", {"System.Int32"});
            const auto* getItem =
                r_.TryMethod(dictCls, "get_Item", "@ref", {"System.Int32"});
            if (containsKey && getItem) {
                // First try reading dictionary keys; fall back to probing small dungeon SIDs.
                std::vector<std::int32_t> keys;
                try {
                    if (const auto* getKeys = r_.TryMethod(dictCls, "get_Keys", "@ref")) {
                        keys = r_.Ints(r_.Invoke(getKeys, dict), 128);
                    }
                } catch (...) {}
                if (keys.empty()) {
                    for (std::int32_t sid = 1; sid <= 64; ++sid) keys.push_back(sid);
                }
                for (std::int32_t sid : keys) {
                    try {
                        auto k = sid;
                        if (!r_.Value<bool>(r_.Invoke(containsKey, dict, {&k}))) continue;
                        if (auto* obj = r_.Invoke(getItem, dict, {&k})) items.push_back(obj);
                    } catch (...) {}
                }
            }
        }

        // 2. Fallback: WorldInteractManager.GetAllWorldInteracts(ref List<...>)
        if (items.empty()) {
            if (const auto* getAll = r_.TryMethod(
                    kInteractMgr, "GetAllWorldInteracts", "System.Void",
                    {"System.Collections.Generic.List<Azur.Gameplay.World.WorldInteract.WorldInteractObject>&"})) {
                try {
                    const auto& api = r_.Api();
                    if (api.v1.il2cpp_method_get_param && api.il2cpp_class_from_type) {
                        if (const auto* paramType = api.v1.il2cpp_method_get_param(getAll, 0)) {
                            if (auto* listType = api.il2cpp_class_from_type(paramType)) {
                                Object* list = r_.New(listType, true);
                                r_.Invoke(getAll, wim, {&list});
                                items = SnapshotList(list, 128);
                            }
                        }
                    }
                } catch (...) {}
            }
        }
        return items;
    }

    Object* FindInteractByActionSuffix(std::string_view suffix) {
        const auto* getEnabled = r_.Method(kInteractObj, "get_IsEnabled", "System.Boolean");
        const auto* getAction = r_.Method(kInteractObj, "GetAction", kInteractAction);
        const auto* getConfigId = r_.TryMethod(kInteractObj, "GetConfigId", "System.Int32");
        const bool wantStartTrigger = (suffix == ".SetWorldObjComplete");

        for (auto* obj : CollectAllWorldInteracts()) {
            if (!obj) continue;
            try {
                if (!r_.Value<bool>(r_.Invoke(getEnabled, obj))) continue;
                if (auto* act = r_.Invoke(getAction, obj)) {
                    const auto full = r_.TypeName(act);
                    if (full.ends_with(suffix)) return obj;
                }
                if (wantStartTrigger && startTriggerConfigId_ > 0 && getConfigId) {
                    if (r_.Value<std::int32_t>(r_.Invoke(getConfigId, obj)) ==
                        startTriggerConfigId_)
                        return obj;
                }
            } catch (...) {}
        }
        return nullptr;
    }

    n::Runtime& r_;
    std::int32_t startTriggerConfigId_{};
};

} // namespace auto_dungeon

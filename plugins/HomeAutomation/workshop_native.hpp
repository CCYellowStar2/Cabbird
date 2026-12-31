#pragma once

// Workshop automation through the game's own home requests (each request was tried in game):
// - Hatching: PetManager.ReqHatchPetEgg(stake, egg) queues an egg on a hatch stake (WmbtHatch). A stake
//   holds GetMaxproduceQueueNum entries; an entry carries its egg in specialGuid, and a hatched entry is
//   collected with ReqProductFinishByPGuidList(stake, {entry}).
// - Cooking: ReqCook(pot, recipe, units, items, per-unit counts); fixed materials go into the same lists.
//   GetDefaultGradeMaterials(recipe, quality) is the game's own set of same-quality materials.
// - Goods: the goods page of the workbench and the studio. Outputs of the goods item type are goods; boards,
//   ingots and flours on that page are raw materials and are left out. ReqNormalProductStart orders them.
// Cooking and goods orders go out one at a time and count as taken once a material drops or a queue grows.
#include "cabbird/plugin_support/home_names.hpp"
#include "mill_native.hpp"
#include "task_schedule.hpp"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace cabbird::plugins::workshop {
using native::Object;
using native::Runtime;
using mill::Bag;
using mill::Building;
using mill::Call;
using mill::Have;
using mill::Int;
using mill::ItemName;
using mill::Pairs;
using mill::Products;
using mill::QueueItems;
using mill::Row;
using mill::ServerNow;
using mill::Store;
using mill::Text;
using Clock = std::chrono::steady_clock;

// Game configuration supplied by the package Profile.
struct Layout {
    std::int32_t cookGroup{}, cookShopGroup{}, workbenchGroup{}, studioGroup{}, goodsTab{}, goodsItemType{};
};

struct Material {
    int item{}, per{};
    std::string name;
    int have{};
};
struct EggKind {
    int id{}, free{};  // free: eggs not queued, not hatching and not locked
    std::string name;
};
struct HatchingEgg {
    std::uint32_t guid{};
    int kind{};
    int card{};
    std::vector<int> affixes;
    std::string name;
    std::vector<std::string> possible;
    std::string description;
    std::string poolProbability;
};
struct Stake {
    std::uint32_t guid{};
    int queued{}, max{}, ready{};
};
struct CookGroup {
    int group{};
    std::map<int, int> items;  // quality -> item
};
struct CookRecipe {
    int id{}, price{};  // price: today's sell price change, percent
    bool locked{};
    std::string name;
    std::vector<CookGroup> groups;  // materials whose quality decides the dish
};
struct Good {
    int id{}, out{}, outCount{1}, price{}, type{};  // price: today's change in percent; type: TDCommonItem type
    bool locked{};
    std::string name;
    std::vector<Material> materials;
    int building{};  // buildId of the facility that offers this recipe
    std::vector<int> picks;  // chosen optional material per materialSelect group (TDProductsMaterialGroup row ids)
    std::vector<int> optionItems;  // candidate item ids of the optional material group, for UI switching
};
struct Site {
    std::uint32_t guid{};
    int queued{}, max{}, left{}, done{};
    int building{};  // buildId of the facility this queue belongs to
};
// One cooking or goods order. key: the job it belongs to; items/per: materials and amount per unit.
struct Order {
    int key{}, recipe{}, product{};
    std::vector<int> items, per;
    std::vector<int> picks;  // ReqNormalProductStart: chosen optional material ids
};
enum class Outcome { Sent, Wait, Full, Idle, NoSite };
struct OrderResult {
    Outcome outcome{};
    int confirmedKey{}, confirmedUnits{}, refusedKey{}, collected{};
    home_schedule::Wake wake;
};

inline std::vector<int> Numbers(const std::string& text, char separator) {
    std::vector<int> result;
    std::size_t start{};
    while (start <= text.size()) {
        const auto end = std::min(text.find(separator, start), text.size());
        try { result.push_back(std::stoi(text.substr(start, end - start))); } catch (...) {}
        start = end + 1;
    }
    return result;
}
// Element particles (700..708) are currency balances on MyPlayerData, not bag items.
inline int GoodsHave(Runtime& r, Object* bag, int item) {
    if (item >= 700 && item <= 708) {
        auto* player = r.Invoke(r.Method(mill::World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
        auto* mine = player ? Call(r, player, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData") : nullptr;
        if (!mine) return 0;
        auto cid = static_cast<std::int32_t>(item);
        const auto value = r.Value<std::int64_t>(Call(r, mine, "GetCurrencyNum", "System.Int64", {"System.Int32"}, {&cid}));
        return static_cast<int>(std::min<std::int64_t>(value, INT32_MAX));
    }
    return Have(r, bag, item);
}
inline std::string GoodsItemName(Runtime& r, int item) {
    if (item >= 700 && item <= 708) {
        static const char* const names[] = {"地元素微粒", "水元素微粒", "火元素微粒", "风元素微粒", "冰元素微粒", "雷元素微粒", "木元素微粒", "光元素微粒", "暗元素微粒"};  // i18n-data: element-particle names from game data
        return names[item - 700];
    }
    return ItemName(r, item);
}

// TDProducts.material and rewardId are "type#item#count" entries joined by '|'.
inline std::vector<std::pair<int, int>> Entries(Runtime& r, int product, const char* getter) {
    std::vector<std::pair<int, int>> result;
    auto* row = Row(r, "TDProducts", product);
    const auto text = row ? Text(r, Call(r, row, getter, "System.String")) : std::string{};
    std::size_t start{};
    while (start < text.size()) {
        const auto end = std::min(text.find('|', start), text.size());
        const auto fields = Numbers(text.substr(start, end - start), '#');
        if (fields.size() >= 3) result.emplace_back(fields[1], fields[2]);
        start = end + 1;
    }
    return result;
}
inline std::vector<Building> Buildings(Runtime& r, std::initializer_list<std::int32_t> groups) {
    std::vector<Building> result;
    auto* builds = Call(r, Store(r), "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    for (auto* build : r.Items(builds, 4096)) {
        if (!build) continue;
        const auto id = static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"));
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        if (std::find(groups.begin(), groups.end(), group) == groups.end()) continue;
        result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"), id});
    }
    std::sort(result.begin(), result.end(), [](const Building& a, const Building& b) { return a.guid < b.guid; });
    return result;
}
inline int MaxQueue(Runtime& r, Object* module, std::int32_t building) {
    return r.Value<std::int32_t>(Call(r, module, "GetMaxproduceQueueNum", "System.Int32", {"System.Int32"}, {&building}));
}
inline Object* UIntArray(Runtime& r, const std::vector<int>& values) {
    auto* array = r.Array(r.Class("System.UInt32"), values.size());
    for (std::size_t i{}; i < values.size(); ++i) r.ArraySet(array, i, r.Box(static_cast<std::uint32_t>(values[i])));
    return array;
}
inline std::vector<Object*> PageList(Runtime& r, Object* module, std::int32_t building, std::int32_t tab) {
    return r.Items(Call(r, module, "GetProductDataListForPageProduct",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductConfigData>",
        {"System.Int32", "System.Int32"}, {&building, &tab}), 1024);
}

// ------------------------------------------------------------------------------------------------
// Hatching

class Hatchery {
public:
    void Reset() {
        pending_.reset();
        refused_.clear();
        observedQueued_.clear();
        cancelled_.clear();
        collecting_.clear();
        baselinePending_ = false;
    }
    void Begin() {
        Reset();
        baselinePending_ = true;
    }

    std::vector<Stake> Stakes(Runtime& r) {
        std::vector<Stake> result;
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        for (const auto& stake : Find(r)) {
            Stake row{stake.guid, 0, MaxQueue(r, module, stake.id), 0};
            for (auto* entry : QueueItems(r, stake.data)) {
                ++row.queued;
                if (Ready(r, entry, now)) ++row.ready;
            }
            result.push_back(row);
        }
        return result;
    }

    std::vector<EggKind> Kinds(Runtime& r, const std::vector<int>& affixes = {}) {
        std::map<int, int> free;
        for (const auto& egg : Eggs(r))
            if (egg.free && (affixes.empty() || std::any_of(egg.affixes.begin(), egg.affixes.end(),
                [&](int affix) { return std::find(affixes.begin(), affixes.end(), affix) != affixes.end(); })))
                ++free[egg.kind];
        std::vector<EggKind> result;
        for (const auto& [kind, count] : free) result.push_back({kind, count, EggName(r, kind)});
        return result;
    }
    std::vector<int> AffixIds(Runtime& r) {
        std::set<int> ids;
        // The complete affix table (1..12 in the current build): 资质, 异色,
        // 闪光 and 星彩, both probability-up and guaranteed variants. Show all
        // of them even when no currently free egg carries that affix.
        for (int id = 1; id <= 200; ++id)
            try { if (Row(r, "TDEggAffix", id)) ids.insert(id); } catch (...) {}
        return {ids.begin(), ids.end()};
    }
    std::string AffixName(Runtime& r, int affix) {
        try {
            auto* row = Row(r, "TDEggAffix", affix);
            if (!row) return {};
            const auto plain = [](std::string value) {
                for (std::size_t start = value.find('<'); start != std::string::npos;
                     start = value.find('<', start)) {
                    const auto end = value.find('>', start);
                    if (end == std::string::npos) break;
                    value.erase(start, end - start + 1);
                }
                return value;
            };
            const auto read = [&](const char* getter) -> std::string {
                try {
                    if (auto* m = r.TryMethod("Azur.Gameplay.Table.TDEggAffix", getter, "System.String", {}, false)) {
                        const auto value = Text(r, r.Invoke(m, row));
                        if (!value.empty()) return plain(value);
                    }
                } catch (...) {}
                try {
                    if (auto* m = r.TryMethod("Azur.Gameplay.Table.TDEggAffix", getter,
                            "Lens.Gameplay.Modules.BigWorld.Config.LangString", {}, false)) {
                        auto* localized = r.Invoke(m, row);
                        if (localized) {
                            const auto value = Text(r, r.Invoke(
                                r.Method("Lens.Gameplay.Modules.BigWorld.Config.LangString", "get_value",
                                    "System.String", {}, false), localized));
                            if (!value.empty()) return plain(value);
                        }
                    }
                } catch (...) {}
                return {};
            };
            const auto name = read("get_name");
            const auto affixName = read("get_affixname");
            const auto text = read("get_affixtxt");
            // Match the game's own egg tooltip: the coloured category badge
            // (资质/闪光/星彩) followed by the description. get_name is an
            // internal short name like "高个体值概率+" and is not shown there.
            std::string label;
            if (!affixName.empty() && !text.empty()) label = affixName + "：" + text;
            else if (!affixName.empty()) label = affixName;
            else if (!text.empty()) label = text;
            if (!name.empty()) label = label.empty() ? name : label + "（" + name + "）";
            return label;
        } catch (...) {}
        return {};
    }
    std::vector<HatchingEgg> Hatching(Runtime& r) {
        std::vector<HatchingEgg> result;
        const auto eggs = Eggs(r);
        for (const auto& stake : Find(r)) {
            for (auto* entry : QueueItems(r, stake.data)) {
                try {
                    // Incubator entries carry the egg GUID in specialGuid; the
                    // egg itself is not necessarily returned by GetAllEgg once
                    // it has been queued.
                    const auto guid = r.Read<std::uint32_t>(entry, "specialGuid", "System.UInt32");
                    if (!guid) continue;
                    const auto egg = std::find_if(eggs.begin(), eggs.end(), [&](const auto& candidate) {
                        return candidate.guid == guid;
                    });
                    if (egg != eggs.end()) {
                        auto hatching = HatchingEgg{egg->guid, egg->kind, egg->card, egg->affixes,
                                                     EggName(r, egg->kind), {}, {}, {}};
                        hatching.description = EggDescription(r, egg->kind);
                        hatching.possible = PossiblePets(r, egg->kind);
                        hatching.poolProbability = EggPoolProbability(r, egg->kind);
                        result.push_back(std::move(hatching));
                    }
                    else
                        result.push_back({guid, 0, 0, {}, {}, {}, {}, {}});
                } catch (...) {}
            }
        }
        return result;
    }
    static std::vector<std::string> PossiblePets(Runtime& r, int eggKind) {
        std::vector<std::string> result;
        auto* egg = Row(r, "TDPetEgg", eggKind);
        if (!egg) return result;
        // The egg's own hatch pools live in TDEggPoolitem (same id as TDPetEgg).
        // probList is the rarity rule (egg_prob_list), not a species pool.
        std::vector<std::pair<int, int>> entries;
        try {
            auto* item = Row(r, "TDEggPoolitem", eggKind);
            if (!item) return result;
            for (const char* getter : {"get_kipopool1", "get_kipopool2", "get_kipopool3", "get_kipopool4"}) {
                const auto poolId = Int(r, item, getter);
                if (poolId <= 0) continue;
                auto* pool = Row(r, "TDEggPooltype", poolId);
                if (!pool) continue;
                auto* rows = Call(r, pool, "get_poolTypeProb",
                    "System.Collections.Generic.List<System.Collections.Generic.List<System.Int32>>");
                for (auto* inner : r.Items(rows, 512)) {
                    try {
                        const auto pair = r.Ints(inner, 2u);
                        if (pair.size() >= 2) entries.emplace_back(pair[0], pair[1]);
                    } catch (...) {}
                }
            }
        } catch (...) {}
        std::int64_t total{};
        for (const auto& [petId, weight] : entries) total += weight;
        for (const auto& [petId, weight] : entries) {
            try {
                auto* pet = Row(r, "TDPet", petId);
                std::string name;
                if (pet) {
                    auto* localized = Call(r, pet, "get_name",
                        "Lens.Gameplay.Modules.BigWorld.Config.LangString");
                    if (localized) name = Text(r, Call(r, localized, "get_value", "System.String"));
                }
                if (name.empty()) name = std::to_string(petId);
                std::string label = name;
                if (total > 0) {
                    const auto percent = 100.0 * static_cast<double>(weight) / static_cast<double>(total);
                    char suffix[32]{};
                    std::snprintf(suffix, sizeof(suffix), " %.2f%%", percent);
                    label += suffix;
                }
                result.push_back(std::move(label));
            } catch (...) {}
        }
        return result;
    }

    static std::string EggDescription(Runtime& r, int eggKind) {
        auto* row = Row(r, "TDPetEgg", eggKind);
        if (!row) return {};
        try {
            auto* localized = Call(r, row, "get_desc",
                "Lens.Gameplay.Modules.BigWorld.Config.LangString");
            if (!localized) return {};
            auto value = Text(r, Call(r, localized, "get_value", "System.String"));
            for (std::size_t start = value.find('<'); start != std::string::npos;
                 start = value.find('<', start)) {
                const auto end = value.find('>', start);
                if (end == std::string::npos) break;
                value.erase(start, end - start + 1);
            }
            return value;
        } catch (...) { return {}; }
    }
    static std::string EggPoolProbability(Runtime& r, int eggKind) {
        try {
            auto* egg = Row(r, "TDPetEgg", eggKind);
            if (!egg) return {};
            const auto poolId = Int(r, egg, "get_probList");
            auto* pool = poolId > 0 ? Row(r, "TDEggProbList", poolId) : nullptr;
            if (!pool) return {};
            std::int64_t total{};
            for (const char* getter : {"get_probability_SSR", "get_probability_SR",
                                       "get_probability_R5", "get_probability_R4", "get_probability_R3",
                                       "get_probability_R2", "get_probability_R1"}) {
                try {
                    auto* m = r.TryMethod("Azur.Gameplay.Table.TDEggProbList", getter, "System.Int32", {}, false);
                    if (m) total += r.Value<std::int32_t>(r.Invoke(m, pool));
                } catch (...) {}
            }
            if (total <= 0) return {};
            char text[32]{};
            std::snprintf(text, sizeof(text), "%.2f%%", 100.0 * static_cast<double>(total) / 10000.0);
            return text;
        } catch (...) { return {}; }
    }
    std::vector<HatchingEgg> GuaranteedFlashEggs(Runtime& r) {
        std::vector<HatchingEgg> result;
        for (const auto& egg : Eggs(r))
            if (egg.free && (std::find(egg.affixes.begin(), egg.affixes.end(), 5) != egg.affixes.end() ||
                             std::find(egg.affixes.begin(), egg.affixes.end(), 6) != egg.affixes.end()))
                result.push_back({egg.guid, egg.kind, egg.card, egg.affixes, EggName(r, egg.kind), {}, {}, {}});
        return result;
    }
    // Give only eggs carrying a flash affix (TDEggAffix 5 闪光概率+ or 6 必定闪光)
    // the prismatic star card (item 1000091). ReqSetEggCatchCard changes a single
    // egg's chosen hatch card; the game applies the server-confirmed change.
    void SetPrismaticForSelected(Runtime& r, const std::vector<std::uint32_t>& selected, double confirmWait) {
        if (selected.empty()) { cardRequests_.clear(); return; }
        auto* bag = Bag(r);
        if (!bag || Have(r, bag, 1000091) <= 0) return;
        auto* manager = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_petMgr",
            "Azur.Gameplay.PlayerModule.PetManager", {}, true));
        if (!manager) return;
        const auto now = Clock::now();
        for (const auto& egg : Eggs(r)) {
            if (!egg.free || egg.card == 1000091 ||
                std::find(selected.begin(), selected.end(), egg.guid) == selected.end() ||
                (std::find(egg.affixes.begin(), egg.affixes.end(), 5) == egg.affixes.end() &&
                 std::find(egg.affixes.begin(), egg.affixes.end(), 6) == egg.affixes.end())) continue;
            if (const auto it = cardRequests_.find(egg.guid);
                it != cardRequests_.end() && Seconds(it->second) < confirmWait) continue;
            auto guid = egg.guid;
            auto card = std::uint32_t{1000091};
            r.Invoke(r.Method("Azur.Gameplay.PlayerModule.PetManager", "ReqSetEggCatchCard", "System.Void",
                {"System.UInt32", "System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback"}), manager,
                {&guid, &card, nullptr});
            cardRequests_[egg.guid] = now;
        }
    }

    struct TickResult {
        int sent{}, collected{}, cancelled{};
        int skipped{};      // wanted eggs whose catch card the bag lacks
        int missingCard{};  // one such card, 0 for none
        std::string cardError;  // why catch cards could not be read; eggs then go out without the card check
        home_schedule::Wake wake;
    };
    // kinds: egg kinds to hatch, in priority order.
    TickResult Tick(Runtime& r, const std::vector<int>& kinds, bool collect, double confirmWait,
                    const std::vector<int>& affixes = {}) {
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        const auto stakes = Find(r);
        int collected{};
        if (collect) {
            for (const auto& stake : stakes)
                for (auto* entry : QueueItems(r, stake.data)) {
                    if (!Ready(r, entry, now)) continue;
                    const auto guid = r.Read<std::uint32_t>(entry, "guid", "System.UInt32");
                    const auto key = (static_cast<std::uint64_t>(stake.guid) << 32) | guid;
                    if (const auto it = collecting_.find(key); it != collecting_.end() && Seconds(it->second) < confirmWait) continue;
                    collecting_[key] = Clock::now();
                    auto building = stake.guid;
                    r.Invoke(r.Method(mill::ProductModule, "ReqProductFinishByPGuidList", "System.Void",
                        {"System.UInt32", "System.UInt32[]", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}),
                        module, {&building, UIntArray(r, {static_cast<int>(guid)}), nullptr});
                    ++collected;
                }
        }
        TickResult result{0, collected};
        if (kinds.empty() || stakes.empty()) {
            if (!collected) result.wake = home_schedule::Idle();
            return result;
        }
        // Hatching uses the egg's catch card. With none left the game refuses the egg with a message, and
        // every following egg would show it again, so eggs whose card is used up are skipped. The bag is
        // read again every check, so they go out once the player adds cards.
        std::vector<Egg> eggs;
        try {
            eggs = Eggs(r, &result.cardError);
        } catch (...) {
            // Collect requests already went out: report them, and the next check reads the eggs again.
            if (!collected) throw;
            return result;
        }
        if (baselinePending_) {
            for (const auto& egg : eggs)
                if (egg.stake != 0) observedQueued_.insert(egg.guid);
            baselinePending_ = false;
        } else {
            for (const auto& egg : eggs) {
                if (egg.stake != 0) observedQueued_.insert(egg.guid);
                else if (observedQueued_.erase(egg.guid) != 0) {
                    cancelled_.insert(egg.guid);
                    ++result.cancelled;
                }
            }
        }
        Object* bag{};
        try {
            bag = Bag(r);
        } catch (...) {
            if (!collected) throw;
            return result;
        }
        std::map<int, int> cards;
        // TDPetEgg has no card count, and the hatch page shows 1 card per egg, so one in the bag is enough.
        // A card id that is not 0 always counts as needed; an unknown id has no stock and the egg is skipped.
        const auto stocked = [&](int card) {
            if (card == 0) return true;
            const auto [it, added] = cards.try_emplace(card);
            if (added) it->second = Have(r, bag, card);
            return it->second > 0;
        };
        const auto wanted = [&](const Egg& egg) {
            return egg.free && !refused_.contains(egg.guid) && !cancelled_.contains(egg.guid) &&
                std::find(kinds.begin(), kinds.end(), egg.kind) != kinds.end() &&
                (affixes.empty() || std::any_of(egg.affixes.begin(), egg.affixes.end(),
                    [&](int affix) { return std::find(affixes.begin(), affixes.end(), affix) != affixes.end(); }));
        };
        for (const auto& egg : eggs) {
            if (!wanted(egg) || stocked(egg.card)) continue;
            ++result.skipped;
            if (!result.missingCard) result.missingCard = egg.card;
        }
        // Confirm the pending request only when this exact egg GUID appears on its target stake.
        // If it is still absent after confirmWait, treat the request as refused.
        if (pending_) {
            const bool queued = std::any_of(eggs.begin(), eggs.end(), [&](const Egg& e) {
                return e.guid == pending_->egg && e.stake == pending_->stake;
            });
            if (queued) pending_.reset();
            else if (Seconds(pending_->sent) < confirmWait) return result;
            else {
                refused_.insert(pending_->egg);
                pending_.reset();
            }
        }
        const Egg* chosen{};
        for (const auto kind : kinds) {
            for (const auto& egg : eggs)
                if (egg.kind == kind && wanted(egg) && stocked(egg.card)) {
                    chosen = &egg;
                    break;
                }
            if (chosen) break;
        }
        if (!chosen) {
            result.wake = NextWake(r, stakes, now, collect, collected > 0, confirmWait);
            return result;
        }
        const Building* bestStake{};
        int bestLoad = 0, bestCap = 0;
        for (const auto& stake : stakes) {
            // Eggs already given to the stake hold a place even before its queue shows them.
            const auto queued = static_cast<int>(QueueItems(r, stake.data).size());
            const auto held = static_cast<int>(std::count_if(eggs.begin(), eggs.end(),
                [&](const Egg& e) { return e.stake == stake.guid; }));
            const int load = std::max(queued, held);
            const int cap = MaxQueue(r, module, stake.id);
            if (load >= cap) continue;
            if (!bestStake || std::tuple(load, -cap, stake.guid) < std::tuple(bestLoad, -bestCap, bestStake->guid)) {
                bestStake = &stake;
                bestLoad = load;
                bestCap = cap;
            }
        }
        if (bestStake) {
            auto* manager = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_petMgr",
                "Azur.Gameplay.PlayerModule.PetManager", {}, true));
            native::Require(manager != nullptr, "Kibo manager is not active");
            auto building = bestStake->guid;
            auto guid = chosen->guid;
            r.Invoke(r.Method("Azur.Gameplay.PlayerModule.PetManager", "ReqHatchPetEgg", "System.Void",
                {"System.UInt32", "System.UInt32", "Azur.Gameplay.Core.Net.OnNetMsgCallback"}), manager, {&building, &guid, nullptr});
            pending_ = Pending{guid, bestStake->guid, Clock::now()};
            ++result.sent;
        }
        if (result.sent == 0) result.wake = NextWake(r, stakes, now, collect, collected > 0, confirmWait);
        return result;
    }
    [[nodiscard]] bool Refused() const noexcept { return !refused_.empty(); }

private:
    struct Egg {
        std::uint32_t guid{};
        int kind{};
        bool free{};
        std::uint32_t stake{};  // the hatch stake holding it, 0 for none
        int card{};             // the catch card item it hatches with: its own, else the default, 0 for none
        std::vector<int> affixes;  // PetEggData.affixList
    };
    struct Pending {
        std::uint32_t egg{}, stake{};
        Clock::time_point sent;
    };
    static double Seconds(Clock::time_point since) { return std::chrono::duration<double>(Clock::now() - since).count(); }
    // A ready entry waits for its finish request's reply first. While that reply is outstanding the
    // configured interval is the retry cadence. A running entry wakes the tick at its finish time,
    // and a finish request already cooling down wakes it when the request may be repeated.
    home_schedule::Wake NextWake(Runtime& r, const std::vector<Building>& stakes, double now, bool collect,
                                 bool requestInFlight, double confirmWait) {
        if (requestInFlight) return home_schedule::Immediate();
        home_schedule::Timers timers;
        const auto localNow = Clock::now();
        for (const auto& stake : stakes) {
            for (auto* entry : QueueItems(r, stake.data)) {
                if (!entry) continue;
                const auto finish = static_cast<double>(r.Read<std::uint32_t>(entry, "finishTime", "System.UInt32"));
                if (finish > now) {
                    timers.After(finish - now);
                    continue;
                }
                if (finish <= 0) continue;
                if (!collect) continue;
                const auto guid = r.Read<std::uint32_t>(entry, "guid", "System.UInt32");
                const auto key = (static_cast<std::uint64_t>(stake.guid) << 32) | guid;
                const auto it = collecting_.find(key);
                if (it == collecting_.end()) return home_schedule::Immediate();
                const double remaining = confirmWait - std::chrono::duration<double>(localNow - it->second).count();
                if (remaining > 0.0) timers.After(remaining);
                else return home_schedule::Immediate();
            }
        }
        return timers.Any() ? home_schedule::Timed(timers.Best()) : home_schedule::Idle();
    }
    static std::vector<Building> Find(Runtime& r) {
        const auto hatch = r.Enum("Protocal.Cs.WorldMapBuildType", "WmbtHatch");
        std::vector<Building> result;
        auto* builds = Call(r, Store(r), "GetBuildDatas",
            "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
        for (auto* build : r.Items(builds, 4096)) {
            if (!build || r.Value<std::int32_t>(Call(r, build, "GetBuildType", "Protocal.Cs.WorldMapBuildType")) != hatch) continue;
            result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"),
                              static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"))});
        }
        std::sort(result.begin(), result.end(), [](const Building& a, const Building& b) { return a.guid < b.guid; });
        return result;
    }
    // A running entry has its finish time; entries behind it have none yet.
    static bool Ready(Runtime& r, Object* entry, double now) {
        const auto finish = r.Read<std::uint32_t>(entry, "finishTime", "System.UInt32");
        return finish > 0 && finish <= now;
    }
    // cardError: read each egg's catch card, for hatching only; null leaves cards 0. The egg list is also read
    // every check for the kinds on the page, which runs ahead of cooking and goods, so a client without the
    // card members must not stop it: the reason goes to cardError and every card stays 0 (no card check).
    static std::vector<Egg> Eggs(Runtime& r, std::string* cardError = nullptr) {
        auto* players = r.Invoke(r.Method("Lens.Gameplay.Modules.Azur.AzurWorld", "get_playerMgr",
            "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
        native::Require(players != nullptr, "Player manager is not active");
        auto* data = Call(r, players, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData");
        native::Require(data != nullptr, "Player data is not active");
        auto* store = Call(r, data, "get_petData", "Lens.Gameplay.UI.PetStore");
        native::Require(store != nullptr, "Kibo store is not active");
        const auto normal = r.Enum("Protocal.Cs.PetEggHatchState", "PehsNormal");
        bool cards = cardError != nullptr;
        const auto readCard = [&](auto&& read) -> std::uint32_t {
            if (!cards) return 0;
            try {
                return read();
            } catch (const std::exception& error) {
                *cardError = error.what();
                cards = false;
                return 0;
            }
        };
        const auto fallback = readCard([&] { return r.Value<std::uint32_t>(Call(r, store, "GetDefaultCatchCardId", "System.UInt32")); });
        std::vector<Egg> result;
        for (auto* egg : r.Items(Call(r, store, "GetAllEgg",
                 "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.PetEggData>"), 100000)) {
            if (!egg) continue;
            const auto stake = r.Read<std::uint32_t>(egg, "hatchBuildGuid", "System.UInt32");
            const auto card = readCard([&] { return r.Read<std::uint32_t>(egg, "cardId", "System.UInt32"); });
            result.push_back({r.Read<std::uint32_t>(egg, "guid", "System.UInt32"),
                              static_cast<int>(r.Read<std::uint32_t>(egg, "configId", "System.UInt32")),
                              r.Read<std::int32_t>(egg, "hatchState", "@enum32") == normal &&
                                  !r.Read<bool>(egg, "lockState", "System.Boolean") && stake == 0,
                              stake, static_cast<int>(card ? card : fallback)});
            try {
                auto* affixList = r.Read<Object*>(egg, "affixList",
                    "System.Collections.Generic.List<System.UInt32>");
                // Ints() expects System.Int32 elements; affixList is List<UInt32>.
                for (auto* value : r.Items(affixList, 64))
                    result.back().affixes.push_back(static_cast<int>(r.Value<std::uint32_t>(value)));
            } catch (...) {}
        }
        if (cardError && !cards)
            for (auto& egg : result) egg.card = 0;
        return result;
    }
    static std::string EggName(Runtime& r, int id) {
        if (const auto* name = home_names::Shared().Find(home_names::Egg, id)) return *name;
        auto* row = Row(r, "TDPetEgg", id);
        auto* name = row ? Call(r, row, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString") : nullptr;
        return name ? Text(r, Call(r, name, "get_value", "System.String")) : std::string{};
    }

    std::optional<Pending> pending_;
    std::set<std::uint32_t> refused_;
    std::set<std::uint32_t> observedQueued_, cancelled_;
    bool baselinePending_{};
        std::map<std::uint64_t, Clock::time_point> collecting_;
        std::map<std::uint32_t, Clock::time_point> cardRequests_;
};

// ------------------------------------------------------------------------------------------------
// Cooking and goods: buildings that take one order at a time

class Producer {
public:
    void Reset() { pending_.reset(); refused_.clear(); collecting_.clear(); }
    [[nodiscard]] bool Refused() const noexcept { return !refused_.empty(); }
    [[nodiscard]] bool RefusedKey(int key) const { return refused_.contains(key); }

    std::vector<Site> Sites(Runtime& r, const std::vector<Building>& buildings) {
        std::vector<Site> result;
        auto* module = Products(r, Store(r));
        const auto now = ServerNow(r);
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            result.push_back({building.guid, queue.count, MaxQueue(r, module, building.id), queue.left, queue.done, building.id});
        }
        return result;
    }

    // orders: candidates in priority order, each with the most units wanted now (0 = skip).
    // allowed(building id, recipe): whether a building can make a recipe. cook: ReqCook, else ReqNormalProductStart.
    template<class Allowed>
    OrderResult Tick(Runtime& r, const std::vector<Building>& buildings, const std::vector<std::pair<Order, int>>& orders,
                     Allowed&& allowed, bool cook, bool collect, double confirmWait) {
        OrderResult result;
        if (buildings.empty()) { result.outcome = Outcome::NoSite; return result; }
        auto* module = Products(r, Store(r));
        auto* bag = Bag(r);
        const auto now = ServerNow(r);
        if (collect) result.collected = Collect(r, module, buildings, now, confirmWait);
        // A confirmed or refused order returns first: the caller takes it off the targets before the next order.
        if (pending_) {
            int queued = -1;
            for (const auto& building : buildings)
                if (building.guid == pending_->building) queued = static_cast<int>(QueueItems(r, building.data).size());
            if (GoodsHave(r, bag, pending_->item) < pending_->before || queued > pending_->queued) {
                result.confirmedKey = pending_->key;
                result.confirmedUnits = pending_->units;
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            } else if (std::chrono::duration<double>(Clock::now() - pending_->sent).count() < confirmWait) {
                result.outcome = Outcome::Wait;
                return result;
            } else {
                result.refusedKey = pending_->key;
                refused_.insert(pending_->key);
                pending_.reset();
                result.outcome = Outcome::Wait;
                return result;
            }
        }
        std::vector<int> queued, left, maxQ;
        queued.reserve(buildings.size());
        left.reserve(buildings.size());
        maxQ.reserve(buildings.size());
        bool room{};
        for (const auto& building : buildings) {
            const auto q = mill::Progress(r, building.data, now);
            const int cap = MaxQueue(r, module, building.id);
            queued.push_back(q.count);
            left.push_back(q.left);
            maxQ.push_back(cap);
            room = room || q.count < cap;
        }
        // Full: every queue is taken, orders wait. Idle: a queue is free but no order can go now.
        if (!room) {
            result.outcome = Outcome::Full;
            result.wake = NextWake(r, buildings, now, collect, result.collected > 0, confirmWait);
            return result;
        }
        for (const auto& [order, wanted] : orders) {
            if (wanted <= 0 || refused_.contains(order.key) || order.items.empty()) continue;
            int totalAffordable = wanted;
            for (std::size_t i{}; i < order.items.size(); ++i)
                totalAffordable = std::min(totalAffordable, order.per[i] > 0 ? GoodsHave(r, bag, order.items[i]) / order.per[i] : 0);
            if (totalAffordable <= 0) continue;
            std::int32_t product = order.product;
            const auto limit = r.Value<std::int32_t>(Call(r, module, "GetMaxCanProductNum", "System.Int32", {"System.Int32"}, {&product}));
            const int perSlotMax = limit > 0 ? limit : Int(r, Row(r, "TDProducts", product), "get_numberLimit");
            if (perSlotMax <= 0) continue;

            // Balance across all eligible buildings that have a free queue slot:
            // pick the least-loaded eligible building (preferring higher-capacity tier on ties)
            // and cap this batch to its fair water-filling share so parallel benches share work evenly.
            std::size_t bestIdx = buildings.size();
            std::int64_t eligibleLeftSum = 0;
            int eligibleCount = 0;
            for (std::size_t i{}; i < buildings.size(); ++i) {
                if (queued[i] >= maxQ[i] || !allowed(buildings[i].id, order.recipe)) continue;
                ++eligibleCount;
                eligibleLeftSum += std::max(0, left[i]);
                if (bestIdx == buildings.size() ||
                    std::tuple(left[i], queued[i], -maxQ[i], i) <
                    std::tuple(left[bestIdx], queued[bestIdx], -maxQ[bestIdx], bestIdx)) {
                    bestIdx = i;
                }
            }
            if (eligibleCount == 0 || bestIdx >= buildings.size()) continue;

            const std::int64_t totalAfter = eligibleLeftSum + static_cast<std::int64_t>(totalAffordable);
            const std::int64_t fairTarget = (totalAfter + eligibleCount - 1) / eligibleCount;
            const int share = static_cast<int>(std::clamp<std::int64_t>(
                fairTarget - static_cast<std::int64_t>(std::max(0, left[bestIdx])), 1, totalAffordable));
            const int units = std::min({totalAffordable, share, perSlotMax});
            if (units <= 0) continue;

            const auto& building = buildings[bestIdx];
            const auto before = GoodsHave(r, bag, order.items.front());
            Send(r, module, cook, building.guid, order, units);
            pending_ = Pending{order.key, units, order.items.front(), before, building.guid, queued[bestIdx], Clock::now()};
            result.outcome = Outcome::Sent;
            return result;
        }
        result.outcome = Outcome::Idle;
        result.wake = NextWake(r, buildings, now, collect, result.collected > 0, confirmWait);
        return result;
    }

private:
    struct Pending {
        int key{}, units{}, item{}, before{};
        std::uint32_t building{};
        int queued{};
        Clock::time_point sent;
    };
    // A full queue or an unfinished target has no reason to be read again until its expected finish.
    // Collection is whole-queue only, so that event is the queue's total finish estimate.
    // A finish request already sent is acknowledged on the interval; a cooling-down request wakes
    // at its retry time. With no timed work, only an outside change can make progress.
    home_schedule::Wake NextWake(Runtime& r, const std::vector<Building>& buildings, double now, bool collect,
                                 bool requestInFlight, double confirmWait) {
        if (requestInFlight) return home_schedule::Immediate();
        home_schedule::Timers timers;
        const auto localNow = Clock::now();
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            if (queue.left > 0) {
                // Kibo workers can speed up active queues mid-craft, so cap the sleep to recheck promptly.
                if (queue.seconds > 0.0) timers.After(std::min(queue.seconds, 10.0));
                else return home_schedule::Immediate();
                continue;
            }
            if (!collect || queue.done <= 0) continue;
            const auto it = collecting_.find(building.guid);
            if (it == collecting_.end()) return home_schedule::Immediate();
            const double remaining = confirmWait - std::chrono::duration<double>(localNow - it->second).count();
            if (remaining > 0.0) timers.After(remaining);
            else return home_schedule::Immediate();
        }
        return timers.Any() ? home_schedule::Timed(timers.Best()) : home_schedule::Idle();
    }
    static void Send(Runtime& r, Object* module, bool cook, std::uint32_t building, const Order& order, int units) {
        auto guid = building;
        auto recipe = static_cast<std::uint32_t>(order.recipe);
        auto count = static_cast<std::uint32_t>(units);
        if (cook) {
            r.Invoke(r.Method(mill::ProductModule, "ReqCook", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, order.items), UIntArray(r, order.per), nullptr});
        } else {
            r.Invoke(r.Method(mill::ProductModule, "ReqNormalProductStart", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, UIntArray(r, order.picks), nullptr});
        }
    }
    // A building is collected once its whole queue is done, never halfway. A request is not repeated for the
    // same building within the confirm wait, so a full bag or a slow reply does not resend it every tick.
    int Collect(Runtime& r, Object* module, const std::vector<Building>& buildings, double now, double confirmWait) {
        int collected{};
        for (const auto& building : buildings) {
            const auto queue = mill::Progress(r, building.data, now);
            if (queue.left != 0 || queue.done <= 0 || !r.Value<bool>(Call(r, building.data, "CanReward", "System.Boolean"))) continue;
            if (const auto it = collecting_.find(building.guid);
                it != collecting_.end() && std::chrono::duration<double>(Clock::now() - it->second).count() < confirmWait) continue;
            collecting_[building.guid] = Clock::now();
            auto guid = building.guid;
            r.Invoke(r.Method(mill::ProductModule, "ReqProductFinish", "System.Void",
                {"System.UInt32", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}), module, {&guid, nullptr});
            ++collected;
        }
        return collected;
    }
    std::optional<Pending> pending_;
    std::set<int> refused_;
    std::map<std::uint32_t, Clock::time_point> collecting_;
};

// ------------------------------------------------------------------------------------------------
// Recipe and goods lists

inline std::vector<Building> CookBuildings(Runtime& r, const Layout& layout) {
    return Buildings(r, {layout.cookGroup, layout.cookShopGroup});
}
inline std::vector<Building> GoodsBuildings(Runtime& r, const Layout& layout, bool includeMaterials = false) {
    if (!includeMaterials) return Buildings(r, {layout.workbenchGroup, layout.studioGroup});
    // 4/5/6/7/8/17/18/19/21: furnace, spinning wheel, tannery table, elemental furnace, resonance altar,
    // and advanced production shops (smeltery, tannery, textile, smithy).
    return Buildings(r, {layout.workbenchGroup, layout.studioGroup, 17, 18, 19, 21, 4, 5, 6, 7, 8});
}

// Recipes of every cooking building. sites: recipe -> building ids that list it.
inline std::vector<CookRecipe> CookRecipes(Runtime& r, const Layout& layout, std::map<int, std::set<int>>& sites) {
    std::vector<CookRecipe> result;
    sites.clear();
    auto* module = Products(r, Store(r));
    std::set<int> seen;
    for (const auto& pot : CookBuildings(r, layout))
    for (auto* config : PageList(r, module, pot.id, -1)) {
        if (!config || !r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
        CookRecipe recipe;
        recipe.id = r.Read<std::int32_t>(config, "Id", "System.Int32");
        sites[recipe.id].insert(pot.id);
        if (!seen.insert(recipe.id).second) continue;
        recipe.locked = r.Read<bool>(config, "IsLock", "System.Boolean");
        recipe.price = r.Read<std::int32_t>(config, "PriceChangePercent", "System.Int32");
        const auto* name = home_names::Shared().Find(home_names::Recipe, recipe.id);
        recipe.name = name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String"));
        auto* row = Row(r, "TDProductsMultiQuality", recipe.id);
        if (!row) continue;
        for (const auto& need : Pairs(r, row, "get_calculateNeedMaterial")) {
            if (need.empty()) continue;
            CookGroup group{need[0], {}};
            auto* table = Row(r, "TDFoodMaterialGroup", need[0]);
            auto* items = table ? Call(r, table, "get_includeItems",
                "System.Collections.Generic.Dictionary<System.Int32,System.Int32>") : nullptr;
            for (auto* key : r.Keys(items, 256)) {
                auto item = r.Value<std::int32_t>(key);
                group.items[r.Value<std::int32_t>(Call(r, items, "get_Item", "System.Int32", {"System.Int32"}, {&item}))] = item;
            }
            recipe.groups.push_back(std::move(group));
        }
        result.push_back(std::move(recipe));
    }
    return result;
}

// The dish a recipe makes at one quality (TDProductsMultiQuality.productId is "quality#product").
inline int CookProduct(Runtime& r, int recipe, int quality) {
    auto* row = Row(r, "TDProductsMultiQuality", recipe);
    if (!row) return 0;
    for (const auto& output : Pairs(r, row, "get_productId"))
        if (output.size() >= 2 && output[0] == quality) return output[1];
    return 0;
}

// The game's same-quality materials for a recipe, with the items of overridden groups swapped for the
// item of the chosen quality. overrides: group -> quality.
inline std::vector<Material> CookMaterials(Runtime& r, const CookRecipe& recipe, int quality, const std::map<int, int>& overrides) {
    std::vector<Material> result;
    auto* module = Products(r, Store(r));
    auto* bag = Bag(r);
    std::int32_t id = recipe.id, grade = quality;
    for (auto* entry : r.Items(Call(r, module, "GetDefaultGradeMaterials",
             "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductMaterialData>",
             {"System.Int32", "System.Int32"}, {&id, &grade}), 64)) {
        if (!entry) continue;
        int item = r.Read<std::int32_t>(entry, "ItemId", "System.Int32");
        const int per = r.Read<std::int32_t>(entry, "ItemNum", "System.Int32");
        for (const auto& group : recipe.groups) {
            const auto chosen = overrides.find(group.group);
            if (chosen == overrides.end()) continue;
            const bool member = std::any_of(group.items.begin(), group.items.end(), [&](const auto& pair) { return pair.second == item; });
            if (!member) continue;
            if (const auto swap = group.items.find(chosen->second); swap != group.items.end()) item = swap->second;
            break;
        }
        result.push_back({item, per, ItemName(r, item), Have(r, bag, item)});
    }
    return result;
}

// Goods on the goods page of every workbench and studio. sites: recipe -> building ids that list it.
inline int MaterialOptionRow(Runtime& r, int group, int item, std::map<std::pair<int,int>, int>& cache) {
    const auto key = std::make_pair(group, item);
    if (const auto f = cache.find(key); f != cache.end()) return f->second;
    int found{};
    for (int id = 1; id <= 3000 && !found; ++id) {
        auto* row = Row(r, "TDProductsMaterialGroup", id);
        if (!row || Int(r, row, "get_materialGroupId") != group) continue;
        const auto mat = Text(r, Call(r, row, "get_material", "System.String"));
        if (mat.find("#" + std::to_string(item) + "#") != std::string::npos) found = id;
    }
    cache.emplace(key, found);
    return found;
}
inline std::vector<Good> Goods(Runtime& r, const Layout& layout, std::map<int, std::set<int>>& sites, bool includeMaterials, int charcoalWood, const std::vector<std::pair<int,int>>& chosen, std::map<std::pair<int,int>, int>& materialRows) {
    std::vector<Good> result;
    sites.clear();
    auto* module = Products(r, Store(r));
    auto* bag = Bag(r);
    std::set<int> seen;
    for (const auto& building : GoodsBuildings(r, layout, includeMaterials)) {
        // Workbench/studio use the trade-goods tab (1008); furnace/tannery/textile list their recipes on tab 0.
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", building.id), "get_groupId");
        const int tab = (group == layout.workbenchGroup || group == layout.studioGroup) ? layout.goodsTab : 0;
        for (auto* config : PageList(r, module, building.id, tab)) {
            if (!config) continue;
            const auto id = r.Read<std::int32_t>(config, "Id", "System.Int32");
            sites[id].insert(building.id);
            if (!seen.insert(id).second) continue;
            const auto reward = Entries(r, id, "get_rewardId");
            if (reward.empty()) continue;
            if (!includeMaterials && Int(r, Row(r, "TDCommonItem", reward.front().first), "get_type") != layout.goodsItemType) continue;
            const auto* name = home_names::Shared().Find(home_names::Item, reward.front().first);
            Good good{id, reward.front().first, std::max(1, reward.front().second),
                      r.Read<std::int32_t>(config, "PriceChangePercent", "System.Int32"),
                      Int(r, Row(r, "TDCommonItem", reward.front().first), "get_type"),
                      r.Read<bool>(config, "IsLock", "System.Boolean"),
                      name ? *name : Text(r, r.Read<Object*>(config, "ItemName", "System.String")), {}};
            for (const auto& [item, count] : Entries(r, id, "get_material"))
                good.materials.push_back({item, count, GoodsItemName(r, item), GoodsHave(r, bag, item)});
            // Some recipes use selectable material groups (get_material is empty for these).
            // Pick the option with the largest craftable count; Refresh re-evaluates as the bag changes.
            try {
                auto* product = Row(r, "TDProducts", id);
                auto* select = product ? Call(r, product, "get_materialSelect", "System.Collections.Generic.List<System.Int32>") : nullptr;
                for (int groupId : select ? r.Ints(select, 99) : std::vector<std::int32_t>{}) {
                    std::vector<std::pair<int, int>> options;
                        // 木炭: always keep both woods in optionItems so the switch button remains
                    // usable after charcoalWood has been saved as 300000/300001; the saved
                    // value is applied to 'wanted' below.
                    if (groupId == 18) options = {{300000, 1}, {300001, 1}};
                    else if (groupId == 20) { for (int item = 700; item <= 708; ++item) options.emplace_back(item, 1); }
                    else if (groupId >= 8 && groupId <= 14) {                               // 基础元素微粒
                        for (int item = 700; item <= 706; ++item) if (item != 700 + (groupId - 8)) options.emplace_back(item, 3);
                        options.emplace_back(707, 1); options.emplace_back(708, 1);
                    } else if (groupId == 15) {                                             // 光元素微粒
                        for (int item = 700; item <= 706; ++item) options.emplace_back(item, 10);
                        options.emplace_back(708, 3);
                    } else if (groupId == 16) {                                             // 暗元素微粒
                        for (int item = 700; item <= 706; ++item) options.emplace_back(item, 10);
                        options.emplace_back(707, 3);
                    }
                    if (options.empty()) continue;
                    for (const auto& option : options) if (std::find(good.optionItems.begin(), good.optionItems.end(), option.first) == good.optionItems.end()) good.optionItems.push_back(option.first);
                    int wanted = charcoalWood;
                    if (groupId != 18) wanted = 0;
                    for (const auto& choice : chosen) if (choice.first == id) { wanted = choice.second; break; }
                    if (wanted > 0) {
                        bool allowed = false;
                        for (const auto& option : options) if (option.first == wanted) allowed = true;
                        if (allowed) options = {{wanted, [&](){ for (const auto& option : options) if (option.first == wanted) return option.second; return 0; }()}};
                    }
                    std::pair<int, int> best = options.front();
                    long long bestUnits = -1;
                    for (const auto& option : options) {
                        const long long units = option.second > 0 ? GoodsHave(r, bag, option.first) / option.second : 0;
                        if (units > bestUnits) { bestUnits = units; best = option; }
                    }
                    good.materials.push_back({best.first, best.second, GoodsItemName(r, best.first), GoodsHave(r, bag, best.first)});
                    const int optionRow = MaterialOptionRow(r, groupId, best.first, materialRows);
                    good.picks.push_back(optionRow > 0 ? optionRow : best.first);
                }
            } catch (const std::exception&) { /* optional groups unavailable: fall back to fixed materials only */ }
            good.building = building.id;
            result.push_back(std::move(good));
        }
    }
    return result;
}
} // namespace cabbird::plugins::workshop

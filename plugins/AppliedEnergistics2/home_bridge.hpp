#pragma once

// Game-domain bridge for Applied Energistics 2:
// - Scans owned home production buildings, unlocked recipes, bag/wallet stock, and in-flight queues
//   into an ae2::Catalog snapshot.
// - Executes a confirmed ae2::CraftPlan bottom-up through ReqCook / ReqNormalProductStart / ReqProductFinish.
#include "planner.hpp"
#include "cabbird/plugin_support/home_names.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/localization.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cabbird::plugins::ae2 {
using native::Object;
using native::Runtime;
using Clock = std::chrono::steady_clock;

struct Layout {
    std::int32_t millGroup{};
    std::int32_t cookGroup{};
    std::int32_t cookShopGroup{};
    std::int32_t workbenchGroup{};
    std::int32_t studioGroup{};
    std::int32_t goodsTab{};
    std::int32_t goodsItemType{};
    std::int32_t furnaceGroup{};
    std::int32_t tanneryGroup{};
    std::int32_t textileGroup{};
    std::int32_t smeltGroup{};
    std::int32_t elementFurnaceGroup{};
    std::int32_t resonanceGroup{};
    std::int32_t alchemyGroup{};
    std::int32_t particleItemMin{};
    std::int32_t particleItemMax{};
};

struct BuildingInfo {
    Object* data{};
    std::uint32_t guid{};
    std::int32_t id{};
    std::int32_t group{};
    std::string tag;
};

struct BuildingStatus {
    std::uint32_t guid{};
    std::int32_t buildId{};
    std::string tag;
    int queued{};
    int maxQueue{};
    int left{};
    int done{};
    bool canReward{};
};

struct StepProgress {
    int recipeKey{};
    int quality{};
    std::string name;
    std::string buildingTag;
    std::int64_t totalCrafts{};
    std::int64_t orderedCrafts{};
    std::int64_t remainingCrafts{};
    bool refused{};
};

enum class ExecOutcome {
    Idle,
    Sent,
    WaitConfirm,
    WaitingQueue,
    WaitingUpstream,
    Collected,
    Done,
    Stalled,
    NoBuilding
};

struct ExecTickResult {
    ExecOutcome outcome{ExecOutcome::Idle};
    int collected{};
    std::string confirmedName;
    int confirmedUnits{};
    std::string refusedName;
    std::string sentName;
    int sentUnits{};
};

namespace game {

constexpr auto kWorld = "Lens.Gameplay.Modules.Azur.AzurWorld";
constexpr auto kHomeStore = "Lens.Gameplay.UI.Home.HomeStore";
constexpr auto kProductModule = "Lens.Gameplay.UI.Home.HomeStoreModule_Product";
constexpr auto kTablePrefix = "Azur.Gameplay.Table.";

inline Object* Call(Runtime& r, Object* object, const char* method, const char* result,
                    std::initializer_list<std::string_view> parameters = {},
                    std::initializer_list<void*> args = {}) {
    native::Require(object != nullptr, std::string(method) + " receiver is unavailable");
    return r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(object), method, result, parameters), object, args);
}

inline int Int(Runtime& r, Object* object, const char* getter) {
    return object ? r.Value<std::int32_t>(Call(r, object, getter, "System.Int32")) : 0;
}

inline std::string Text(Runtime& r, Object* value) {
    return value ? r.View().ReadString(value).value_or(std::string{}) : std::string{};
}

inline Object* Row(Runtime& r, const std::string& table, std::int32_t id) {
    if (id <= 0) return nullptr;
    bool errors{};
    auto* row = r.Invoke(
        r.Method(kTablePrefix + table + "Table", "GetData", kTablePrefix + table,
                 {"System.Int32", "System.Boolean"}, true),
        nullptr, {&id, &errors});
    return row && r.Read<std::int32_t>(row, "rowOffset", "System.Int32") > 0 ? row : nullptr;
}

inline std::vector<std::vector<std::int32_t>> Pairs(Runtime& r, Object* row, const char* getter) {
    std::vector<std::vector<std::int32_t>> result;
    for (auto* inner : r.Items(Call(r, row, getter,
             "System.Collections.Generic.List<System.Collections.Generic.List<System.Int32>>"), 256)) {
        result.push_back(r.Ints(inner, 16));
    }
    return result;
}

inline std::vector<int> SplitInts(const std::string& text, char sep) {
    std::vector<int> result;
    std::size_t start{};
    while (start <= text.size()) {
        const auto end = std::min(text.find(sep, start), text.size());
        if (end > start) {
            try { result.push_back(std::stoi(text.substr(start, end - start))); } catch (...) {}
        }
        start = end + 1;
    }
    return result;
}

inline std::vector<std::pair<int, int>> ParseTriples(const std::string& text) {
    std::vector<std::pair<int, int>> result;
    std::size_t start{};
    while (start < text.size()) {
        const auto end = std::min(text.find('|', start), text.size());
        const auto fields = SplitInts(text.substr(start, end - start), '#');
        if (fields.size() >= 3 && fields[1] > 0 && fields[2] > 0) {
            result.emplace_back(fields[1], fields[2]);
        }
        start = end + 1;
    }
    return result;
}

inline std::vector<std::pair<int, int>> ProductEntries(Runtime& r, int productId, const char* getter) {
    auto* row = Row(r, "TDProducts", productId);
    if (!row) return {};
    return ParseTriples(Text(r, Call(r, row, getter, "System.String")));
}

inline Object* Store(Runtime& r) {
    auto* store = r.Invoke(r.Method(kHomeStore, "GetStore", kHomeStore, {}, true));
    native::Require(store != nullptr, "Home store is not active");
    return store;
}

inline Object* Products(Runtime& r, Object* store) {
    auto* module = Call(r, store, "get_ProductModule", kProductModule);
    native::Require(module != nullptr, "Home production module is not active");
    return module;
}

inline Object* Bag(Runtime& r) {
    auto* bag = r.Invoke(r.Method(kWorld, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager", {}, true));
    native::Require(bag != nullptr, "Inventory is not active");
    return bag;
}

inline std::int64_t StockOf(Runtime& r, const Layout& layout, Object* bag, int itemId) {
    if (itemId <= 0) return 0;
    if (itemId >= layout.particleItemMin && itemId <= layout.particleItemMax) {
        auto* player = r.Invoke(r.Method(kWorld, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager", {}, true));
        auto* mine = player ? Call(r, player, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData") : nullptr;
        if (!mine) return 0;
        auto cid = static_cast<std::int32_t>(itemId);
        return std::max<std::int64_t>(
            0, r.Value<std::int64_t>(Call(r, mine, "GetCurrencyNum", "System.Int64", {"System.Int32"}, {&cid})));
    }
    auto id = static_cast<std::int32_t>(itemId);
    return std::max<std::int64_t>(
        0, r.Value<std::int32_t>(Call(r, bag, "getItemNumByItemId", "System.Int32", {"System.Int32"}, {&id})));
}

inline std::string ParticleName(const sdk::Localizer& text, int id) {
    switch (id) {
        case 700: return text.Text("particle.700", "Earth Particle");
        case 701: return text.Text("particle.701", "Water Particle");
        case 702: return text.Text("particle.702", "Fire Particle");
        case 703: return text.Text("particle.703", "Wind Particle");
        case 704: return text.Text("particle.704", "Ice Particle");
        case 705: return text.Text("particle.705", "Thunder Particle");
        case 706: return text.Text("particle.706", "Wood Particle");
        case 707: return text.Text("particle.707", "Light Particle");
        case 708: return text.Text("particle.708", "Dark Particle");
        default: return {};
    }
}

inline std::string ItemName(Runtime& r, const Layout& layout, const sdk::Localizer& text, int id) {
    if (id >= layout.particleItemMin && id <= layout.particleItemMax) {
        const auto p = ParticleName(text, id);
        if (!p.empty()) return p;
    }
    if (const auto* name = home_names::Shared().Find(home_names::Item, id)) return *name;
    auto* row = Row(r, "TDCommonItem", id);
    auto* name = row ? Call(r, row, "get_name", "Lens.Gameplay.Modules.BigWorld.Config.LangString") : nullptr;
    const auto str = name ? Text(r, Call(r, name, "get_value", "System.String")) : std::string{};
    return str.empty() ? std::to_string(id) : str;
}

inline int ItemType(Runtime& r, int id) {
    return Int(r, Row(r, "TDCommonItem", id), "get_type");
}

inline int ItemRarity(Runtime& r, int id) {
    try {
        return Int(r, Row(r, "TDCommonItem", id), "get_rarity");
    } catch (...) {
        return 0;
    }
}

inline std::vector<Object*> QueueItems(Runtime& r, Object* build) {
    return r.Items(r.Read<Object*>(build, "products",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeBuildProductData>"), 256);
}

inline int MaxQueue(Runtime& r, Object* module, std::int32_t buildingId) {
    return r.Value<std::int32_t>(Call(r, module, "GetMaxproduceQueueNum", "System.Int32", {"System.Int32"}, {&buildingId}));
}

inline Object* UIntArray(Runtime& r, const std::vector<int>& values) {
    auto* array = r.Array(r.Class("System.UInt32"), values.size());
    for (std::size_t i{}; i < values.size(); ++i) {
        r.ArraySet(array, i, r.Box(static_cast<std::uint32_t>(values[i])));
    }
    return array;
}

inline std::vector<Object*> PageList(Runtime& r, Object* module, std::int32_t buildingId, std::int32_t tab) {
    return r.Items(Call(r, module, "GetProductDataListForPageProduct",
        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductConfigData>",
        {"System.Int32", "System.Int32"}, {&buildingId, &tab}), 1024);
}

inline std::string BuildingTag(const Layout& layout, std::int32_t group) {
    if (group == layout.millGroup) return "mill";
    if (group == layout.cookGroup || group == layout.cookShopGroup) return "cook";
    if (group == layout.workbenchGroup) return "workbench";
    if (group == layout.studioGroup) return "studio";
    if (group == layout.furnaceGroup) return "furnace";
    if (group == layout.tanneryGroup) return "tannery";
    if (group == layout.textileGroup) return "textile";
    if (group == layout.smeltGroup) return "smelt";
    if (group == layout.elementFurnaceGroup) return "element_furnace";
    if (group == layout.resonanceGroup) return "resonance";
    if (group == layout.alchemyGroup) return "alchemy";
    return {};
}

inline int FacilityTier(const Layout& layout, std::int32_t group) noexcept {
    if (group == layout.studioGroup || group == layout.cookShopGroup || group == layout.smeltGroup) return 1;
    return 0;
}

inline std::vector<BuildingInfo> AllProductionBuildings(Runtime& r, const Layout& layout) {
    std::vector<BuildingInfo> result;
    auto* builds = Call(r, Store(r), "GetBuildDatas",
        "System.Collections.Generic.Dictionary<System.UInt32,Lens.Gameplay.UI.Home.HomeBuildData>");
    for (auto* build : r.Items(builds, 4096)) {
        if (!build) continue;
        const auto id = static_cast<std::int32_t>(r.Read<std::uint32_t>(build, "buildId", "System.UInt32"));
        const auto group = Int(r, Row(r, "TDHomeBuildingProduction", id), "get_groupId");
        const auto tag = BuildingTag(layout, group);
        if (tag.empty()) continue;
        result.push_back({build, r.Read<std::uint32_t>(build, "guid", "System.UInt32"), id, group, tag});
    }
    std::sort(result.begin(), result.end(), [](const BuildingInfo& a, const BuildingInfo& b) { return a.guid < b.guid; });
    return result;
}

} // namespace game

class HomeBridge final {
public:
    void ResetCache() {
        materialGroupCache_.clear();
        materialGroupLoaded_ = false;
    }

    // Lightweight building queue status refresh (used during active execution to avoid full recipe rescans).
    std::vector<BuildingStatus> ScanBuildings(Runtime& r, const Layout& layout) const {
        std::vector<BuildingStatus> statuses;
        auto* store = game::Store(r);
        auto* module = game::Products(r, store);
        for (const auto& b : game::AllProductionBuildings(r, layout)) {
            BuildingStatus st;
            st.guid = b.guid;
            st.buildId = b.id;
            st.tag = b.tag;
            st.maxQueue = game::MaxQueue(r, module, b.id);
            st.canReward = r.Value<bool>(game::Call(r, b.data, "CanReward", "System.Boolean"));
            for (auto* entry : game::QueueItems(r, b.data)) {
                if (!entry) continue;
                ++st.queued;
                st.left += static_cast<int>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
                st.done += static_cast<int>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
            }
            statuses.push_back(std::move(st));
        }
        return statuses;
    }

    // Scan all owned home production buildings, recipes, bag/wallet stock, and in-flight queues.
    Catalog ScanCatalog(Runtime& r, const Layout& layout, const sdk::Localizer& text, std::vector<BuildingStatus>& statuses) {
        Catalog cat;
        statuses.clear();

        auto* store = game::Store(r);
        auto* module = game::Products(r, store);
        auto* bag = game::Bag(r);
        const auto buildings = game::AllProductionBuildings(r, layout);

        EnsureMaterialGroups(r);

        auto registerItem = [&](int id, int quality) {
            if (id <= 0) return;
            auto& info = cat.items[id];
            if (info.id == 0) {
                info.id = id;
                info.name = game::ItemName(r, layout, text, id);
                info.type = game::ItemType(r, id);
                info.rarity = game::ItemRarity(r, id);
            }
            if (quality > 0 && info.quality == 0) info.quality = quality;
            if (!cat.stock.contains(id)) {
                cat.stock[id] = game::StockOf(r, layout, bag, id);
            }
        };

        // 1. Collect building statuses and in-flight outputs.
        for (const auto& b : buildings) {
            BuildingStatus st;
            st.guid = b.guid;
            st.buildId = b.id;
            st.tag = b.tag;
            st.maxQueue = game::MaxQueue(r, module, b.id);
            st.canReward = r.Value<bool>(game::Call(r, b.data, "CanReward", "System.Boolean"));

            for (auto* entry : game::QueueItems(r, b.data)) {
                if (!entry) continue;
                ++st.queued;
                const auto total = static_cast<int>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
                const auto done = static_cast<int>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
                st.left += total;
                st.done += done;

                const std::int64_t pendingUnits = static_cast<std::int64_t>(total) + static_cast<std::int64_t>(done);
                if (pendingUnits > 0) {
                    try {
                        const auto prodId = static_cast<int>(r.Read<std::uint32_t>(entry, "productId", "System.UInt32"));
                        const auto rewards = game::ProductEntries(r, prodId, "get_rewardId");
                        if (!rewards.empty()) {
                            const int outItem = rewards.front().first;
                            const std::int64_t outCount = rewards.front().second;
                            cat.inFlight[outItem] = detail::SatAdd(cat.inFlight[outItem], detail::SatMul(pendingUnits, outCount));
                        }
                    } catch (...) {}
                }
            }
            statuses.push_back(std::move(st));
        }

        // Helper to deduplicate and merge buildingIds for identical recipe keys.
        int gameOrder = 0;
        std::map<int, std::size_t> recipeIndexByKey;
        auto addRecipe = [&](RecipeDef def) {
            if (def.buildingTags.empty() && !def.buildingTag.empty()) {
                def.buildingTags.push_back(def.buildingTag);
            }
            if (auto it = recipeIndexByKey.find(def.key); it != recipeIndexByKey.end()) {
                auto& existing = cat.recipes[it->second];
                for (int bid : def.buildingIds) {
                    if (std::find(existing.buildingIds.begin(), existing.buildingIds.end(), bid) == existing.buildingIds.end()) {
                        existing.buildingIds.push_back(bid);
                    }
                }
                for (const auto& tag : def.buildingTags) {
                    if (std::find(existing.buildingTags.begin(), existing.buildingTags.end(), tag) == existing.buildingTags.end()) {
                        existing.buildingTags.push_back(tag);
                    }
                }
                existing.locked = existing.locked && def.locked;
                return;
            }
            def.gameOrder = ++gameOrder;
            if (const auto infoIt = cat.items.find(def.outputItem); infoIt != cat.items.end()) {
                def.rarity = infoIt->second.rarity;
            }
            recipeIndexByKey[def.key] = cat.recipes.size();
            cat.recipes.push_back(std::move(def));
        };

        // Key ranges to avoid collisions across Mill / Cook / Normal recipes.
        constexpr int kMillKeyBase = 100000000;
        constexpr int kCookKeyBase = 200000000;

        // 2. Scan Stone Mill multi-quality recipes.
        for (const auto& b : buildings) {
            if (b.group != layout.millGroup) continue;
            for (auto* config : game::PageList(r, module, b.id, -1)) {
                if (!config || !r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
                const int recipeId = r.Read<std::int32_t>(config, "Id", "System.Int32");
                const bool locked = r.Read<bool>(config, "IsLock", "System.Boolean");
                auto* row = game::Row(r, "TDProductsMultiQuality", recipeId);
                if (!row) continue;
                const auto need = game::Pairs(r, row, "get_calculateNeedMaterial");
                if (need.size() != 1 || need[0].size() < 2 || !game::Pairs(r, row, "get_uncalculateNeedMaterial").empty()) continue;
                const int perUnit = need[0][1];

                std::map<int, int> productByQuality;
                for (const auto& out : game::Pairs(r, row, "get_productId")) {
                    if (out.size() >= 2) productByQuality[out[0]] = out[1];
                }
                auto* group = game::Row(r, "TDFoodMaterialGroup", need[0][0]);
                auto* items = group ? game::Call(r, group, "get_includeItems",
                    "System.Collections.Generic.Dictionary<System.Int32,System.Int32>") : nullptr;
                if (!items) continue;

                for (auto crop : r.Ints(r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(items), "get_Keys", "@ref"), items), 256)) {
                    const int quality = r.Value<std::int32_t>(game::Call(r, items, "get_Item", "System.Int32", {"System.Int32"}, {&crop}));
                    const auto prodIt = productByQuality.find(quality);
                    if (prodIt == productByQuality.end()) continue;
                    const auto rewards = game::ProductEntries(r, prodIt->second, "get_rewardId");
                    if (rewards.empty()) continue;
                    const int outItem = rewards.front().first;
                    const int outCount = rewards.front().second;

                    registerItem(crop, quality);
                    registerItem(outItem, quality);

                    RecipeDef def;
                    def.key = kMillKeyBase + recipeId * 10 + quality;
                    def.recipeId = recipeId;
                    def.productId = prodIt->second;
                    def.outputItem = outItem;
                    def.outputCount = outCount;
                    def.quality = quality;
                    def.kind = RecipeKind::Mill;
                    def.category = Category::Mill;
                    def.locked = locked;
                    def.name = cat.items[outItem].name;
                    def.buildingTag = b.tag;
                    def.buildingIds = {b.id};
                    def.ingredients.push_back({{{crop, perUnit, quality, 0}}});
                    addRecipe(std::move(def));
                }
            }
        }

        // 3. Scan Cooking multi-quality recipes.
        for (const auto& b : buildings) {
            if (b.group != layout.cookGroup && b.group != layout.cookShopGroup) continue;
            for (auto* config : game::PageList(r, module, b.id, -1)) {
                if (!config || !r.Read<bool>(config, "IsFood", "System.Boolean")) continue;
                const int recipeId = r.Read<std::int32_t>(config, "Id", "System.Int32");
                const bool locked = r.Read<bool>(config, "IsLock", "System.Boolean");
                const auto* sharedName = home_names::Shared().Find(home_names::Recipe, recipeId);
                const std::string baseName = sharedName ? *sharedName : game::Text(r, r.Read<Object*>(config, "ItemName", "System.String"));
                auto* row = game::Row(r, "TDProductsMultiQuality", recipeId);
                if (!row) continue;

                // Map item -> quality for all calculateNeedMaterial groups of this recipe.
                std::map<int, int> itemQuality;
                for (const auto& need : game::Pairs(r, row, "get_calculateNeedMaterial")) {
                    if (need.empty()) continue;
                    auto* table = game::Row(r, "TDFoodMaterialGroup", need[0]);
                    auto* items = table ? game::Call(r, table, "get_includeItems",
                        "System.Collections.Generic.Dictionary<System.Int32,System.Int32>") : nullptr;
                    if (!items) continue;
                    for (auto* key : r.Keys(items, 256)) {
                        auto item = r.Value<std::int32_t>(key);
                        const int q = r.Value<std::int32_t>(game::Call(r, items, "get_Item", "System.Int32", {"System.Int32"}, {&item}));
                        itemQuality[item] = q;
                    }
                }

                for (const auto& output : game::Pairs(r, row, "get_productId")) {
                    if (output.size() < 2) continue;
                    const int quality = output[0];
                    const int productId = output[1];
                    const auto rewards = game::ProductEntries(r, productId, "get_rewardId");
                    if (rewards.empty()) continue;
                    const int outItem = rewards.front().first;
                    const int outCount = rewards.front().second;
                    registerItem(outItem, quality);

                    std::int32_t rid = recipeId;
                    std::int32_t grade = quality;
                    auto* mats = game::Call(r, module, "GetDefaultGradeMaterials",
                        "System.Collections.Generic.List<Lens.Gameplay.UI.Home.ProductMaterialData>",
                        {"System.Int32", "System.Int32"}, {&rid, &grade});

                    RecipeDef def;
                    def.key = kCookKeyBase + recipeId * 10 + quality;
                    def.recipeId = recipeId;
                    def.productId = productId;
                    def.outputItem = outItem;
                    def.outputCount = outCount;
                    def.quality = quality;
                    def.kind = RecipeKind::Cook;
                    def.category = Category::Cook;
                    def.locked = locked;
                    def.name = baseName.empty() ? cat.items[outItem].name : baseName;
                    def.buildingTag = b.tag;
                    def.buildingIds = {b.id};

                    for (auto* entry : r.Items(mats, 64)) {
                        if (!entry) continue;
                        const int item = r.Read<std::int32_t>(entry, "ItemId", "System.Int32");
                        const int per = r.Read<std::int32_t>(entry, "ItemNum", "System.Int32");
                        if (item <= 0 || per <= 0) continue;
                        const int q = itemQuality.contains(item) ? itemQuality[item] : 0;
                        registerItem(item, q);
                        def.ingredients.push_back({{{item, per, q, 0}}});
                    }
                    if (!def.ingredients.empty()) addRecipe(std::move(def));
                }
            }
        }

        // 4. Scan Workbench, Studio (goods only), Furnace, Tannery, Textile, Smelt, Element Furnace, Resonance, Alchemy.
        for (const auto& b : buildings) {
            if (b.group == layout.millGroup || b.group == layout.cookGroup || b.group == layout.cookShopGroup) continue;
            const bool isGoodsFacility = (b.group == layout.workbenchGroup || b.group == layout.studioGroup);
            auto configs = game::PageList(r, module, b.id, isGoodsFacility ? layout.goodsTab : -1);
            if (!isGoodsFacility && configs.empty()) {
                configs = game::PageList(r, module, b.id, 0);
            }
            for (auto* config : configs) {
                if (!config) continue;
                const int id = r.Read<std::int32_t>(config, "Id", "System.Int32");
                const bool locked = r.Read<bool>(config, "IsLock", "System.Boolean");
                const auto rewards = game::ProductEntries(r, id, "get_rewardId");
                if (rewards.empty()) continue;
                const int outItem = rewards.front().first;
                const int outCount = rewards.front().second;
                registerItem(outItem, 0);
                if (isGoodsFacility && cat.items[outItem].type != layout.goodsItemType) continue;

                RecipeDef def;
                def.key = id;
                def.recipeId = id;
                def.productId = id;
                def.outputItem = outItem;
                def.outputCount = outCount;
                def.quality = 0;
                def.kind = RecipeKind::Normal;
                def.category = isGoodsFacility ? Category::Goods : Category::Material;
                def.locked = locked;
                if (outItem >= layout.particleItemMin && outItem <= layout.particleItemMax) {
                    def.name = cat.items[outItem].name;
                } else {
                    const auto* sharedName = home_names::Shared().Find(home_names::Item, outItem);
                    def.name = sharedName ? *sharedName : game::Text(r, r.Read<Object*>(config, "ItemName", "System.String"));
                    if (def.name.empty()) def.name = cat.items[outItem].name;
                }
                def.buildingTag = b.tag;
                def.buildingIds = {b.id};

                for (const auto& [item, count] : game::ProductEntries(r, id, "get_material")) {
                    registerItem(item, 0);
                    def.ingredients.push_back({{{item, count, 0, 0}}});
                }

                // Selectable material groups (read from TDProductsMaterialGroup).
                try {
                    auto* prodRow = game::Row(r, "TDProducts", id);
                    auto* select = prodRow ? game::Call(r, prodRow, "get_materialSelect",
                        "System.Collections.Generic.List<System.Int32>") : nullptr;
                    for (int groupId : select ? r.Ints(select, 64) : std::vector<std::int32_t>{}) {
                        const auto it = materialGroupCache_.find(groupId);
                        if (it == materialGroupCache_.end() || it->second.empty()) continue;
                        IngredientSlot slot;
                        for (const auto& opt : it->second) {
                            registerItem(opt.itemId, 0);
                            slot.candidates.push_back(opt);
                        }
                        if (!slot.candidates.empty()) def.ingredients.push_back(std::move(slot));
                    }
                } catch (...) {}

                if (!def.ingredients.empty()) addRecipe(std::move(def));
            }
        }

        return cat;
    }

private:
    void EnsureMaterialGroups(Runtime& r) {
        if (materialGroupLoaded_) return;
        materialGroupLoaded_ = true;
        for (int rowId = 1; rowId <= 3000; ++rowId) {
            try {
                auto* row = game::Row(r, "TDProductsMaterialGroup", rowId);
                if (!row) continue;
                const int groupId = game::Int(r, row, "get_materialGroupId");
                if (groupId <= 0) continue;
                const auto text = game::Text(r, game::Call(r, row, "get_material", "System.String"));
                const auto entries = game::ParseTriples(text);
                if (entries.size() != 1) continue;
                materialGroupCache_[groupId].push_back({entries.front().first, entries.front().second, 0, rowId});
            } catch (...) {}
        }
    }

    bool materialGroupLoaded_{};
    std::map<int, std::vector<IngredientCandidate>> materialGroupCache_;
};

class OrderExecutor final {
public:
    void Reset() {
        active_ = false;
        steps_.clear();
        progress_.clear();
        pending_.reset();
        collecting_.clear();
    }

    bool Begin(const CraftPlan& plan) {
        Reset();
        if (!plan.valid || plan.steps.empty()) return false;
        steps_ = plan.steps;
        progress_.reserve(steps_.size());
        for (const auto& s : steps_) {
            progress_.push_back({s.recipeKey, s.quality, s.name, s.buildingTag, s.craftsNeeded, 0, s.craftsNeeded, false});
        }
        active_ = true;
        return true;
    }

    [[nodiscard]] bool Active() const noexcept { return active_; }
    [[nodiscard]] const std::vector<StepProgress>& Progress() const noexcept { return progress_; }

    ExecTickResult Tick(Runtime& r, const Layout& layout, bool autoCollect, double confirmWait, bool preferHighTier) {
        ExecTickResult res;
        if (!active_) return res;

        auto* store = game::Store(r);
        auto* module = game::Products(r, store);
        auto* bag = game::Bag(r);
        auto buildings = game::AllProductionBuildings(r, layout);
        if (buildings.empty()) {
            res.outcome = ExecOutcome::NoBuilding;
            active_ = false;
            return res;
        }
        std::map<std::int32_t, int> maxQueues;
        for (const auto& b : buildings) {
            if (!maxQueues.contains(b.id)) maxQueues[b.id] = game::MaxQueue(r, module, b.id);
        }
        std::sort(buildings.begin(), buildings.end(), [&](const BuildingInfo& a, const BuildingInfo& b) {
            const int ta = game::FacilityTier(layout, a.group);
            const int tb = game::FacilityTier(layout, b.group);
            if (ta != tb) return preferHighTier ? ta > tb : ta < tb;
            const int qa = maxQueues[a.id];
            const int qb = maxQueues[b.id];
            if (qa != qb) return preferHighTier ? qa > qb : qa < qb;
            if (a.id != b.id) return preferHighTier ? a.id > b.id : a.id < b.id;
            return a.guid < b.guid;
        });

        // 1. Auto-collect finished queues on relevant buildings.
        if (autoCollect) {
            res.collected = CollectReady(r, module, buildings, confirmWait);
        }

        // 2. Confirm pending order if one is in flight.
        if (pending_) {
            int curQueued = -1;
            for (const auto& b : buildings) {
                if (b.guid == pending_->buildingGuid) {
                    curQueued = static_cast<int>(game::QueueItems(r, b.data).size());
                    break;
                }
            }
            const auto curStock = game::StockOf(r, layout, bag, pending_->watchItem);
            if (curStock < pending_->stockBefore || curQueued > pending_->queuedBefore) {
                auto& p = progress_[pending_->stepIndex];
                p.orderedCrafts += pending_->units;
                p.remainingCrafts = std::max<std::int64_t>(0, p.remainingCrafts - pending_->units);
                res.confirmedName = p.name;
                res.confirmedUnits = pending_->units;
                pending_.reset();
                res.outcome = ExecOutcome::WaitConfirm;
                return res;
            }
            if (std::chrono::duration<double>(Clock::now() - pending_->sent).count() < confirmWait) {
                res.outcome = ExecOutcome::WaitConfirm;
                return res;
            }
            auto& p = progress_[pending_->stepIndex];
            p.refused = true;
            res.refusedName = p.name;
            pending_.reset();
            res.outcome = ExecOutcome::WaitConfirm;
            return res;
        }

        // 3. Check if all steps have been ordered.
        bool anyRemaining = false;
        for (const auto& p : progress_) {
            if (p.remainingCrafts > 0 && !p.refused) { anyRemaining = true; break; }
        }

        bool anyRelevantInProgress = false;
        std::set<int> planBuildingIds;
        for (const auto& s : steps_) {
            for (int bid : s.buildingIds) planBuildingIds.insert(bid);
        }
        for (const auto& b : buildings) {
            if (!planBuildingIds.contains(b.id)) continue;
            for (auto* entry : game::QueueItems(r, b.data)) {
                if (!entry) continue;
                const auto total = r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32");
                const auto done = r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32");
                if (total > 0 || (autoCollect && done > 0)) {
                    anyRelevantInProgress = true;
                    break;
                }
            }
            if (anyRelevantInProgress) break;
        }

        if (!anyRemaining) {
            if (!anyRelevantInProgress) {
                active_ = false;
                res.outcome = ExecOutcome::Done;
            } else {
                res.outcome = res.collected > 0 ? ExecOutcome::Collected : ExecOutcome::WaitingQueue;
            }
            return res;
        }

        // 4. Try to dispatch the earliest bottom-up step whose materials & building slot are ready.
        bool blockedByFullQueue = false;
        for (std::size_t idx = 0; idx < steps_.size(); ++idx) {
            const auto& step = steps_[idx];
            const auto& prog = progress_[idx];
            if (prog.remainingCrafts <= 0 || prog.refused || step.orderItems.empty()) continue;

            std::int64_t canAfford = prog.remainingCrafts;
            for (const auto& [itemId, per] : step.orderItems) {
                if (per <= 0) continue;
                canAfford = std::min(canAfford, game::StockOf(r, layout, bag, itemId) / per);
            }
            if (canAfford <= 0) continue;

            std::int32_t prodId = step.productId;
            int limit = r.Value<std::int32_t>(game::Call(r, module, "GetMaxCanProductNum", "System.Int32", {"System.Int32"}, {&prodId}));
            if (limit <= 0) limit = game::Int(r, game::Row(r, "TDProducts", prodId), "get_numberLimit");
            if (limit > 0) canAfford = std::min<std::int64_t>(canAfford, limit);
            const int units = static_cast<int>(std::min<std::int64_t>(canAfford, INT32_MAX));
            if (units <= 0) continue;

            bool matchedAnyBuilding = false;
            for (const auto& b : buildings) {
                if (std::find(step.buildingIds.begin(), step.buildingIds.end(), b.id) == step.buildingIds.end()) continue;
                matchedAnyBuilding = true;
                const int queued = static_cast<int>(game::QueueItems(r, b.data).size());
                if (queued >= maxQueues[b.id]) continue;

                const int watchItem = step.orderItems.front().first;
                const auto beforeStock = game::StockOf(r, layout, bag, watchItem);
                SendOrder(r, module, b.guid, step, units);
                pending_ = Pending{idx, units, watchItem, beforeStock, b.guid, queued, Clock::now()};
                res.outcome = ExecOutcome::Sent;
                res.sentName = step.name;
                res.sentUnits = units;
                return res;
            }
            if (matchedAnyBuilding) blockedByFullQueue = true;
        }

        if (anyRelevantInProgress || res.collected > 0) {
            if (res.collected > 0) res.outcome = ExecOutcome::Collected;
            else res.outcome = blockedByFullQueue ? ExecOutcome::WaitingQueue : ExecOutcome::WaitingUpstream;
            return res;
        }

        active_ = false;
        res.outcome = ExecOutcome::Stalled;
        return res;
    }

private:
    struct Pending {
        std::size_t stepIndex{};
        int units{};
        int watchItem{};
        std::int64_t stockBefore{};
        std::uint32_t buildingGuid{};
        int queuedBefore{};
        Clock::time_point sent;
    };

    static void SendOrder(Runtime& r, Object* module, std::uint32_t buildingGuid, const CraftStep& step, int units) {
        auto guid = buildingGuid;
        auto recipe = static_cast<std::uint32_t>(step.recipeId);
        auto count = static_cast<std::uint32_t>(units);
        if (step.kind == RecipeKind::Mill || step.kind == RecipeKind::Cook) {
            std::vector<int> items, per;
            items.reserve(step.orderItems.size());
            per.reserve(step.orderItems.size());
            for (const auto& [itemId, qty] : step.orderItems) {
                items.push_back(itemId);
                per.push_back(qty);
            }
            r.Invoke(r.Method(game::kProductModule, "ReqCook", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, game::UIntArray(r, items), game::UIntArray(r, per), nullptr});
        } else {
            r.Invoke(r.Method(game::kProductModule, "ReqNormalProductStart", "System.Void",
                {"System.UInt32", "System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action<System.Int32>"}),
                module, {&guid, &recipe, &count, game::UIntArray(r, step.orderPicks), nullptr});
        }
    }

    int CollectReady(Runtime& r, Object* module, const std::vector<BuildingInfo>& buildings, double confirmWait) {
        int collected{};
        for (const auto& b : buildings) {
            int left{}, done{};
            for (auto* entry : game::QueueItems(r, b.data)) {
                if (!entry) continue;
                left += static_cast<int>(r.Read<std::uint32_t>(entry, "totalCount", "System.UInt32"));
                done += static_cast<int>(r.Read<std::uint32_t>(entry, "finishCount", "System.UInt32"));
            }
            if (left != 0 || done <= 0 || !r.Value<bool>(game::Call(r, b.data, "CanReward", "System.Boolean"))) continue;
            if (const auto it = collecting_.find(b.guid);
                it != collecting_.end() && std::chrono::duration<double>(Clock::now() - it->second).count() < confirmWait) {
                continue;
            }
            collecting_[b.guid] = Clock::now();
            auto guid = b.guid;
            r.Invoke(r.Method(game::kProductModule, "ReqProductFinish", "System.Void",
                {"System.UInt32", "System.Action<System.Int32,Protocal.Cs.SCProductFinish>"}),
                module, {&guid, nullptr});
            ++collected;
        }
        return collected;
    }

    bool active_{};
    std::vector<CraftStep> steps_;
    std::vector<StepProgress> progress_;
    std::optional<Pending> pending_;
    std::map<std::uint32_t, Clock::time_point> collecting_;
};

} // namespace cabbird::plugins::ae2

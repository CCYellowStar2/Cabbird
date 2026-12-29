#pragma once

// Pure selection rules for accessories and soul essences. No SDK or game access lives here, so
// the same functions judge the panel's list and recheck each live item right before a request.
#include <nlohmann/json.hpp>

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace equiphelper {

enum class Kind : int { Accessory = 0, Soul = 1 };

// One owned item as the game describes it. Accessory rarity, slot and set come from the
// accessory table by config id; soul essence rarity and the decompose reward come from the
// soul essence table, because the cached soul item never fills its own rarity.
struct Item {
    std::int32_t guid{};
    int config{};
    int rarity{};       // accessory 0..4 (4 gold), soul essence 2..4 (4 SSR)
    int slot{};         // accessory type 1..5
    int set{};          // accessory set id, 0 without a set
    int quality{};      // accessory 1..5 (5 legend)
    int score{};        // accessory sync score
    int star{};         // accessory grade, soul essence star (1 is the starting star)
    int level{};        // accessory enhance level from 0, soul essence level from 1
    int exp{};          // soul essence experience; above 0 once it was fed, even before level 2
    bool equipped{};
    bool locked{};
    bool known{};       // the table row of the config id was found
    bool decomposable{true}; // soul essence: the table names a decompose reward
};

// Empty lists mean "any". Accessory rules use every field; soul essence rules use rarities
// and configs only.
struct Rule {
    std::vector<int> rarities, slots, sets, qualities, configs;
    int scoreMin{0};
    int scoreMax{999};
    bool operator==(const Rule&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Rule, rarities, slots, sets, qualities, configs, scoreMin, scoreMax)

// Accessory smelt protections the player may lift. Equipped, locked and unknown items are
// always protected; soul essences always keep the game's own decompose conditions.
struct Guards {
    int enhanced{1};
    int starred{1};
    int gold{1};
    int legend{1};
    bool operator==(const Guards&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Guards, enhanced, starred, gold, legend)

enum class Block : int {
    None = 0,
    Unknown,
    Equipped,
    Locked,
    KeepRule,
    Enhanced,
    Starred,
    Gold,
    Legend,
    NoReward,
};

inline bool Contains(const std::vector<int>& values, int value) {
    return values.empty() || std::find(values.begin(), values.end(), value) != values.end();
}

inline bool Matches(const Item& item, const Rule& rule, Kind kind) {
    if (!item.known || !Contains(rule.rarities, item.rarity) || !Contains(rule.configs, item.config)) return false;
    if (kind == Kind::Soul) return true;
    return Contains(rule.slots, item.slot) && Contains(rule.sets, item.set) && Contains(rule.qualities, item.quality) &&
        item.score >= rule.scoreMin && item.score <= rule.scoreMax;
}

// Why an item must not be smelted or decomposed; None means it may be. An item the lock rule
// matches is kept even when the smelt rule matches it too.
inline Block SmeltBlock(const Item& item, Kind kind, const Rule& keep, const Guards& guards) {
    if (!item.known) return Block::Unknown;
    if (item.equipped) return Block::Equipped;
    if (item.locked) return Block::Locked;
    if (Matches(item, keep, kind)) return Block::KeepRule;
    if (kind == Kind::Soul) {
        // The game's own decompose page lists only these: level 1, first star, below SSR. Fed
        // experience is protected too. Rank is not checked there either: a breakthrough needs the
        // soul at its level cap, so the level check covers it.
        if (item.level > 1 || item.exp > 0) return Block::Enhanced;
        if (item.star > 1) return Block::Starred;
        if (item.rarity >= 4) return Block::Gold;
        if (!item.decomposable) return Block::NoReward;
        return Block::None;
    }
    if (guards.enhanced && item.level > 0) return Block::Enhanced;
    if (guards.starred && item.star > 0) return Block::Starred;
    if (guards.gold && item.rarity >= 4) return Block::Gold;
    if (guards.legend && item.quality >= 5) return Block::Legend;
    return Block::None;
}

// ---------------------------------------------------------------- Enhance / piggy cost model
//
// The offline asset assets/equip-costs.json (generated offline from the game accessory and accessory_level tables)
// gives, per accessory config, the material consumed to raise each internal level and the
// decompose return at each internal level. The plugin never derives costs from the game at
// runtime; it only reads live balances to check affordability and to reconcile after a request.

constexpr int kEssenceFirst = 1600031;   // 白灵粹
constexpr int kEssenceLast = 1600035;    // 金灵粹
constexpr int kParticleFirst = 700;      // element particle currency ids 700..708
constexpr int kParticleLast = 708;
constexpr int kUniCurrency = 2;          // 尤尼
constexpr int kEssenceCount = kEssenceLast - kEssenceFirst + 1;    // 5
constexpr int kParticleCount = kParticleLast - kParticleFirst + 1; // 9
constexpr int kEnhancePlus3 = 3;         // "+3": the game shows the internal level as +N
constexpr int kEnhanceMax = 5;           // "+5": green accessory cap

inline bool IsEssence(int id) { return id >= kEssenceFirst && id <= kEssenceLast; }
inline bool IsParticle(int id) { return id >= kParticleFirst && id <= kParticleLast; }
inline int InternalTarget(int target) { return target; }   // targets are stored as +N, which is the internal level

// The delay multiplier for the nth consecutive transient auto-run failure: min(2^(n-1), 8), i.e.
// 1, 2, 4, 8, 8, ... so each retry waits longer but the wait caps at 8x and never latches off.
// n <= 1 (including 0 or a negative count) yields 1.
inline int RetryBackoffFactor(int consecutiveFails) {
    if (consecutiveFails <= 1) return 1;
    int factor = 1;
    for (int i = 1; i < consecutiveFails && factor < 8; ++i) factor *= 2;
    return factor;
}

// One cost line is {resType, id, count}: resType 3 is a bag item (essence or material),
// resType 10 is a currency (particle or uni).
using CostItem = std::array<int, 3>;
using CostRow = std::vector<CostItem>;
struct AccessoryCost {
    int rarity{};
    int particle{};                  // the single 700..708 id this accessory stores
    std::vector<CostRow> cost;       // cost[k]: raise internal level k -> k+1; len(cost) == max level
    std::vector<CostRow> ret;        // ret[k]: decompose return at internal level k; ret[0] is empty
};

// A quick-production recipe that makes one green accessory. productId is the products-table id,
// accessory the produced accessoryId, material the one-shot cost the order consumes (type 3 items).
struct CraftRecipe {
    int productId{};
    int accessory{};
    CostRow material;
};

// The three materials the green recipes consume; kept named because their reserves are settings.
constexpr int kMatCraftWhiteShard = 313001;   // shared by every recipe
constexpr int kMatCraftType0Fiber = 353000;   // only the 200006..200010 recipes
constexpr int kMatCraftType1Shard = 313013;   // only the 200011..200015 recipes

// Loads and holds the offline cost asset. No game or SDK access; safe to unit test.
class Costs final {
public:
    bool Load(const std::filesystem::path& file) {
        map_.clear(); source_.clear(); error_.clear(); loaded_ = false;
        craft_.clear(); craftError_.clear(); craftLoaded_ = false;
        std::ifstream input(file, std::ios::binary);
        if (!input) { error_ = "file could not be opened"; return false; }
        const auto document = nlohmann::json::parse(input, nullptr, false);
        if (document.is_discarded() || !document.is_object()) { error_ = "invalid json"; return false; }
        const auto source = document.find("source");
        if (source != document.end() && source->is_string()) source_ = source->get<std::string>();
        const auto accessory = document.find("accessory");
        if (accessory == document.end() || !accessory->is_object()) { error_ = "missing accessory table"; return false; }
        for (const auto& [key, entry] : accessory->items()) {
            int id{};
            if (const auto parsed = std::from_chars(key.data(), key.data() + key.size(), id);
                parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size()) { error_ = "bad accessory id"; return false; }
            if (!entry.is_object()) { error_ = "bad accessory entry"; return false; }
            AccessoryCost info;
            info.rarity = entry.value("r", 0);
            info.particle = entry.value("p", 0);
            if (!ReadRows(entry, "cost", info.cost) || !ReadRows(entry, "ret", info.ret)) { error_ = "bad cost rows"; return false; }
            map_.emplace(id, std::move(info));
        }
        loaded_ = true;
        // The craft section is optional: a missing or malformed one disables only the craft feature
        // (0.2.0 enhance/piggy stay available). A recipe whose produced accessory is absent from the
        // accessory map above is dropped, so a plan can always resolve its particle and enhance cost.
        LoadCraft(document);
        return true;
    }
    bool Loaded() const { return loaded_; }
    const std::string& Source() const { return source_; }
    const std::string& Error() const { return error_; }
    const AccessoryCost* Find(int config) const {
        const auto found = map_.find(config);
        return found == map_.end() ? nullptr : &found->second;
    }
    const std::unordered_map<int, AccessoryCost>& All() const { return map_; }
    bool CraftLoaded() const { return craftLoaded_; }
    const std::string& CraftError() const { return craftError_; }
    const std::map<int, CraftRecipe>& Craft() const { return craft_; }
    const CraftRecipe* FindCraft(int productId) const {
        const auto found = craft_.find(productId);
        return found == craft_.end() ? nullptr : &found->second;
    }

private:
    static bool ReadRow(const nlohmann::json& array, CostRow& out) {
        if (!array.is_array()) return false;
        for (const auto& item : array) {
            if (!item.is_array() || item.size() != 3 || !item[0].is_number_integer() ||
                !item[1].is_number_integer() || !item[2].is_number_integer()) return false;
            out.push_back({item[0].get<int>(), item[1].get<int>(), item[2].get<int>()});
        }
        return true;
    }
    static bool ReadRows(const nlohmann::json& entry, const char* field, std::vector<CostRow>& rows) {
        const auto found = entry.find(field);
        if (found == entry.end() || !found->is_array()) return false;
        for (const auto& row : *found) {
            CostRow parsed;
            if (!ReadRow(row, parsed)) return false;
            rows.push_back(std::move(parsed));
        }
        return true;
    }
    // Parses the optional "craft" section. Failures set craftError_ but never fail the whole load.
    // every field is type-checked before use and any exception is contained here, so a bad craft
    // section only disables make-green; the 0.2.0 enhance/piggy data (loaded above) stays usable.
    void LoadCraft(const nlohmann::json& document) try {
        const auto craft = document.find("craft");
        if (craft == document.end() || !craft->is_object()) { craftError_ = "missing craft table"; return; }
        for (const auto& [key, entry] : craft->items()) {
            int productId{};
            if (const auto parsed = std::from_chars(key.data(), key.data() + key.size(), productId);
                parsed.ec != std::errc{} || parsed.ptr != key.data() + key.size()) { craftError_ = "bad product id"; craft_.clear(); return; }
            if (!entry.is_object()) { craftError_ = "bad craft entry"; craft_.clear(); return; }
            CraftRecipe recipe;
            recipe.productId = productId;
            // "a" must be present and an integer; value() would otherwise throw on a wrong type.
            const auto accessory = entry.find("a");
            if (accessory == entry.end() || !accessory->is_number_integer()) { craftError_ = "bad craft accessory id"; craft_.clear(); return; }
            recipe.accessory = accessory->get<int>();
            const auto material = entry.find("m");
            if (material == entry.end() || !ReadRow(*material, recipe.material) || recipe.material.empty()) {
                craftError_ = "bad craft material"; craft_.clear(); return;
            }
            // every material line must be a positive bag item (resType 3) and no id may repeat, so
            // the Confirming-phase exact-deduction check (equip_native.hpp) stays meaningful.
            std::vector<int> seen;
            for (const auto& ci : recipe.material) {
                if (ci[0] != 3 || ci[2] <= 0) { craftError_ = "bad craft material"; craft_.clear(); return; }
                if (std::find(seen.begin(), seen.end(), ci[1]) != seen.end()) { craftError_ = "duplicate craft material"; craft_.clear(); return; }
                seen.push_back(ci[1]);
            }
            // The particle and enhance cost of the produced accessory must be resolvable.
            if (Find(recipe.accessory) == nullptr) { craftError_ = "craft accessory not in table"; craft_.clear(); return; }
            craft_.emplace(productId, std::move(recipe));
        }
        if (craft_.empty()) { craftError_ = "craft table empty"; return; }
        craftLoaded_ = true;
    } catch (...) {
        craftError_ = "craft table parse error"; craft_.clear(); craftLoaded_ = false;
    }
    std::unordered_map<int, AccessoryCost> map_;
    std::map<int, CraftRecipe> craft_;
    std::string source_, error_, craftError_;
    bool loaded_{};
    bool craftLoaded_{};
};

// Every material id (resType-3 non-essence bag item) whose live balance the plan builders read:
// the ones rarity<=1 accessories spend to enhance, PLUS every craft recipe's materials
// (313001/353000/313013 live only in the craft section, so the enhance rows never mention them).
// ReadBalances fills Balances::material for exactly these ids; an id it misses reads back as 0 and
// would wrongly block every craft or enhance plan that needs it.
inline std::set<int> BalanceMaterialIds(const Costs& costs) {
    std::set<int> ids;
    for (const auto& [id, info] : costs.All()) {
        if (info.rarity > 1) continue;
        for (const auto& row : info.cost)
            for (const auto& ci : row)
                if (ci[0] == 3 && !IsEssence(ci[1])) ids.insert(ci[1]);
    }
    for (const auto& [productId, recipe] : costs.Craft()) {
        for (const auto& ci : recipe.material)
            if (ci[0] == 3 && !IsEssence(ci[1])) ids.insert(ci[1]);
    }
    return ids;
}

// Which essences a target level may spend. +3 -> {1600031}; +5 -> {1600031, 1600032}.
// 1600033/34/35 are never allowed.
struct Bottles {
    std::array<bool, kEssenceCount> ok{};
};
inline Bottles AllowedBottles(int target) {
    Bottles bottles;
    bottles.ok[0] = true;                                      // 1600031
    if (target >= kEnhanceMax) bottles.ok[1] = true;     // 1600032
    return bottles;
}
inline bool BottleAllowed(const Bottles& bottles, int id) {
    if (!IsEssence(id)) return true;
    return bottles.ok[static_cast<std::size_t>(id - kEssenceFirst)];
}
// A cost row may be sent only when it exists, is non-empty (not max level) and every essence it
// uses is whitelisted. Anything else means "do not send; this item is blocked".
inline bool StepAllowed(const CostRow& row, const Bottles& allowed) {
    if (row.empty()) return false;
    for (const auto& item : row)
        if (item[0] == 3 && IsEssence(item[1]) && !BottleAllowed(allowed, item[1])) return false;
    return true;
}

// Live balances snapshot, filled from the game (essences and materials are bag items, particles
// and uni are currencies). A particle cap <= 0 means the game did not report one.
struct Balances {
    std::array<long long, kEssenceCount> essence{};
    std::array<long long, kParticleCount> particle{};
    std::array<long long, kParticleCount> particleCap{};
    long long uni{};
    std::map<int, long long> material;
    long long Material(int id) const {
        const auto found = material.find(id);
        return found == material.end() ? 0 : found->second;
    }
    bool operator==(const Balances&) const = default;
};

struct EnhanceSettings {
    int target{kEnhancePlus3};
    std::array<bool, kParticleCount> particles{};
    std::array<long long, kParticleCount> particleFloor{};
    long long whiteReserve{};   // 1600031 floor
    long long greenReserve{};   // 1600032 floor
    long long uniReserve{};
    bool operator==(const EnhanceSettings&) const = default;
};

enum class EnhanceBlock : int {
    None = 0,
    EssenceForbidden,   // a step would spend a non-whitelisted essence
    EssenceReserve,     // essence balance minus need below its reserve
    ParticleFloor,      // particle balance minus need below its floor
    Material,           // not enough material
    UniReserve,         // uni balance minus need below its reserve
    MaxLevel,           // no cost row for the current level
};

struct EnhanceStep {
    std::int32_t guid{};
    int config{};
    int fromLevel{};    // internal level before this step
};
struct EnhanceBlockInfo {
    std::int32_t guid{};
    int config{};
    EnhanceBlock reason{};
    int atLevel{};      // internal level the item stopped at
};
struct EnhancePlan {
    std::vector<EnhanceStep> steps;
    std::array<long long, kParticleCount> particleTotal{};
    std::array<long long, kEssenceCount> essenceTotal{};
    long long uniTotal{};
    std::map<int, long long> materialTotal;
    int itemCount{};    // distinct items that get at least one step
    int candidateCount{}; // eligible items considered (for the watch eval summary)
    std::vector<EnhanceBlockInfo> blocked;
};

inline long long EssenceReserveFor(const EnhanceSettings& s, int id) {
    if (id == kEssenceFirst) return s.whiteReserve;
    if (id == kEssenceFirst + 1) return s.greenReserve;
    return 0;
}

// Greedy enhance plan. Candidates are white and green (rarity 0-1) accessories, not locked or worn, below the
// internal target, in the cost table, whose particle is selected. Within one particle, half-done items
// first (higher internal level), then by guid. Candidates are served particle by particle: each round
// takes the next item of whichever still-pending particle currently has the highest simulated balance
// (ties: the smaller particle id), so the particle the player holds most of is burned down first. Every
// step is checked against running balances; when a step cannot be afforded the item stops at its
// current level and the next item is tried. plan.steps come out in that selection order.
inline EnhancePlan BuildEnhancePlan(const std::vector<Item>& items, const Balances& balances,
                                    const EnhanceSettings& s, const Costs& costs) {
    EnhancePlan plan;
    const int internalTarget = InternalTarget(s.target);
    const auto allowed = AllowedBottles(s.target);
    auto essence = balances.essence;
    auto particle = balances.particle;
    long long uni = balances.uni;
    std::map<int, long long> materialUsed;

    std::vector<std::size_t> candidates;
    for (std::size_t i = 0; i < items.size(); ++i) {
        const auto& item = items[i];
        if (!item.known || item.rarity < 0 || item.rarity > 1 || item.locked || item.equipped) continue;
        if (item.level >= internalTarget) continue;
        const auto* cost = costs.Find(item.config);
        if (!cost) continue;
        const int particleIndex = cost->particle - kParticleFirst;
        if (particleIndex < 0 || particleIndex >= kParticleCount || !s.particles[static_cast<std::size_t>(particleIndex)]) continue;
        candidates.push_back(i);
    }
    std::stable_sort(candidates.begin(), candidates.end(), [&](std::size_t a, std::size_t b) {
        if (items[a].level != items[b].level) return items[a].level > items[b].level;
        return items[a].guid < items[b].guid;
    });
    plan.candidateCount = static_cast<int>(candidates.size());

    // Plans one candidate's full affordable run (unchanged per-step logic), drawing down the running
    // balances. Called once per item in the particle-priority order chosen below.
    const auto planItem = [&](std::size_t index) {
        const auto& item = items[index];
        const auto* cost = costs.Find(item.config);
        int level = item.level;
        bool gotStep = false;
        EnhanceBlock reason = EnhanceBlock::None;
        for (; level < internalTarget; ++level) {
            if (level < 0 || level >= static_cast<int>(cost->cost.size())) { reason = EnhanceBlock::MaxLevel; break; }
            const auto& row = cost->cost[static_cast<std::size_t>(level)];
            if (!StepAllowed(row, allowed)) { reason = EnhanceBlock::EssenceForbidden; break; }
            EnhanceBlock fail = EnhanceBlock::None;
            for (const auto& ci : row) {
                const int type = ci[0], id = ci[1];
                const long long need = ci[2];
                if (type == 3 && IsEssence(id)) {
                    if (essence[static_cast<std::size_t>(id - kEssenceFirst)] - need < EssenceReserveFor(s, id)) {
                        fail = EnhanceBlock::EssenceReserve; break;
                    }
                } else if (type == 3) {
                    if (balances.Material(id) - (materialUsed[id] + need) < 0) { fail = EnhanceBlock::Material; break; }
                } else if (type == 10 && IsParticle(id)) {
                    if (particle[static_cast<std::size_t>(id - kParticleFirst)] - need < s.particleFloor[static_cast<std::size_t>(id - kParticleFirst)]) {
                        fail = EnhanceBlock::ParticleFloor; break;
                    }
                } else if (type == 10 && id == kUniCurrency) {
                    if (uni - need < s.uniReserve) { fail = EnhanceBlock::UniReserve; break; }
                }
            }
            if (fail != EnhanceBlock::None) { reason = fail; break; }
            for (const auto& ci : row) {
                const int type = ci[0], id = ci[1];
                const long long need = ci[2];
                if (type == 3 && IsEssence(id)) { essence[static_cast<std::size_t>(id - kEssenceFirst)] -= need; plan.essenceTotal[static_cast<std::size_t>(id - kEssenceFirst)] += need; }
                else if (type == 3) { materialUsed[id] += need; plan.materialTotal[id] += need; }
                else if (type == 10 && IsParticle(id)) { particle[static_cast<std::size_t>(id - kParticleFirst)] -= need; plan.particleTotal[static_cast<std::size_t>(id - kParticleFirst)] += need; }
                else if (type == 10 && id == kUniCurrency) { uni -= need; plan.uniTotal += need; }
            }
            plan.steps.push_back({item.guid, item.config, level});
            gotStep = true;
        }
        if (gotStep) ++plan.itemCount;
        if (level < internalTarget && reason != EnhanceBlock::None)
            plan.blocked.push_back({item.guid, item.config, reason, level});
    };

    // Group the sorted candidates by their stored particle (group order preserved), then repeatedly
    // serve the next item of whichever still-pending particle has the highest running balance.
    std::array<std::vector<std::size_t>, kParticleCount> byParticle;
    for (const auto index : candidates) {
        const auto* cost = costs.Find(items[index].config);
        byParticle[static_cast<std::size_t>(cost->particle - kParticleFirst)].push_back(index);
    }
    std::array<std::size_t, kParticleCount> cursor{};
    while (true) {
        int pick = -1;
        for (int i = 0; i < kParticleCount; ++i) {
            if (cursor[static_cast<std::size_t>(i)] >= byParticle[static_cast<std::size_t>(i)].size()) continue;
            if (pick < 0 || particle[static_cast<std::size_t>(i)] > particle[static_cast<std::size_t>(pick)]) pick = i;
        }
        if (pick < 0) break;   // every group exhausted; the loop advances one cursor each round
        planItem(byParticle[static_cast<std::size_t>(pick)][cursor[static_cast<std::size_t>(pick)]++]);
    }
    return plan;
}

enum class VerifyResult : int { Ok = 0, Mismatch, Fatal };
// Compares essence snapshots (1600031..35) taken before and after one upgrade request against the
// cost row that was sent. Any non-whitelisted essence that dropped is Fatal; a whitelisted essence
// whose drop is not exactly the table value is a Mismatch. (The level +1 check lives in the runner.)
inline VerifyResult Verify(const std::array<long long, kEssenceCount>& before,
                           const std::array<long long, kEssenceCount>& after,
                           const CostRow& row, const Bottles& allowed) {
    std::array<long long, kEssenceCount> expect{};
    for (const auto& ci : row)
        if (ci[0] == 3 && IsEssence(ci[1])) expect[static_cast<std::size_t>(ci[1] - kEssenceFirst)] += ci[2];
    for (std::size_t i = 0; i < kEssenceCount; ++i)
        if (!allowed.ok[i] && before[i] - after[i] > 0) return VerifyResult::Fatal;
    for (std::size_t i = 0; i < kEssenceCount; ++i)
        if (allowed.ok[i] && before[i] - after[i] != expect[i]) return VerifyResult::Mismatch;
    return VerifyResult::Ok;
}

struct PiggyEntry {
    std::int32_t guid{};
    int config{};
    int level{};
    long long ret{};    // particles returned when this item is smelted
};
struct PiggyPlan {
    std::vector<PiggyEntry> selected;   // fit under the cap and will be smelted
    std::vector<PiggyEntry> overflow;   // would push the particle over its cap
    long long retTotal{};
    long long resultBalance{};          // current + retTotal
};
// Candidates are white or green accessories, internal level > 0, not locked or worn, in the cost
// table, that store the given particle. Smallest return first; greedily add while current plus the
// running return stays within the cap. An unknown cap (<= 0) selects nothing. The piggy smelt
// bypasses the enhanced guard only (it targets enhanced items); every other protection still holds,
// so an item the lock rule matches or that a live guard (starred/gold/legend) protects is excluded.
inline PiggyPlan BuildPiggyPlan(const std::vector<Item>& items, int particleId,
                                long long current, long long cap, const Costs& costs,
                                const Rule& keep, const Guards& guards) {
    PiggyPlan plan;
    plan.resultBalance = current;
    if (cap <= 0) return plan;
    Guards piggyGuards = guards;
    piggyGuards.enhanced = 0;   // the only protection the piggy smelt lifts
    std::vector<PiggyEntry> candidates;
    for (const auto& item : items) {
        if (!item.known || item.rarity > 1 || item.level <= 0 || item.locked || item.equipped) continue;
        if (SmeltBlock(item, Kind::Accessory, keep, piggyGuards) != Block::None) continue;
        const auto* cost = costs.Find(item.config);
        if (!cost || cost->particle != particleId) continue;
        if (item.level >= static_cast<int>(cost->ret.size())) continue;
        long long ret = 0;
        for (const auto& ci : cost->ret[static_cast<std::size_t>(item.level)])
            if (ci[0] == 10 && ci[1] == particleId) ret += ci[2];
        if (ret <= 0) continue;
        candidates.push_back({item.guid, item.config, item.level, ret});
    }
    std::stable_sort(candidates.begin(), candidates.end(), [](const PiggyEntry& a, const PiggyEntry& b) {
        if (a.ret != b.ret) return a.ret < b.ret;
        return a.guid < b.guid;
    });
    long long running = current;
    for (auto& entry : candidates) {
        if (running + entry.ret <= cap) { running += entry.ret; plan.retTotal += entry.ret; plan.selected.push_back(entry); }
        else plan.overflow.push_back(entry);
    }
    plan.resultBalance = running;
    return plan;
}

// ---------------------------------------------------------------- Craft (make-green) plan model
//
// The overflow-guard crafts fresh level-0 green accessories so the following enhance pass can burn
// element particles down before they overflow their cap. One piece raised 0 -> target spends the
// particle's per-level cost summed over the steps that run (+3 -> 3 steps, +5 -> 5 steps), which is
// identical across every green of the same particle. Crafting is purely to add pieces beyond what
// the blank greens already in the bag can absorb.

struct CraftSettings {
    int maxCount{10};               // most pieces to craft in one run
    long long shardReserve{};       // 313001 (kMatCraftWhiteShard) floor
    long long fiberReserve{};       // 353000 (kMatCraftType0Fiber) floor
    long long type1Reserve{};       // 313013 (kMatCraftType1Shard) floor
    bool operator==(const CraftSettings&) const = default;
};

inline long long MaterialReserveFor(const CraftSettings& s, int id) {
    if (id == kMatCraftWhiteShard) return s.shardReserve;
    if (id == kMatCraftType0Fiber) return s.fiberReserve;
    if (id == kMatCraftType1Shard) return s.type1Reserve;
    return 0;
}

enum class CraftBlock : int {
    None = 0,
    NoSurplus,        // the particle is not above its floor, so nothing needs burning
    NoRecipe,         // no green recipe stores this particle
    AbsorbedByBlanks, // the blank greens already in the bag cover the surplus
    MaxCount,         // the per-run craft cap is used up
    Material,         // a material would drop below its reserve
    Essence,          // essence to enhance the new pieces would drop below its reserve
};

struct CraftStep {
    int productId{};
    int accessory{};
    int particle{};
    bool operator==(const CraftStep&) const = default;
};
struct CraftBlockInfo {
    int particle{};
    CraftBlock reason{};
    int wanted{};     // pieces the surplus asked for
    int made{};       // pieces actually planned (0 when fully blocked)
};
struct CraftPlan {
    std::vector<CraftStep> steps;                      // one entry per piece, in craft order
    std::map<int, long long> materialTotal;            // material id -> total consumed
    std::array<long long, kEssenceCount> essenceTotal{}; // essence to enhance the new pieces to target
    std::vector<CraftBlockInfo> blocked;
    int pieceCount{};                                  // == steps.size()
};

// Particle and essence spent over the selected steps of a white or green accessory.
struct CraftUnit {
    long long particle{};
    std::array<long long, kEssenceCount> essence{};
    bool ok{};
};
inline CraftUnit CraftUnitCostRange(const Costs& costs, int accessory, int particleId, int fromLevel, int toLevel) {
    CraftUnit unit;
    const auto* ac = costs.Find(accessory);
    if (!ac) return unit;
    for (int lv = std::max(0, fromLevel); lv < toLevel && lv < static_cast<int>(ac->cost.size()); ++lv)
        for (const auto& ci : ac->cost[static_cast<std::size_t>(lv)]) {
            if (ci[0] == 10 && ci[1] == particleId) unit.particle += ci[2];
            else if (ci[0] == 3 && IsEssence(ci[1])) unit.essence[static_cast<std::size_t>(ci[1] - kEssenceFirst)] += ci[2];
        }
    unit.ok = unit.particle > 0;
    return unit;
}
inline CraftUnit CraftUnitCost(const Costs& costs, int accessory, int particleId, int internalTarget) {
    return CraftUnitCostRange(costs, accessory, particleId, 0, internalTarget);
}

// Builds the make-green plan. Candidates are the selected, green-usable particles (700..706); for
// each, the surplus over its floor is reduced by what eligible white/green items in the bag
// will absorb, and the rest is rounded up into a per-particle piece demand. Allocation then runs one
// unit at a time across all particles by simulated balance: each round serves the particle whose
// simulated balance (current - already-reserved blank absorption - already-allocated * per-piece
// particle) is highest (ties: smaller id), so the particle held most is burned down first. A unit is
// either reserving the essence of one of that particle's existing items (the following enhance pass
// raises them, so their essence is charged first) or crafting one new piece; a particle reserves all
// its blanks before it crafts, but the interleave across particles means a high-balance particle's new
// pieces are served ahead of a lower-balance particle's blanks. Every new piece is checked against the
// shared running state: the per-run cap, the material reserves and the essence needed to enhance the
// new pieces (0.2.0 whitelist: +3 counts only 1600031, +5 adds 1600032); a particle stopped by a
// budget records its reason and leaves the queue while the others go on. Recipes are chosen
// deterministically: for a particle with several recipes, the one that can afford the most pieces now,
// breaking ties by the smallest product id; when the chosen recipe's material later runs dry and more
// than one particle is crafting, it switches to another affordable recipe rather than stopping.
inline CraftPlan BuildCraftPlan(const std::vector<Item>& items, const Balances& balances,
                                const EnhanceSettings& enh, const CraftSettings& craft, const Costs& costs) {
    CraftPlan plan;
    if (!costs.CraftLoaded()) return plan;
    const int internalTarget = InternalTarget(enh.target);

    // Group green recipes by the particle they store.
    std::map<int, std::vector<const CraftRecipe*>> byParticle;
    for (const auto& [pid, recipe] : costs.Craft()) {
        const auto* ac = costs.Find(recipe.accessory);
        if (!ac || ac->rarity != 1) continue;
        if (ac->particle < kParticleFirst || ac->particle > kParticleLast) continue;
        byParticle[ac->particle].push_back(&recipe);
    }

    // Running balances the plan draws down as it commits pieces.
    auto essence = balances.essence;
    std::map<int, long long> material;
    const auto materialLeft = [&](int id) -> long long {
        const auto found = material.find(id);
        return found == material.end() ? balances.Material(id) : found->second;
    };

    // Per-particle working state. Phase 1 sets it up in id order; phase 3 then interleaves blank
    // essence reservation and new-piece crafting across particles by simulated balance.
    struct Blank {
        long long particle{};                      // particle absorbed by affordable steps
        std::array<long long, kEssenceCount> essence{};   // essence the enhance pass will spend on it
    };
    struct ParticleState {
        int particleId{};
        std::vector<const CraftRecipe*> recipes;   // sorted by product id, smallest first
        CraftUnit unit;
        long long surplus{};
        long long absorbed{};                      // particle the counted blanks absorb (capped at surplus)
        long long processed{};                     // particle of blanks whose essence is already reserved
        std::vector<Blank> blanks;                 // blanks (absorption order) whose essence to reserve
        std::size_t blankCursor{};
        int wanted{};
        int made{};
        const CraftRecipe* chosen{};
        CraftBlock reason{CraftBlock::None};
        bool active{};                             // may still craft a new piece
    };
    std::array<ParticleState, kParticleCount> state{};

    // Phase 1 (id order): surplus, recipes and per-piece unit cost per selected particle. NoSurplus /
    // NoRecipe are recorded here and the particle drops out.
    for (int i = 0; i < kParticleCount; ++i) {
        const int particleId = kParticleFirst + i;
        if (!enh.particles[static_cast<std::size_t>(i)]) continue;        // not a selected particle
        const long long surplus = balances.particle[static_cast<std::size_t>(i)] - enh.particleFloor[static_cast<std::size_t>(i)];
        if (surplus <= 0) { plan.blocked.push_back({particleId, CraftBlock::NoSurplus, 0, 0}); continue; }
        const auto recipes = byParticle.find(particleId);
        if (recipes == byParticle.end() || recipes->second.empty()) { plan.blocked.push_back({particleId, CraftBlock::NoRecipe, 0, 0}); continue; }
        // The per-piece cost is identical for every green of this particle; take it from any recipe.
        const CraftUnit unit = CraftUnitCost(costs, recipes->second.front()->accessory, particleId, internalTarget);
        if (!unit.ok) { plan.blocked.push_back({particleId, CraftBlock::NoRecipe, 0, 0}); continue; }
        auto& ps = state[static_cast<std::size_t>(i)];
        ps.particleId = particleId; ps.surplus = surplus; ps.unit = unit; ps.active = true;
        ps.recipes = recipes->second;
        std::stable_sort(ps.recipes.begin(), ps.recipes.end(),
            [](const CraftRecipe* a, const CraftRecipe* b) { return a->productId < b->productId; });
    }

    // Phase 2: reuse the actual enhancement simulation, including per-particle floors and the
    // shared material, uni and essence budgets. Steps for one item are contiguous (level DESC,
    // guid ASC within each particle). Only affordable steps reserve essence in phase 3.
    auto selected = enh;
    for (std::size_t i = 0; i < state.size(); ++i) selected.particles[i] = state[i].active;
    const auto existing = BuildEnhancePlan(items, balances, selected, costs);
    for (std::size_t first = 0; first < existing.steps.size();) {
        const auto& step = existing.steps[first];
        const auto* ac = costs.Find(step.config);
        auto& ps = state[static_cast<std::size_t>(ac->particle - kParticleFirst)];
        std::size_t end = first + 1;
        while (end < existing.steps.size() && existing.steps[end].guid == step.guid) ++end;
        const auto own = CraftUnitCostRange(costs, step.config, ps.particleId, step.fromLevel,
                                           existing.steps[end - 1].fromLevel + 1);
        if (own.ok) {
            ps.absorbed += own.particle;
            ps.blanks.push_back({own.particle, own.essence});
        }
        first = end;
    }
    for (auto& ps : state) {
        if (!ps.active) continue;
        const auto absorbed = ps.absorbed;
        if (absorbed >= ps.surplus) { ps.active = false; plan.blocked.push_back({ps.particleId, CraftBlock::AbsorbedByBlanks, 0, 0}); continue; }
        const long long need = ps.surplus - absorbed;
        ps.wanted = static_cast<int>((need + ps.unit.particle - 1) / ps.unit.particle);   // round up
    }

    // Recipe re-choice (below) only engages when more than one particle is crafting new pieces, so a
    // single selected particle plans exactly one recipe to its affordable limit (0.2.0 behaviour).
    int craftingParticles = 0;
    for (int i = 0; i < kParticleCount; ++i) if (state[static_cast<std::size_t>(i)].wanted > 0) ++craftingParticles;
    const bool multiRecipe = craftingParticles > 1;

    // Phase 3: interleave blank-essence reservation and new pieces one unit at a time. Each round serves
    // the still-pending particle with the highest simulated balance (ties: smaller id). A particle with
    // an unreserved blank reserves that blank's essence first; otherwise it crafts one new piece, which
    // runs the per-run cap, the recipe material reserves and the essence reserve; the first binding
    // budget stops that particle.
    int totalMade = 0;
    const auto affordsOne = [&](const CraftRecipe* recipe) {
        for (const auto& ci : recipe->material)
            if (materialLeft(ci[1]) - ci[2] < MaterialReserveFor(craft, ci[1])) return false;
        return true;
    };
    // The recipe that affords the most pieces for the remaining budgeted demand now; ties go to the
    // smallest product id (ps.recipes is already sorted). Returns null only when the particle has no
    // recipe at all (NoRecipe); a returned recipe may still afford zero pieces.
    const auto chooseRecipe = [&](const ParticleState& ps) -> const CraftRecipe* {
        const int cap = std::min(ps.wanted - ps.made, craft.maxCount - totalMade);
        const CraftRecipe* best = nullptr;
        int bestAfford = -1;
        for (const auto* recipe : ps.recipes) {
            int afford = cap;
            for (const auto& ci : recipe->material) {
                if (ci[2] <= 0) continue;
                const long long room = materialLeft(ci[1]) - MaterialReserveFor(craft, ci[1]);
                afford = std::min<int>(afford, room <= 0 ? 0 : static_cast<int>(room / ci[2]));
            }
            if (afford > bestAfford) { bestAfford = afford; best = recipe; }
        }
        return best;
    };
    const auto tryPiece = [&](ParticleState& ps) {
        if (totalMade >= craft.maxCount) { ps.reason = CraftBlock::MaxCount; ps.active = false; return; }
        if (!ps.chosen) {
            ps.chosen = chooseRecipe(ps);
            if (!ps.chosen) { ps.reason = CraftBlock::NoRecipe; ps.active = false; return; }
        } else if (multiRecipe && !affordsOne(ps.chosen)) {
            // The locked recipe's material ran dry. If another recipe for this particle can still
            // afford a piece, switch to it rather than stopping while a different material could craft.
            if (const auto* alt = chooseRecipe(ps); alt && affordsOne(alt)) ps.chosen = alt;
        }
        if (!affordsOne(ps.chosen)) { ps.reason = CraftBlock::Material; ps.active = false; return; }
        for (std::size_t e = 0; e < kEssenceCount; ++e) {
            if (ps.unit.essence[e] <= 0) continue;
            if (essence[e] - ps.unit.essence[e] < EssenceReserveFor(enh, kEssenceFirst + static_cast<int>(e))) { ps.reason = CraftBlock::Essence; ps.active = false; return; }
        }
        plan.steps.push_back({ps.chosen->productId, ps.chosen->accessory, ps.particleId});
        for (const auto& ci : ps.chosen->material) { material[ci[1]] = materialLeft(ci[1]) - ci[2]; plan.materialTotal[ci[1]] += ci[2]; }
        for (std::size_t e = 0; e < kEssenceCount; ++e) { essence[e] -= ps.unit.essence[e]; plan.essenceTotal[e] += ps.unit.essence[e]; }
        ++ps.made; ++totalMade;
        if (ps.made >= ps.wanted) ps.active = false;   // demand met, not a block
    };
    while (true) {
        int pick = -1;
        long long bestSim = 0;
        for (int i = 0; i < kParticleCount; ++i) {
            auto& ps = state[static_cast<std::size_t>(i)];
            const bool pendingBlank = ps.blankCursor < ps.blanks.size();
            const bool pendingPiece = ps.active && ps.made < ps.wanted;
            if (!pendingBlank && !pendingPiece) continue;
            const long long sim = balances.particle[static_cast<std::size_t>(i)] - ps.processed -
                static_cast<long long>(ps.made) * ps.unit.particle;
            if (pick < 0 || sim > bestSim) { pick = i; bestSim = sim; }
        }
        if (pick < 0) break;   // each round reserves a blank, commits a piece or drops a particle
        auto& ps = state[static_cast<std::size_t>(pick)];
        if (ps.blankCursor < ps.blanks.size()) {
            const auto& blank = ps.blanks[ps.blankCursor++];
            for (std::size_t e = 0; e < kEssenceCount; ++e) essence[e] -= blank.essence[e];
            ps.processed += blank.particle;
        } else {
            tryPiece(ps);
        }
    }

    // Phase 4: record the particles that wanted pieces but did not get them all.
    for (int i = 0; i < kParticleCount; ++i) {
        const auto& ps = state[static_cast<std::size_t>(i)];
        if (ps.wanted > 0 && ps.made < ps.wanted && ps.reason != CraftBlock::None)
            plan.blocked.push_back({ps.particleId, ps.reason, ps.wanted, ps.made});
    }
    plan.pieceCount = static_cast<int>(plan.steps.size());
    return plan;
}

} // namespace equiphelper

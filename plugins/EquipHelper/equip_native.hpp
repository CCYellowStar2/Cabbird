#pragma once

// Game access for EquipHelper. Every function runs inside one Game with_runtime_v2 callback;
// only plain values and the reply inbox's GC handles outlive it. Requests go through the
// game's own AccessoryManager and SoulEssenceManager methods, the same ones its bag pages use.
#include "cabbird/plugin_support/inventory_native.hpp"
#include "cabbird/plugin_support/native_reply.hpp"
#include "equip_rules.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace equiphelper::game {
using cabbird::plugins::native::Object;
using cabbird::plugins::native::ReplyInbox;
using cabbird::plugins::native::Runtime;
namespace inventory = cabbird::plugins::inventory;

constexpr auto kAccessoryManager = "Azur.Gameplay.PlayerModule.AccessoryManager";
constexpr auto kSoulManager = "Lens.Gameplay.Modules.BigWorld.SoulEssenceManager";
constexpr auto kCallback = "Azur.Gameplay.Core.Net.OnNetMsgCallback";
constexpr auto kLangString = "Lens.Gameplay.Modules.BigWorld.Config.LangString";
constexpr auto kHomeStore = "Lens.Gameplay.UI.Home.HomeStore";
constexpr auto kProductModule = "Lens.Gameplay.UI.Home.HomeStoreModule_Product";
constexpr auto kQuickProductList = "System.Collections.Generic.List<Lens.Gameplay.UI.Home.QuickProductConfigData>";

// Server codes the runner reacts to; the rest are only reported.
constexpr std::int32_t kTooFrequent = 10208;
// Local outcomes, negative so they never collide with server codes.
constexpr std::int32_t kNoReply = -1;
constexpr std::int32_t kUnconfirmed = -2;
constexpr std::int32_t kAccountChanged = -3;
constexpr std::int32_t kCancelled = -4;
constexpr std::int32_t kUnavailable = -5;
constexpr std::int32_t kSendFailed = -6;
// Enhance (upgrade) outcomes.
constexpr std::int32_t kReconcileMismatch = -7;   // essence drop or level did not match the table
constexpr std::int32_t kFatalEssence = -8;        // a non-whitelisted essence was consumed; latched
constexpr std::int32_t kLevelUnconfirmed = -9;    // answered but the level never rose by one
// Craft (make-green) outcomes.
constexpr std::int32_t kCraftNoDeduct = -10;   // the order was sent but no material was deducted in time
constexpr std::int32_t kCraftMismatch = -11;   // the material deduction did not match the recipe
constexpr std::int32_t kCraftNoFinish = -12;   // the crafted item did not arrive in time (still crafting)
constexpr std::int32_t kCraftQueueBusy = -13;  // the quick-production queue is not idle
constexpr std::int32_t kProductUnavailable = -14; // the home production module could not be reached
constexpr std::int32_t kCraftAllSkipped = -15;    // every planned recipe was locked or unaffordable (nothing made)
constexpr std::int32_t kInBattle = -16;           // the player entered combat; the run stopped before sending (not a failure)

// Upper bound on reflective item reads done in one Game frame by a runner's pick loop, so a long
// run of skipped guids cannot stall a single callback; the loop continues on the next frame.
constexpr std::size_t kPickBudget = 150;

inline bool TablesReady(Runtime& r) {
    return r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.Core.Table.TableMgr", "TableLoadReady", "System.Boolean", {}, true)));
}
inline Object* Manager(Runtime& r, Kind kind) {
    return kind == Kind::Accessory
        ? inventory::Static(r, inventory::World, "get_AccessoryMgr", kAccessoryManager)
        : inventory::Static(r, inventory::World, "get_SoulEssenceMgr", kSoulManager);
}
// Owned item guids, read once per scan.
inline std::vector<std::int32_t> Guids(Runtime& r, Object* manager, Kind kind) {
    if (kind == Kind::Accessory)
        return r.Ints(inventory::Call(r, manager, "getAccessoryGuidList", "System.Collections.Generic.List<System.Int32>"), 10000);
    std::vector<std::int32_t> result;
    for (auto* key : r.Keys(inventory::Call(r, manager, "getSoulEssenceMap", "@ref"), 10000))
        result.push_back(r.Value<std::int32_t>(key));
    return result;
}
inline Object* Find(Runtime& r, Object* manager, Kind kind, std::int32_t guid) {
    auto id = guid;
    return inventory::Call(r, manager, kind == Kind::Accessory ? "getAccessory" : "getsoulessenceItem", "@ref",
        {"System.Int32"}, {&id});
}

// Currency and bag reads for the particle overview, the enhance preview and runtime prechecks.
// Particles (700..708) and uni (2) are currencies on MyPlayerData; essences and materials are
// bag items. GetElementCurrencyMaxNum returns the live particle cap (0 or below means unknown).
inline Object* MyPlayer(Runtime& r) {
    auto* player = inventory::Static(r, inventory::World, "get_playerMgr", "Azur.Gameplay.PlayerModule.PlayerManager");
    return player ? inventory::Call(r, player, "get_myPlayerData", "Azur.Gameplay.PlayerModule.MyPlayerData") : nullptr;
}
inline Object* Bag(Runtime& r) {
    return inventory::Static(r, inventory::World, "get_BagMgr", "Azur.Gameplay.PlayerModule.BagManager");
}
inline long long Currency(Runtime& r, Object* mine, int id) {
    if (!mine) return 0;
    auto cid = static_cast<std::int32_t>(id);
    return r.Value<std::int64_t>(inventory::Call(r, mine, "GetCurrencyNum", "System.Int64", {"System.Int32"}, {&cid}));
}
inline long long CurrencyMax(Runtime& r, Object* mine, int id) {
    if (!mine) return 0;
    auto cid = static_cast<std::int32_t>(id);
    return r.Value<std::int64_t>(inventory::Call(r, mine, "GetElementCurrencyMaxNum", "System.Int64", {"System.Int32"}, {&cid}));
}
inline int ItemCount(Runtime& r, Object* bag, int id) {
    if (!bag) return 0;
    auto iid = static_cast<std::int32_t>(id);
    return r.Value<std::int32_t>(inventory::Call(r, bag, "getItemNumByItemId", "System.Int32", {"System.Int32"}, {&iid}));
}

// Fills a Balances snapshot for the overview and the plan builders. Material ids are only those
// referenced by rarity<=1 accessories (the ones enhance and piggy can touch), kept small.
inline bool ReadBalances(Runtime& r, const equiphelper::Costs& costs, equiphelper::Balances& out) {
    out = {};
    auto* mine = MyPlayer(r);
    auto* bag = Bag(r);
    if (!mine || !bag) return false;
    for (int i = 0; i < equiphelper::kEssenceCount; ++i)
        out.essence[static_cast<std::size_t>(i)] = ItemCount(r, bag, equiphelper::kEssenceFirst + i);
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        out.particle[static_cast<std::size_t>(i)] = Currency(r, mine, equiphelper::kParticleFirst + i);
        out.particleCap[static_cast<std::size_t>(i)] = CurrencyMax(r, mine, equiphelper::kParticleFirst + i);
    }
    out.uni = Currency(r, mine, equiphelper::kUniCurrency);
    // The enhance rows cover only the per-level materials of rarity<=1 accessories; the craft recipes'
    // materials (313001/353000/313013) live solely in the craft section, so this also reads those.
    // Without them Balances::Material() would return 0 and block every craft plan on "material".
    for (const int id : equiphelper::BalanceMaterialIds(costs)) out.material[id] = ItemCount(r, bag, id);
    return true;
}

// Several independent battle readings. controlling is the controlling entity's own
// BattleManager.IsInBattle(EntityHandle); mine is BattleRelationUtil.IsInMyBusinessBattle(), added
// because enhance was observed to go unanswered while an enemy was targeting the player and
// IsInBattle still read false (whether mine covers that state is confirmed by the no-reply log).
// field/kibo/boss are the global battle-type flags, read for the diagnostic log only; their exact
// meaning is unverified, so they never gate.
// Each reading has its own try/catch: a missing class, no controlling entity or any invoke error
// degrades that one reading to false, so an unreadable probe can never falsely report "in battle".
struct BattleProbe { bool controlling{}, mine{}, field{}, kibo{}, boss{}; };

// The controlling entity's own battle flag (BattleManager.IsInBattle(EntityHandle)).
inline bool ProbeControllingBattle(Runtime& r) {
    constexpr auto kEntityHandle = "Lens.Gameplay.Modules.BigWorld.EntityHandle";
    try {
        const auto* getEntity = r.TryMethod("Lens.Gameplay.Modules.BigWorld.EntityManager",
            "get_ControllingEntity", kEntityHandle, {}, true);
        if (!getEntity) return false;
        auto* handle = r.Invoke(getEntity, nullptr, {});
        if (!handle || r.TypeName(handle) != kEntityHandle) return false;
        const auto* isInBattle = r.TryMethod("Lens.Gameplay.Modules.BigWorld.BattleManager",
            "IsInBattle", "System.Boolean", {kEntityHandle}, true);
        if (!isInBattle) return false;
        return r.Value<bool>(r.Invoke(isInBattle, nullptr, {r.Payload(handle)}));
    } catch (...) { return false; }
}
// A static, parameterless, bool-returning reading on `cls`. An absent method or invoke error -> false.
inline bool ProbeStaticFlag(Runtime& r, std::string_view cls, std::string_view method) {
    try {
        const auto* fn = r.TryMethod(cls, method, "System.Boolean", {}, true);
        if (!fn) return false;
        return r.Value<bool>(r.Invoke(fn, nullptr, {}));
    } catch (...) { return false; }
}
inline BattleProbe ProbeBattle(Runtime& r) {
    constexpr auto kBattleManager = "Lens.Gameplay.Modules.BigWorld.BattleManager";
    BattleProbe p;
    p.controlling = ProbeControllingBattle(r);
    // IsInMyBusinessBattle has a FightSetInfo overload too; the empty parameter list selects the
    // parameterless one (TryMethod matches on param count, so the two never collide).
    p.mine = ProbeStaticFlag(r, "Lens.Gameplay.Modules.BigWorld.BattleRelationUtil", "IsInMyBusinessBattle");
    p.field = ProbeStaticFlag(r, kBattleManager, "IsInFieldBattle");
    p.kibo = ProbeStaticFlag(r, kBattleManager, "IsInKiBoBattle");
    p.boss = ProbeStaticFlag(r, kBattleManager, "IsInBossBattle");
    return p;
}
// The gate the runners and the watch use: the controlling entity is in battle, or the player is in
// a battle that concerns them. The global field/kibo/boss flags are diagnostic only and never
// gate. Short-circuits, so it reads `mine` only when `controlling` is false.
inline bool InBattle(Runtime& r) {
    return ProbeControllingBattle(r) ||
        ProbeStaticFlag(r, "Lens.Gameplay.Modules.BigWorld.BattleRelationUtil", "IsInMyBusinessBattle");
}

// ---------------------------------------------------------------- Home quick-production (craft)
//
// The green recipes are made through the home store's production module, the same path the home UI
// uses: HomeStore.GetStore() -> get_ProductModule(). ReqSimpleProductStart places one order; the
// quick-production queue must be idle first (OnIsHadIdleQueueWithFastProduct) and the recipe
// unlocked (QuickProductConfigData.IsLock). The order carries no reward callback: the runner
// confirms it by the exact material deduction and by the finished item arriving in the bag.
// TryMethod so a missing HomeStore class during loading returns nullptr instead of throwing out
// of the caller (the watch would otherwise log an exception rather than a clean "world-not-ready").
inline Object* ProductModule(Runtime& r) {
    const auto* getStore = r.TryMethod(kHomeStore, "GetStore", kHomeStore, {}, true);
    if (!getStore) return nullptr;
    auto* store = r.Invoke(getStore);
    return store ? inventory::Call(r, store, "get_ProductModule", kProductModule) : nullptr;
}
// True when the quick-production queue has a free slot to take a new order.
inline bool QuickQueueIdle(Runtime& r, Object* module) {
    return module != nullptr &&
        r.Value<bool>(inventory::Call(r, module, "OnIsHadIdleQueueWithFastProduct", "System.Boolean"));
}
// Reads the recipe's locked state from the quick-production config list. `found` is set false when
// the product is not listed; the caller then treats it as unavailable (never crafts it).
inline bool RecipeUnlocked(Runtime& r, Object* module, int productId, bool& found) {
    found = false;
    if (!module) return false;
    auto* list = inventory::Call(r, module, "GetQuickProductDataList", kQuickProductList);
    if (!list) return false;
    for (auto* data : r.Items(list, 4096)) {
        if (!data || r.Read<std::int32_t>(data, "ProductId", "System.Int32") != productId) continue;
        found = true;
        return !r.Read<bool>(data, "IsLock", "System.Boolean");
    }
    return false;
}
// The current count of owned accessories, used only as context in logs. No reliable accessory cap
// was found in the dump, so bag-space is backstopped by the per-run craft cap in the window.
inline int AccessoryCount(Runtime& r, Object* manager) {
    return manager ? static_cast<int>(Guids(r, manager, Kind::Accessory).size()) : 0;
}
// Sends one quick-production order. selectMaterial and the reward callback are both null: the
// recipe's materials are fixed and the plugin does not rely on the order callback (§5 of the api
// note). The server deducts the materials at once and later pushes the finished item into the bag.
inline void SendCraft(Runtime& r, Object* module, int productId) {
    auto pid = static_cast<std::uint32_t>(productId);
    std::uint32_t count = 1;
    inventory::Call(r, module, "ReqSimpleProductStart", "System.Void",
        {"System.UInt32", "System.UInt32", "System.UInt32[]", "System.Action"},
        {&pid, &count, nullptr, nullptr});
}

struct ConfigInfo {
    bool known{};
    int rarity{}, slot{}, set{};
    bool decomposable{true};
    std::string name;   // the client's own text
};

// Table rows by config id, read once per session. The accessory and soul essence tables are
// global (bag sync and reward popups read them everywhere), so GetData runs without a scene
// check; a row whose id does not answer back is treated as unknown and never touched.
class Tables final {
public:
    const ConfigInfo& Get(Runtime& r, Kind kind, int id) {
        auto& cache = kind == Kind::Accessory ? accessory_ : soul_;
        if (const auto found = cache.find(id); found != cache.end()) return found->second;
        ConfigInfo info;
        if (auto* row = Row(r, kind == Kind::Accessory ? "TDAccessoryTable" : "TDSoulessenceTable",
                kind == Kind::Accessory ? "TDAccessory" : "TDSoulessence", id)) {
            info.known = true;
            info.rarity = Int(r, row, "get_rarity");
            info.name = Name(r, row);
            if (kind == Kind::Accessory) {
                info.slot = Int(r, row, "get_type");
                info.set = Int(r, row, "get_setId");
            } else {
                info.decomposable = !inventory::ReadText(r, inventory::Call(r, row, "get_decomposed", "System.String")).empty();
            }
        }
        return cache.emplace(id, std::move(info)).first->second;
    }
    const std::string& SetName(Runtime& r, int set) {
        if (const auto found = sets_.find(set); found != sets_.end()) return found->second;
        std::string name;
        if (set > 0) if (auto* row = Row(r, "TDAccessorySetTable", "TDAccessorySet", set)) name = Name(r, row);
        return sets_.emplace(set, std::move(name)).first->second;
    }
    void Clear() { accessory_.clear(); soul_.clear(); sets_.clear(); }

private:
    static int Int(Runtime& r, Object* row, const char* getter) {
        return r.Value<std::int32_t>(inventory::Call(r, row, getter, "System.Int32"));
    }
    static std::string Name(Runtime& r, Object* row) {
        auto* text = inventory::Call(r, row, "get_name", kLangString);
        return text ? inventory::ReadText(r, inventory::Call(r, text, "get_value", "System.String")) : std::string{};
    }
    static Object* Row(Runtime& r, std::string_view table, std::string_view row, int id) {
        // GetData answers a missing id with an all-zero row, whose id 0 would echo an id of 0.
        if (id <= 0) return nullptr;
        auto key = static_cast<std::int32_t>(id);
        bool errors = false;
        auto* value = r.Invoke(r.Method("Azur.Gameplay.Table." + std::string(table), "GetData",
            "Azur.Gameplay.Table." + std::string(row), {"System.Int32", "System.Boolean"}, true), nullptr, {&key, &errors});
        return value && Int(r, value, "get_id") == id ? value : nullptr;
    }
    std::unordered_map<int, ConfigInfo> accessory_, soul_;
    std::unordered_map<int, std::string> sets_;
};

inline Item ReadItem(Runtime& r, Tables& tables, Kind kind, Object* object) {
    Item item;
    item.guid = r.Read<std::int32_t>(object, "guid", "System.Int32");
    item.level = r.Read<std::int32_t>(object, "level", "System.Int32");
    item.equipped = r.Read<std::uint64_t>(object, "wearHero", "System.UInt64") != 0;
    item.locked = r.Read<bool>(object, "bLock", "System.Boolean");
    if (kind == Kind::Accessory) {
        item.config = r.Read<std::int32_t>(object, "accessoryId", "System.Int32");
        item.star = static_cast<int>(r.Read<std::uint32_t>(object, "grade", "System.UInt32"));
        item.quality = static_cast<int>(r.Read<std::uint32_t>(object, "quality", "System.UInt32"));
        const auto score = r.Read<float>(object, "score", "System.Single");
        item.score = std::isfinite(score) ? static_cast<int>(std::lround(score)) : 0;
    } else {
        item.config = r.Read<std::int32_t>(object, "soulEssenceId", "System.Int32");
        item.star = r.Read<std::int32_t>(object, "star", "System.Int32");
        const auto exp = r.Read<std::uint32_t>(object, "exp", "System.UInt32");
        item.exp = exp > 0x7fffffffu ? 0x7fffffff : static_cast<int>(exp);
    }
    const auto& info = tables.Get(r, kind, item.config);
    item.known = info.known;
    item.rarity = info.rarity;
    item.slot = info.slot;
    item.set = info.set;
    item.decomposable = info.decomposable;
    return item;
}

inline Object* UIntArray(Runtime& r, const std::vector<std::int32_t>& values) {
    auto* array = r.Array(r.Class("System.UInt32"), values.size());
    for (std::size_t i{}; i < values.size(); ++i) r.ArraySet(array, i, r.Box(static_cast<std::uint32_t>(values[i])));
    return array;
}

enum class Action : int { Lock = 0, Unlock = 1, Smelt = 2, Upgrade = 3, SmeltPiggy = 4, Craft = 5 };
// The piggy smelt uses the same request and settle path as an ordinary smelt; only its candidate
// test (in the window) differs.
inline bool SmeltLike(Action action) { return action == Action::Smelt || action == Action::SmeltPiggy; }

struct Pace {
    double delay{1.0};       // seconds between two requests
    std::size_t batch{1};    // items per smelt request; lock requests carry one item
    double timeout{12.0};    // seconds to wait for a reply, and for a smelt to leave the bag
};

// One action over a fixed list of guids, one request in flight. Every item is read again right
// before its request, including a request sent again after "too frequent", and dropped when the
// predicate refuses it now. A lock counts once the server answers 0 (the game then updates the
// item itself); a smelt counts once its items have left the bag. A smelt that is answered but
// never leaves the bag stops the run unconfirmed and is not sent again. A step that keeps failing
// for longer than the reply timeout ends the run.
class Runner final {
public:
    using Allowed = std::function<bool(Runtime&, Object*)>;

    void Begin(Runtime& r, std::uint32_t owner, Kind kind, Action action, std::vector<std::int32_t> guids,
               int piggyParticle = 0) {
        Reset(r);
        kind_ = kind; action_ = action; owner_ = owner; guids_ = std::move(guids);
        piggyParticle_ = piggyParticle; piggyBefore_ = 0;
        active_ = true;
    }
    void Tick(Runtime& r, std::uint64_t now, const Pace& pace, const Allowed& allowed) {
        if (!active_) return;
        const auto timeout = static_cast<std::uint64_t>(pace.timeout * 1000.0);
        try {
            Step(r, now, timeout, pace, allowed);
            failingSince_ = 0;
        } catch (...) {
            if (active_) {
                if (failingSince_ == 0) failingSince_ = now;
                else if (now - failingSince_ >= timeout) Finish(r, kUnavailable);
            }
            throw;
        }
    }
    // Stops between requests. Items of a sent smelt that have already left the bag count; true when
    // a sent request may still be processed, so the bag changes after the run has stopped.
    bool Cancel(Runtime& r) noexcept {
        if (!active_) return false;
        const bool pending = state_ != State::Pausing;
        try {
            if (pending && SmeltLike(action_))
                if (auto* manager = Manager(r, kind_)) done_ += static_cast<int>(flight_.size() - Remaining(r, manager));
        } catch (...) {}
        Finish(r, kCancelled);
        return pending;
    }
    void Reset(Runtime& r) noexcept {
        inbox_.Reset(r);
        Clear();
    }
    // Forgets the run without touching the game; the reply inbox's handles are released apart.
    void Clear() noexcept {
        guids_.clear(); flight_.clear();
        next_ = 0; done_ = 0; skipped_ = 0; code_ = 0; busy_ = 0;
        resume_ = 0; deadline_ = 0; failingSince_ = 0; owner_ = 0;
        piggyParticle_ = 0; piggyBefore_ = 0;
        state_ = State::Pausing; active_ = false; finished_ = false;
    }
    // Outside the Game domain: frees the inbox's GC handles through the service and forgets the run.
    bool ReleaseHandles(const CabbirdIl2CppServiceV2* service) noexcept {
        const bool released = inbox_.Release(service);
        Clear();
        return released;
    }
    bool HasHandles() const noexcept { return inbox_.Active(); }

    bool Active() const noexcept { return active_; }
    bool Finished() const noexcept { return finished_; }
    Kind GetKind() const noexcept { return kind_; }
    Action GetAction() const noexcept { return action_; }
    int Total() const noexcept { return static_cast<int>(guids_.size()); }
    int Done() const noexcept { return done_; }
    int Skipped() const noexcept { return skipped_; }
    std::int32_t Code() const noexcept { return code_; }

private:
    enum class State { Pausing, Waiting, Confirming, Crediting };
    void Step(Runtime& r, std::uint64_t now, std::uint64_t timeout, const Pace& pace, const Allowed& allowed) {
        if (inventory::Owner(r) != owner_) { Finish(r, kAccountChanged); return; }
        auto* manager = Manager(r, kind_);
        if (!manager) { Finish(r, kUnavailable); return; }
        if (state_ == State::Waiting) {
            const auto reply = inbox_.Poll(r);
            if (!reply) {
                if (now >= deadline_) {
                    if (SmeltLike(action_)) done_ += static_cast<int>(flight_.size() - Remaining(r, manager));
                    Finish(r, kNoReply);
                }
                return;
            }
            inbox_.Reset(r);
            if (reply->code == 0 && SmeltLike(action_)) {
                state_ = State::Confirming; deadline_ = now + timeout;
            } else if (reply->code == 0) {
                Settle(r, now, pace);
            } else if (reply->code == kTooFrequent && busy_ < 3) {
                // Keep the same flight and wait longer; it is checked again before it is resent.
                ++busy_;
                state_ = State::Pausing;
                resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0) * (2ULL << busy_);
            } else {
                Finish(r, reply->code);
            }
            return;
        }
        if (state_ == State::Confirming) {
            // getAccessory / getsoulessenceItem return null once the bag update removed the item.
            const auto remaining = Remaining(r, manager);
            if (remaining == 0) {
                // A piggy smelt waits for the returned particle to be credited before the next item,
                // so each cap check sees an up-to-date balance even when the credit lags the removal.
                if (action_ == Action::SmeltPiggy) { state_ = State::Crediting; deadline_ = now + timeout; return; }
                Settle(r, now, pace);
            }
            else if (now >= deadline_) { done_ += static_cast<int>(flight_.size() - remaining); Finish(r, kUnconfirmed); }
            return;
        }
        if (state_ == State::Crediting) {
            const auto current = Currency(r, MyPlayer(r), piggyParticle_);
            if (current != piggyBefore_ || now >= deadline_) Settle(r, now, pace);
            return;
        }
        if (now < resume_) return;
        const auto check = [&](std::int32_t guid) {
            auto* item = Find(r, manager, kind_, guid);
            return item && allowed(r, item);
        };
        if (!flight_.empty()) {
            // A flight held back by "too frequent": the player may have changed it meanwhile.
            std::vector<std::int32_t> kept;
            for (const auto guid : flight_) {
                if (check(guid)) kept.push_back(guid);
                else ++skipped_;
            }
            flight_ = std::move(kept);
            if (flight_.empty()) busy_ = 0;
        }
        if (flight_.empty()) {
            const auto batch = SmeltLike(action_) ? std::max<std::size_t>(1, pace.batch) : 1;
            while (next_ < guids_.size() && flight_.size() < batch) {
                const auto guid = guids_[next_];
                if (check(guid)) flight_.push_back(guid);
                else ++skipped_;
                ++next_;
            }
            if (flight_.empty()) { Finish(r, 0); return; }
        }
        Send(r, manager, now, timeout);
    }
    std::size_t Remaining(Runtime& r, Object* manager) const {
        std::size_t remaining{};
        for (const auto guid : flight_) remaining += Find(r, manager, kind_, guid) ? 1 : 0;
        return remaining;
    }
    void Settle(Runtime& r, std::uint64_t now, const Pace& pace) {
        done_ += static_cast<int>(flight_.size());
        flight_.clear(); busy_ = 0;
        if (next_ >= guids_.size()) { Finish(r, 0); return; }   // nothing left to wait for
        state_ = State::Pausing;
        resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0);
    }
    void Finish(Runtime& r, std::int32_t code) noexcept {
        inbox_.Reset(r);
        flight_.clear();
        code_ = code; active_ = false; finished_ = true; state_ = State::Pausing;
    }
    void Send(Runtime& r, Object* manager, std::uint64_t now, std::uint64_t timeout) {
        try {
            // Install the inbox before invoking: the game may answer synchronously.
            inbox_.Create(r);
            state_ = State::Waiting; deadline_ = now + timeout;
            // Remember the particle balance so the post-smelt credit wait can see it change.
            if (action_ == Action::SmeltPiggy) piggyBefore_ = Currency(r, MyPlayer(r), piggyParticle_);
            auto* callback = inbox_.Callback(r);
            if (!SmeltLike(action_)) {
                bool lock = action_ == Action::Lock;
                if (kind_ == Kind::Accessory) {
                    auto guid = flight_.front();
                    inventory::Call(r, manager, "req_setLockAccessory", "System.Void",
                        {"System.Int32", "System.Boolean", kCallback}, {&guid, &lock, callback});
                } else {
                    auto guid = static_cast<std::uint32_t>(flight_.front());
                    inventory::Call(r, manager, "req_lockSoulEssence", "System.Void",
                        {"System.UInt32", "System.Boolean", kCallback}, {&guid, &lock, callback});
                }
            } else if (kind_ == Kind::Accessory) {
                // The first argument names a home building in the protocol, but the game never
                // writes it into the request; its own smelt page passes 1.
                std::int32_t building = 1;
                inventory::Call(r, manager, "req_CSProtoAccessorySmeltOrnament", "System.Void",
                    {"System.Int32", "System.UInt32[]", kCallback}, {&building, UIntArray(r, flight_), callback});
            } else {
                inventory::Call(r, manager, "req_decomposeSoulEssence", "System.Void",
                    {"System.UInt32[]", kCallback}, {UIntArray(r, flight_), callback});
            }
        } catch (...) { Finish(r, kSendFailed); throw; }
    }

    ReplyInbox inbox_;
    Kind kind_{Kind::Accessory};
    Action action_{Action::Lock};
    std::uint32_t owner_{};
    std::vector<std::int32_t> guids_, flight_;
    std::size_t next_{};
    int done_{}, skipped_{}, busy_{};
    int piggyParticle_{};
    long long piggyBefore_{};
    std::int32_t code_{};
    std::uint64_t resume_{}, deadline_{}, failingSince_{};
    State state_{State::Pausing};
    bool active_{}, finished_{};
};

// Raises green accessories one level at a time with req_upgradeAccessory(guid, 1, cb). Each step
// re-reads the item, checks the whitelist and balances, snapshots the five essences, sends, waits
// for errorCode 0 and then for the level to rise by one, and reconciles the essence change against
// the offline cost row. A non-whitelisted essence dropping is fatal and latches (the window then
// refuses to start another run until the plugin reloads). One request is in flight at a time; a
// timeout stops the run without resending, because a drained request may still have cost items.
class UpgradeRunner final {
public:
    // planSteps is the step count of the Render-side preview this run executes (M3/M6/L2): it is the
    // progress total, so blocked steps count toward it and the Game thread never recomputes it.
    void Begin(Runtime& r, std::uint32_t owner, std::vector<std::int32_t> guids,
               const equiphelper::Costs* costs, const equiphelper::EnhanceSettings& settings, int planSteps) {
        Reset(r);
        owner_ = owner; guids_ = std::move(guids); costs_ = costs; settings_ = settings;
        allowed_ = equiphelper::AllowedBottles(settings.target);
        internalTarget_ = equiphelper::InternalTarget(settings.target);
        cursor_ = 0; done_ = 0; skipped_ = 0; code_ = 0; busy_ = 0; pendingCode_ = 0;
        resume_ = 0; deadline_ = 0; failingSince_ = 0;
        fatal_ = false; fatalGuid_ = 0; fatalConfig_ = 0; fatalEssence_ = 0; fatalAmount_ = 0;
        state_ = State::Picking; active_ = true; finished_ = false;
        total_ = planSteps;
    }
    void Tick(Runtime& r, std::uint64_t now, const Pace& pace) {
        if (!active_) return;
        const auto timeout = static_cast<std::uint64_t>(pace.timeout * 1000.0);
        try {
            Step(r, now, timeout, pace);
            failingSince_ = 0;
        } catch (...) {
            if (active_) {
                if (failingSince_ == 0) failingSince_ = now;
                else if (now - failingSince_ >= timeout) Finish(r, kUnavailable);
            }
            throw;
        }
    }
    // A cancel after a request was already sent (Waiting/Leveling/Settling) keeps the run alive for
    // one more timeout window and only watches for a protected-essence loss (H2); a cancel while
    // still picking ends at once. An observation already running is left to finish on its own.
    void Cancel(Runtime& r, std::uint64_t now, std::uint64_t timeout) noexcept {
        if (!active_) return;
        if (state_ == State::Observing) return;
        if (state_ == State::Picking) { Finish(r, kCancelled); return; }
        BeginObserve(r, now, timeout, kCancelled);
    }
    void Reset(Runtime& r) noexcept { inbox_.Reset(r); Clear(); }
    void Clear() noexcept {
        guids_.clear(); costs_ = nullptr; cursor_ = 0;
        done_ = 0; skipped_ = 0; total_ = 0; busy_ = 0; code_ = 0; pendingCode_ = 0;
        resume_ = 0; deadline_ = 0; failingSince_ = 0; owner_ = 0;
        fromLevel_ = 0; config_ = 0; row_.clear(); before_ = {}; noReplyProbe_ = {};
        state_ = State::Picking; active_ = false; finished_ = false;
        // fatal_ and its details are deliberately kept so the window can latch until reload.
    }
    bool ReleaseHandles(const CabbirdIl2CppServiceV2* service) noexcept {
        const bool released = inbox_.Release(service);
        Clear();
        return released;
    }
    bool HasHandles() const noexcept { return inbox_.Active(); }

    bool Active() const noexcept { return active_; }
    bool Finished() const noexcept { return finished_; }
    // Consumes the finished flag so a run is settled exactly once however it ended (normal finish,
    // a Picking-phase cancel or a Tick exception), mirroring CraftRunner::TakeFinished().
    bool TakeFinished() noexcept { const bool f = finished_; finished_ = false; return f; }
    int Total() const noexcept { return total_; }
    int Done() const noexcept { return done_; }
    int Skipped() const noexcept { return skipped_; }
    std::int32_t Code() const noexcept { return code_; }
    // The battle probes read when the reply window lapsed; meaningful only when Code() == kNoReply.
    const BattleProbe& NoReplyProbe() const noexcept { return noReplyProbe_; }
    bool Fatal() const noexcept { return fatal_; }
    std::int32_t FatalGuid() const noexcept { return fatalGuid_; }
    int FatalConfig() const noexcept { return fatalConfig_; }
    int FatalEssence() const noexcept { return fatalEssence_; }
    long long FatalAmount() const noexcept { return fatalAmount_; }

private:
    // Picking: choosing the next guid and step. Waiting: a request is out. Leveling: waiting for the
    // level to rise by one. Settling: level rose, waiting for the whitelisted essence to be deducted
    // before judging (H2, avoids a two-message race). Observing: a sent request ended by timeout,
    // error, level-unconfirmed or cancel, and the bag is watched one more timeout window for a
    // protected-essence loss before the run truly ends (H2).
    enum class State { Picking, Waiting, Leveling, Settling, Observing };

    static int Level(Runtime& r, Object* object) { return r.Read<std::int32_t>(object, "level", "System.Int32"); }
    static int Config(Runtime& r, Object* object) { return r.Read<std::int32_t>(object, "accessoryId", "System.Int32"); }
    static bool Worn(Runtime& r, Object* object) { return r.Read<std::uint64_t>(object, "wearHero", "System.UInt64") != 0; }
    static bool Locked(Runtime& r, Object* object) { return r.Read<bool>(object, "bLock", "System.Boolean"); }

    std::array<long long, equiphelper::kEssenceCount> Snapshot(Runtime& r, Object* bag) {
        std::array<long long, equiphelper::kEssenceCount> out{};
        for (int i = 0; i < equiphelper::kEssenceCount; ++i)
            out[static_cast<std::size_t>(i)] = ItemCount(r, bag, equiphelper::kEssenceFirst + i);
        return out;
    }
    bool Precheck(Runtime& r, Object* mine, Object* bag, const equiphelper::CostRow& row) {
        for (const auto& ci : row) {
            const int type = ci[0], id = ci[1];
            const long long need = ci[2];
            if (type == 3 && equiphelper::IsEssence(id)) {
                if (ItemCount(r, bag, id) - need < equiphelper::EssenceReserveFor(settings_, id)) return false;
            } else if (type == 3) {
                if (ItemCount(r, bag, id) < need) return false;
            } else if (type == 10 && equiphelper::IsParticle(id)) {
                if (Currency(r, mine, id) - need < settings_.particleFloor[static_cast<std::size_t>(id - equiphelper::kParticleFirst)]) return false;
            } else if (type == 10 && id == equiphelper::kUniCurrency) {
                if (Currency(r, mine, id) - need < settings_.uniReserve) return false;
            }
        }
        return true;
    }

    void Step(Runtime& r, std::uint64_t now, std::uint64_t timeout, const Pace& pace) {
        if (inventory::Owner(r) != owner_) { Finish(r, kAccountChanged); return; }
        auto* manager = Manager(r, Kind::Accessory);
        if (!manager) { Finish(r, kUnavailable); return; }

        if (state_ == State::Waiting) {
            const auto reply = inbox_.Poll(r);
            if (!reply) {
                if (now >= deadline_) {
                    // Read the battle probes at the moment the reply window lapses, not when the
                    // observation window later ends, so the diagnostic reflects the refusal itself.
                    noReplyProbe_ = ProbeBattle(r);
                    BeginObserve(r, now, timeout, kNoReply);
                }
                return;
            }
            inbox_.Reset(r);
            if (reply->code == 0) { state_ = State::Leveling; deadline_ = now + timeout; }
            else if (reply->code == kTooFrequent && busy_ < 3) {
                ++busy_; state_ = State::Picking;
                resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0) * (2ULL << busy_);
            } else BeginObserve(r, now, timeout, reply->code);
            return;
        }
        if (state_ == State::Leveling) {
            auto* object = Find(r, manager, Kind::Accessory, guids_[cursor_]);
            const int level = object ? Level(r, object) : -1;
            // The level rose; wait for the whitelisted essence deduction before judging (H2).
            if (level == fromLevel_ + 1) { state_ = State::Settling; deadline_ = now + timeout; return; }
            if (now >= deadline_) BeginObserve(r, now, timeout, kLevelUnconfirmed);
            return;
        }
        if (state_ == State::Settling) {
            auto* bag = Bag(r);
            if (!bag) { if (now >= deadline_) Finish(r, kUnavailable); return; }
            const auto after = Snapshot(r, bag);
            if (FatalDrop(after)) { LatchFatal(after); Finish(r, kFatalEssence); return; }
            // Judge only once the whitelisted essences the row spends have actually left the bag, or
            // the window elapsed (a genuine shortfall then reads as a Mismatch, as before).
            if (WhitelistArrived(after) || now >= deadline_) Reconcile(r, now, pace, after);
            return;
        }
        if (state_ == State::Observing) {
            auto* bag = Bag(r);
            if (bag) {
                const auto after = Snapshot(r, bag);
                if (FatalDrop(after)) { LatchFatal(after); Finish(r, kFatalEssence); return; }
            }
            if (now >= deadline_) Finish(r, pendingCode_);
            return;
        }
        // Picking.
        if (now < resume_) return;
        auto* mine = MyPlayer(r);
        auto* bag = Bag(r);
        if (!mine || !bag) { Finish(r, kUnavailable); return; }
        std::size_t scanned = 0;
        while (cursor_ < guids_.size()) {
            if (++scanned > kPickBudget) return;   // resume this pick on the next frame (M6)
            auto* object = Find(r, manager, Kind::Accessory, guids_[cursor_]);
            if (!object) { ++cursor_; ++skipped_; busy_ = 0; continue; }
            config_ = Config(r, object);
            const auto* cost = costs_ ? costs_->Find(config_) : nullptr;
            if (!cost || cost->rarity < 0 || cost->rarity > 1 || Worn(r, object) || Locked(r, object)) { ++cursor_; ++skipped_; busy_ = 0; continue; }
            const int level = Level(r, object);
            if (level >= internalTarget_) { ++cursor_; busy_ = 0; continue; }  // already done, not a skip
            if (level < 0 || level >= static_cast<int>(cost->cost.size())) { ++cursor_; ++skipped_; busy_ = 0; continue; }
            const auto& row = cost->cost[static_cast<std::size_t>(level)];
            if (!equiphelper::StepAllowed(row, allowed_) || !Precheck(r, mine, bag, row)) {
                // This item stops here; move to the next one.
                ++cursor_; ++skipped_; busy_ = 0; continue;
            }
            // While the player is in combat the game does not enhance: the request gets no reply
            // and nothing is spent. Checked only once a request is really about to go
            // out, so a run with nothing left to send still ends as a plain success. A skip, not a
            // failure: the next interval re-judges once combat ends. cursor_ stays on this item and
            // it is not counted as skipped.
            if (InBattle(r)) { Finish(r, kInBattle); return; }
            fromLevel_ = level;
            row_ = row;
            before_ = Snapshot(r, bag);
            Send(r, manager, now, timeout);
            return;
        }
        Finish(r, 0);
    }
    // Begins the post-request observation window (H2): the request may still be processed server
    // side, so the bag is watched for a protected-essence loss before the run ends with `code`.
    void BeginObserve(Runtime& r, std::uint64_t now, std::uint64_t timeout, std::int32_t code) noexcept {
        inbox_.Reset(r);
        pendingCode_ = code;
        deadline_ = now + timeout;
        state_ = State::Observing;
    }
    // True when any non-whitelisted essence dropped between the pre-request snapshot and `after`.
    bool FatalDrop(const std::array<long long, equiphelper::kEssenceCount>& after) const {
        for (int i = 0; i < equiphelper::kEssenceCount; ++i)
            if (!allowed_.ok[static_cast<std::size_t>(i)] &&
                before_[static_cast<std::size_t>(i)] - after[static_cast<std::size_t>(i)] > 0) return true;
        return false;
    }
    // Records the first non-whitelisted essence that dropped for the banner and latches fatal.
    void LatchFatal(const std::array<long long, equiphelper::kEssenceCount>& after) noexcept {
        for (int i = 0; i < equiphelper::kEssenceCount; ++i) {
            const long long drop = before_[static_cast<std::size_t>(i)] - after[static_cast<std::size_t>(i)];
            if (!allowed_.ok[static_cast<std::size_t>(i)] && drop > 0) {
                fatalEssence_ = equiphelper::kEssenceFirst + i; fatalAmount_ = drop; break;
            }
        }
        fatal_ = true; fatalGuid_ = guids_[cursor_]; fatalConfig_ = config_;
    }
    // True once every whitelisted essence the sent row spends has dropped by at least its table
    // amount, so the deduction message has arrived and reconciliation will not misfire (H2).
    bool WhitelistArrived(const std::array<long long, equiphelper::kEssenceCount>& after) const {
        std::array<long long, equiphelper::kEssenceCount> expect{};
        for (const auto& ci : row_)
            if (ci[0] == 3 && equiphelper::IsEssence(ci[1])) expect[static_cast<std::size_t>(ci[1] - equiphelper::kEssenceFirst)] += ci[2];
        for (int i = 0; i < equiphelper::kEssenceCount; ++i)
            if (allowed_.ok[static_cast<std::size_t>(i)] && expect[static_cast<std::size_t>(i)] > 0 &&
                before_[static_cast<std::size_t>(i)] - after[static_cast<std::size_t>(i)] < expect[static_cast<std::size_t>(i)]) return false;
        return true;
    }
    void Reconcile(Runtime& r, std::uint64_t now, const Pace& pace,
                   const std::array<long long, equiphelper::kEssenceCount>& after) {
        const auto result = equiphelper::Verify(before_, after, row_, allowed_);
        if (result == equiphelper::VerifyResult::Fatal) { LatchFatal(after); Finish(r, kFatalEssence); return; }
        if (result == equiphelper::VerifyResult::Mismatch) { Finish(r, kReconcileMismatch); return; }
        ++done_; busy_ = 0;
        state_ = State::Picking;
        resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0);
        // cursor_ stays: the next pick re-reads the level (now +1) and continues the same item.
    }
    void Send(Runtime& r, Object* manager, std::uint64_t now, std::uint64_t timeout) {
        try {
            inbox_.Create(r);
            state_ = State::Waiting; deadline_ = now + timeout;
            auto* callback = inbox_.Callback(r);
            auto guid = static_cast<std::uint32_t>(guids_[cursor_]);
            std::int32_t autoCount = 1;
            inventory::Call(r, manager, "req_upgradeAccessory", "System.Void",
                {"System.UInt32", "System.Int32", kCallback}, {&guid, &autoCount, callback});
        } catch (...) { Finish(r, kSendFailed); throw; }
    }
    void Finish(Runtime& r, std::int32_t code) noexcept {
        inbox_.Reset(r);
        code_ = code; active_ = false; finished_ = true; state_ = State::Picking;
    }

    ReplyInbox inbox_;
    BattleProbe noReplyProbe_{};
    const equiphelper::Costs* costs_{};
    equiphelper::EnhanceSettings settings_;
    equiphelper::Bottles allowed_{};
    int internalTarget_{};
    std::uint32_t owner_{};
    std::vector<std::int32_t> guids_;
    std::size_t cursor_{};
    int fromLevel_{}, config_{};
    equiphelper::CostRow row_;
    std::array<long long, equiphelper::kEssenceCount> before_{};
    int total_{}, done_{}, skipped_{}, busy_{};
    std::int32_t code_{}, pendingCode_{};
    std::uint64_t resume_{}, deadline_{}, failingSince_{};
    State state_{State::Picking};
    bool active_{}, finished_{};
    bool fatal_{};
    std::int32_t fatalGuid_{};
    int fatalConfig_{}, fatalEssence_{};
    long long fatalAmount_{};
};

// Timings for the craft runner, all adjustable settings (never written here).
struct CraftPace {
    std::function<void()> beforeSend;
    double order{5.0};    // seconds to see the materials deducted after an order is sent
    double finish{60.0};  // seconds to see the finished item arrive in the bag
    double delay{1.0};    // seconds between two pieces
};

// Makes the planned green pieces one at a time through ReqSimpleProductStart. Per piece: it rechecks
// the recipe is unlocked and the quick-production queue is idle and the materials/essence still
// hold, snapshots the recipe materials and the accessory guids, sends the order (no reward
// callback), confirms the order by an exact material deduction within `order` seconds, then waits
// for a new level-0 accessory of the expected id to arrive within `finish` seconds. A timeout stops
// the run without resending; a deduction that does not match the recipe stops it as a mismatch. The
// runner holds no GC handles (the order callback is null), so cleanup never has to release any.
class CraftRunner final {
public:
    void Begin(Runtime& r, std::uint32_t owner, std::vector<equiphelper::CraftStep> steps,
               const equiphelper::Costs* costs, const equiphelper::EnhanceSettings& enh,
               const equiphelper::CraftSettings& craft) {
        static_cast<void>(r);
        Clear();
        owner_ = owner; steps_ = std::move(steps); costs_ = costs; enh_ = enh; craft_ = craft;
        total_ = static_cast<int>(steps_.size());
        state_ = State::Picking; active_ = true; finished_ = false;
    }
    void Tick(Runtime& r, std::uint64_t now, const CraftPace& pace) {
        if (!active_) return;
        const auto finishTimeout = static_cast<std::uint64_t>(pace.finish * 1000.0);
        try {
            Step(r, now, pace);
            failingSince_ = 0;
        } catch (...) {
            if (active_) {
                if (failingSince_ == 0) failingSince_ = now;
                else if (now - failingSince_ >= finishTimeout) Finish(kProductUnavailable);
            }
            throw;
        }
    }
    // A cancel ends the run between pieces. A sent order may still finish server-side later (the item
    // arrives on its own); the runner does not resend and does not cancel the order (forbidden).
    void Cancel(Runtime&) noexcept { if (active_) Finish(kCancelled); }
    void Reset(Runtime&) noexcept { Clear(); }
    void Clear() noexcept {
        steps_.clear(); costs_ = nullptr; cursor_ = 0;
        done_ = 0; skipped_ = 0; total_ = 0; code_ = 0; owner_ = 0;
        resume_ = 0; deadline_ = 0; nextPoll_ = 0; failingSince_ = 0;
        matBefore_.clear(); guidsBefore_.clear(); locked_.clear(); unlocked_.clear(); cur_ = nullptr; curAccessory_ = 0;
        state_ = State::Picking; active_ = false; finished_ = false;
    }
    bool ReleaseHandles(const CabbirdIl2CppServiceV2*) noexcept { Clear(); return true; }
    bool HasHandles() const noexcept { return false; }

    bool Active() const noexcept { return active_; }
    bool Finished() const noexcept { return finished_; }
    // consumes the finished flag so the outer Tick can run the craft wrap-up exactly once, even
    // when a throw out of Tick (rethrown after Finish) skipped the in-loop settlement.
    bool TakeFinished() noexcept { const bool f = finished_; finished_ = false; return f; }
    int Total() const noexcept { return total_; }
    int Done() const noexcept { return done_; }
    int Skipped() const noexcept { return skipped_; }
    std::int32_t Code() const noexcept { return code_; }
    bool OrderPending() const noexcept {
        return active_ && (state_ == State::Confirming || state_ == State::Finishing);
    }
    int CurrentProduct() const noexcept { return cur_ ? cur_->productId : 0; }
    int CurrentAccessory() const noexcept { return curAccessory_; }

private:
    enum class State { Picking, Confirming, Finishing, Pausing };
    static constexpr std::uint64_t kPollMs = 500;   // throttle the bag reads while waiting (no per-frame heavy work)

    bool AffordOne(Runtime& r, Object* bag, const equiphelper::CraftRecipe& recipe, const equiphelper::CraftStep& step) {
        for (const auto& ci : recipe.material)
            if (ItemCount(r, bag, ci[1]) - ci[2] < equiphelper::MaterialReserveFor(craft_, ci[1])) return false;
        const auto unit = equiphelper::CraftUnitCost(*costs_, step.accessory, step.particle, equiphelper::InternalTarget(enh_.target));
        for (int i = 0; i < equiphelper::kEssenceCount; ++i) {
            if (unit.essence[static_cast<std::size_t>(i)] <= 0) continue;
            const long long have = ItemCount(r, bag, equiphelper::kEssenceFirst + i);
            if (have - unit.essence[static_cast<std::size_t>(i)] < equiphelper::EssenceReserveFor(enh_, equiphelper::kEssenceFirst + i)) return false;
        }
        return true;
    }

    void Step(Runtime& r, std::uint64_t now, const CraftPace& pace) {
        if (inventory::Owner(r) != owner_) { Finish(kAccountChanged); return; }
        // the product module is only needed to place a new order (Picking). While an order is in
        // flight (Confirming/Finishing) a scene change may briefly take the bag or manager away; the
        // runner waits for them instead of failing, and the phase deadline still bounds the wait.
        auto* bag = Bag(r);
        auto* manager = Manager(r, Kind::Accessory);

        if (state_ == State::Confirming) {
            if (now < nextPoll_ && now < deadline_) return;
            if (!bag) { if (now >= deadline_) Finish(kCraftNoDeduct); return; }   // M4
            nextPoll_ = now + kPollMs;
            bool allMatch = true, anyDrop = false;
            for (const auto& ci : cur_->material) {
                const long long drop = matBefore_[ci[1]] - ItemCount(r, bag, ci[1]);
                if (drop != 0) anyDrop = true;
                if (drop != ci[2]) allMatch = false;
            }
            if (allMatch) { state_ = State::Finishing; deadline_ = now + static_cast<std::uint64_t>(pace.finish * 1000.0); nextPoll_ = now; return; }
            if (now >= deadline_) Finish(anyDrop ? kCraftMismatch : kCraftNoDeduct);
            return;
        }
        if (state_ == State::Finishing) {
            if (now < nextPoll_ && now < deadline_) return;
            if (!bag || !manager) { if (now >= deadline_) Finish(kCraftNoFinish); return; }   // M4
            nextPoll_ = now + kPollMs;
            for (const auto guid : Guids(r, manager, Kind::Accessory)) {
                if (guidsBefore_.contains(guid)) continue;
                auto* object = Find(r, manager, Kind::Accessory, guid);
                if (!object) continue;
                // any newly-appeared level-0 accessory of the expected id counts as this order's
                // product. A delayed earlier order (e.g. one that timed out as kCraftNoFinish) that
                // lands now would be taken as this piece; it is still a fresh blank green the enhance
                // pass will consume, so the only effect is an off-by-one in which order "finished".
                if (r.Read<std::int32_t>(object, "accessoryId", "System.Int32") == curAccessory_ &&
                    r.Read<std::int32_t>(object, "level", "System.Int32") == 0) {
                    ++done_; ++cursor_;
                    state_ = State::Pausing;
                    resume_ = now + static_cast<std::uint64_t>(pace.delay * 1000.0);
                    return;
                }
            }
            if (now >= deadline_) Finish(kCraftNoFinish);
            return;
        }
        // Pausing / Picking.
        if (now < resume_) return;
        // nothing (more) to craft -- e.g. a chain-enhance-only run with no craft steps. Finish
        // before touching the home production module, which such a "only enhance existing blanks" run
        // does not need. PickDoneCode() keeps a zero-step run a plain success (code 0).
        if (cursor_ >= steps_.size()) { Finish(PickDoneCode()); return; }
        auto* module = ProductModule(r);
        if (!module || !bag || !manager) { Finish(kProductUnavailable); return; }
        std::size_t scanned = 0;
        while (cursor_ < steps_.size()) {
            if (++scanned > kPickBudget) return;   // cap per-frame reflective reads; resume next frame
            const auto& step = steps_[cursor_];
            const auto* recipe = costs_ ? costs_->FindCraft(step.productId) : nullptr;
            if (!recipe) { ++cursor_; ++skipped_; continue; }
            // a product already judged locked this run is skipped without re-reading the ~4096-row list.
            if (locked_.contains(step.productId)) { ++cursor_; ++skipped_; continue; }
            // Precheck 1a: the quick-production queue must be idle to take a new order.
            if (!QuickQueueIdle(r, module)) { Finish(kCraftQueueBusy); return; }
            // Precheck 1b: the recipe must be unlocked and listed (unreadable/absent -> treat as locked).
            // a product already judged unlocked this run skips the ~4096-row re-read.
            if (!unlocked_.contains(step.productId)) {
                bool found = false;
                if (!RecipeUnlocked(r, module, step.productId, found) || !found) { locked_.insert(step.productId); ++cursor_; ++skipped_; continue; }
                unlocked_.insert(step.productId);
            }
            // Precheck 1c: materials and the essence to enhance this piece still satisfy the plan.
            if (!AffordOne(r, bag, *recipe, step)) { ++cursor_; ++skipped_; continue; }
            // Do not place a quick-production order while the player is in combat either (same gate
            // as enhance). Checked only once an order is really about to go out, so a run whose remaining
            // recipes are all locked or unaffordable still ends with PickDoneCode(). A skip, not a
            // failure: any pieces already made count as done; cursor_ stays and is not skipped.
            if (InBattle(r)) { Finish(kInBattle); return; }
            matBefore_.clear();
            for (const auto& ci : recipe->material) matBefore_[ci[1]] = ItemCount(r, bag, ci[1]);
            guidsBefore_.clear();
            for (const auto guid : Guids(r, manager, Kind::Accessory)) guidsBefore_.insert(guid);
            cur_ = recipe; curAccessory_ = step.accessory;
            // commit to Confirming (cur_, matBefore_, guidsBefore_, state_, deadline_, nextPoll_ are
            // all set) before the order goes out. If ReqSimpleProductStart throws after the request has
            // reached the server, the state is already Confirming, so the next frames judge the order by
            // its exact material deduction and the deadline stops it; the order is never resent.
            state_ = State::Confirming;
            deadline_ = now + static_cast<std::uint64_t>(pace.order * 1000.0);
            nextPoll_ = now;
            if (pace.beforeSend) pace.beforeSend();
            SendCraft(r, module, step.productId);
            return;
        }
        Finish(PickDoneCode());
    }
    // a run whose every candidate step was skipped (none made, none in flight) ended because the
    // recipes were all locked or unaffordable, not because it succeeded -- report a distinct code so
    // the UI shows the reason. A zero-step run (nothing to craft) is a plain success (code 0): the
    // chained enhance is the real work there, and M2 must not read it as "all skipped".
    std::int32_t PickDoneCode() const noexcept {
        return (total_ > 0 && done_ == 0 && skipped_ == total_) ? kCraftAllSkipped : 0;
    }
    void Finish(std::int32_t code) noexcept {
        code_ = code; active_ = false; finished_ = true; state_ = State::Picking;
    }

    std::vector<equiphelper::CraftStep> steps_;
    const equiphelper::Costs* costs_{};
    equiphelper::EnhanceSettings enh_;
    equiphelper::CraftSettings craft_;
    std::uint32_t owner_{};
    std::size_t cursor_{};
    int done_{}, skipped_{}, total_{}, curAccessory_{};
    std::int32_t code_{};
    const equiphelper::CraftRecipe* cur_{};
    std::map<int, long long> matBefore_;
    std::set<std::int32_t> guidsBefore_;
    std::set<int> locked_;   // product ids judged locked this run, skipped without re-reading the list
    std::set<int> unlocked_; // product ids judged unlocked this run, so the ~4096-row list is read once
    std::uint64_t resume_{}, deadline_{}, nextPoll_{}, failingSince_{};
    State state_{State::Picking};
    bool active_{}, finished_{};
};

} // namespace equiphelper::game

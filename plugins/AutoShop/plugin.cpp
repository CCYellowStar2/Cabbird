// Automatic purchasing from the NPC shops (home coin and Uni shops).
// Catalog: the game's C# configuration tables (shop groups, shops, goods).
// Purchasing: the game's own Lua shop store, exactly as the shop page sends it
// (CSProtoShopBuyItems with one goods line per request). Game objects are only
// touched inside the Game runtime callback; Render reads a locked snapshot.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/sdk/cpp.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Object = native::Object;
using Clock = std::chrono::steady_clock;

// Game currency ids (TDCurrency rows) that select the shop tabs.
constexpr std::int32_t kHomeCoin = 103;  // home shop coin
constexpr std::int32_t kUni = 2;         // Uni
constexpr std::int32_t kCurrencyCost = 10; // TDGoods.costId entry type for currencies
constexpr std::int32_t kNpcShopType = 2;   // TDShopGroup.shopType of NPC shops
constexpr std::int32_t kTreasureShopType = 6;  // TDShopGroup.shopType of 闪亮奇珍 (farm shop group)
constexpr auto kReplyTimeout = std::chrono::seconds(6);
constexpr auto kTick = std::chrono::milliseconds(200);
constexpr auto kBalanceRefresh = std::chrono::seconds(1);
constexpr auto kDrawnRecently = std::chrono::seconds(2);  // window counts as visible
constexpr std::size_t kMaxSelected = 2000;
constexpr std::size_t kMaxTableRows = 100000;
constexpr std::uint32_t kDefaultKeep = 10000;
constexpr std::uint32_t kMaxKeep = 2000000000;

enum Tab : int { Home = 0, Uni = 1, Treasure = 2 };
constexpr std::int32_t Currency(Tab tab) { return tab == Uni ? kUni : kHomeCoin; }

struct Goods final {
    std::int32_t id{}, price{}, currency{}, limit{}, original_price{}, discount_percent{};
    std::string name, limit_label;
};
struct Shop final { std::int32_t id{}; Tab tab{}; std::string name; std::vector<Goods> goods; };

struct Settings final {
    int tab{Home};
    std::vector<std::int32_t> goods;
    std::uint32_t keep_home{kDefaultKeep}, keep_uni{kDefaultKeep};  // currency reserve per tab
    std::array<bool, 3> login_shops{};
    bool BuyOnLogin() const { return std::any_of(login_shops.begin(), login_shops.end(), [](bool enabled) { return enabled; }); }
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, tab, goods, keep_home, keep_uni, login_shops)
Json Schema() {
    return ObjectSchema({{"tab", {{"type", "integer"}, {"minimum", 0}, {"maximum", 2}}},
        {"login_shops", {{"type", "array"}, {"minItems", 3}, {"maxItems", 3}, {"items", {{"type", "boolean"}}}}},
        {"goods", {{"type", "array"}, {"maxItems", kMaxSelected}, {"uniqueItems", true},
            {"items", {{"type", "integer"}, {"minimum", 1}}}}},
        {"keep_home", {{"type", "integer"}, {"minimum", 0}, {"maximum", kMaxKeep}}},
        {"keep_uni", {{"type", "integer"}, {"minimum", 0}, {"maximum", kMaxKeep}}}});
}

struct Job final { std::int32_t shop{}, goods{}, price{}, currency{}, limit{}; Tab tab{}; };

// Game-thread run state.
struct Run final {
    std::deque<Job> jobs;
    std::set<std::int32_t> listed;
    enum class Wait { None, List, Purchase } wait{Wait::None};
    double stock_before{};
    std::optional<double> balance_after;  // expected balance once the in-flight purchase lands
    // Per currency: the balance may sync after the stock, so a confirmed purchase caps it.
    std::map<std::int32_t, double> balance_cap;
    Clock::time_point deadline{};
    Clock::time_point sent_at{}, began_at{};  // log timing only
};

struct Counters final { std::uint32_t purchased{}, pending{}, skipped{}; };

struct Context final {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    CabbirdGenerationHandleV1 window{};
    native::Cache metadata;
    std::atomic<bool> running{}, start{}, stop{}, scan{true};
    std::atomic<Clock::rep> drawn_at{};  // last Draw, steady clock ticks
    std::mutex mutex;  // guards everything below
    Settings settings;
    std::vector<Shop> catalog;
    bool buying{};
    std::array<bool, 3> login_handled{};
    Clock::time_point next_login_check{};
    Counters counters;
    std::array<std::string, 3> currency_names;          // per Tab, from TDCurrencyTable
    std::array<std::optional<double>, 3> balances;      // per Tab, from the Lua player store
    // Game thread only.
    Run run;
    Clock::time_point next_tick{}, next_balance{};
    // A purchase whose reply is pending may still land after a stop; a new run waits until its deadline.
    Clock::time_point settle_until{};
    bool start_deferred_logged{};
    std::string last_diagnostic;

    bool LoginPending(Tab tab) const { return settings.login_shops[tab] && !login_handled[tab]; }
    bool LoginPending() const { return LoginPending(Home) || LoginPending(Uni) || LoginPending(Treasure); }
};

void Log(Context& c, std::string_view detail, CabbirdCoreLogLevelV1 level = CABBIRD_CORE_LOG_LEVEL_V1_WARNING) noexcept {
    try {
        if (c.core && c.core->log)
            c.core->log(c.core->user, level, StringView(std::string("AutoShop: ").append(detail)));
    } catch (...) {}
}
void Info(Context& c, std::string_view detail) noexcept { Log(c, detail, CABBIRD_CORE_LOG_LEVEL_V1_INFO); }
std::string Ms(Clock::duration elapsed) {
    return std::to_string(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()) + " ms";
}
std::string Num(double value) { return std::to_string(static_cast<std::int64_t>(value)); }
void Diagnostic(Context& c, std::string_view detail) noexcept {
    try { if (detail != c.last_diagnostic) { c.last_diagnostic.assign(detail); Log(c, detail); } } catch (...) {}
}

// ---- C# configuration tables --------------------------------------------------------------
class Tables final {
public:
    explicit Tables(native::Runtime& runtime) : r(runtime) {}
    // Keys of a configuration table. TDShopGroupTable.GetAllShopGroupIds returns an empty cached list in
    // the live game, so the ids come from the table's own key enumerator.
    std::vector<std::int32_t> Keys(std::string_view table) {
        bool create = false;
        auto* instance = r.Invoke(r.Method(table, "GetInstance", "@ref", {"System.Boolean"}, true), nullptr, {&create});
        native::Require(instance != nullptr, "Configuration table is not loaded");
        auto* keys = r.Invoke(r.Method(Class(instance), "GetKeysEnumerator", "@value"), instance);
        native::Require(keys != nullptr, "Configuration table key enumerator is unavailable");
        const auto* next = r.Method(Class(keys), "MoveNext", "System.Boolean");
        const auto* current = r.Method(Class(keys), "get_Current", "System.Int32");
        std::vector<std::int32_t> ids;
        while (ids.size() < kMaxTableRows && r.Value<bool>(r.Invoke(next, keys)))
            ids.push_back(r.Value<std::int32_t>(r.Invoke(current, keys)));
        return ids;
    }
    Object* Row(std::string_view table, std::int32_t id) {
        const auto* get = r.Method(table, "GetData", "@value", {"System.Int32", "System.Boolean"}, true);
        bool create = false;
        return r.Invoke(get, nullptr, {&id, &create});
    }
    std::int32_t Int(Object* row, std::string_view getter) { return r.Value<std::int32_t>(r.Invoke(Getter(row, getter, "System.Int32"), row)); }
    bool Bool(Object* row, std::string_view getter) { return r.Value<bool>(r.Invoke(Getter(row, getter, "System.Boolean"), row)); }
    std::vector<std::int32_t> Ints(Object* row, std::string_view getter) { return r.Ints(r.Invoke(Getter(row, getter, "@ref"), row)); }
    std::vector<std::vector<std::int32_t>> Pairs(Object* row, std::string_view getter) {
        std::vector<std::vector<std::int32_t>> result;
        for (auto* inner : r.Items(r.Invoke(Getter(row, getter, "@ref"), row))) result.push_back(r.Ints(inner));
        return result;
    }
    std::string Lang(Object* row, std::string_view getter) {
        auto* lang = r.Invoke(Getter(row, getter, "@ref"), row);
        if (!lang) return {};
        auto* value = r.Invoke(r.Method(r.Api().v1.il2cpp_object_get_class(lang), "get_value", "System.String"), lang);
        return value ? r.View().ReadString(value).value_or(std::string{}) : std::string{};
    }
private:
    native::ClassInfo* Class(Object* object) { return r.Api().v1.il2cpp_object_get_class(object); }
    const native::MethodInfo* Getter(Object* row, std::string_view name, std::string_view result) {
        native::Require(row != nullptr, "Configuration row is missing");
        return r.Method(r.Api().v1.il2cpp_object_get_class(row), name, result);
    }
    native::Runtime& r;
};

// Row counts at each filter stage, logged after every scan.
struct CatalogStats final { std::size_t groups{}, npc_groups{}, shops{}, goods{}, kept{}; };

std::vector<Shop> LoadCatalog(native::Runtime& runtime, CatalogStats& stats) {
    Tables t(runtime);
    std::vector<Shop> shops;
    std::set<std::int32_t> seen_shops;
    const auto group_ids = t.Keys("Azur.Gameplay.Table.TDShopGroupTable");
    stats.groups = group_ids.size();
    for (const auto group_id : group_ids) {
        auto* group = t.Row("Azur.Gameplay.Table.TDShopGroupTable", group_id);
        const auto shop_type = t.Int(group, "get_shopType");
        if (t.Bool(group, "get_isMall") || (shop_type != kNpcShopType && shop_type != kTreasureShopType)) continue;
        ++stats.npc_groups;
        for (const auto shop_id : t.Ints(group, "get_shopList")) {
            if (!seen_shops.insert(shop_id).second) continue;
            ++stats.shops;
            auto* shop = t.Row("Azur.Gameplay.Table.TDShopTable", shop_id);
            if (!shop) continue;  // dangling id in the group's shop list
            const auto name = t.Lang(shop, "get_shopName");
            Shop home{shop_id, Home, name, {}}, uni{shop_id, Uni, name, {}}, treasure{shop_id, Treasure, name, {}};
            std::set<std::int32_t> seen_goods;
            for (const auto goods_id : t.Ints(shop, "get_goodsList")) {
                if (!seen_goods.insert(goods_id).second) continue;
                auto* goods = t.Row("Azur.Gameplay.Table.TDGoodsTable", goods_id);
                ++stats.goods;
                if (!goods || t.Bool(goods, "get_isDelete")) continue;
                const auto cost = t.Pairs(goods, "get_costId");
                // Only a single plain currency cost is purchasable here; item exchanges are excluded.
                if (cost.size() != 1 || cost[0].size() != 3 || cost[0][0] != kCurrencyCost || cost[0][2] < 0) continue;
                const auto limit = t.Int(goods, "get_goodsNum");
                if (limit <= 0) continue;
                Goods entry{goods_id, cost[0][2], cost[0][1], limit, 0, 0, t.Lang(goods, "get_goodsName"), {}};
                const auto original_price = t.Int(goods, "get_specialPrice");
                if (original_price > entry.price && original_price > 0) {
                    entry.original_price = original_price;
                    entry.discount_percent = std::clamp(
                        static_cast<std::int32_t>(std::lround((original_price - entry.price) * 100.0 / original_price)), 0, 100);
                }
                entry.limit_label = t.Lang(goods, "get_limitTxt");
                if (const auto placeholder = entry.limit_label.find("{0}"); placeholder != std::string::npos)
                    entry.limit_label.replace(placeholder, 3, std::to_string(limit));
                if (entry.currency == kHomeCoin) {
                    if (shop_type == kTreasureShopType) treasure.goods.push_back(std::move(entry));
                    else home.goods.push_back(std::move(entry));
                    ++stats.kept;
                } else if (entry.currency == kUni && shop_type == kNpcShopType) {
                    uni.goods.push_back(std::move(entry)); ++stats.kept;
                }
            }
            if (!home.goods.empty()) shops.push_back(std::move(home));
            if (!uni.goods.empty()) shops.push_back(std::move(uni));
            if (!treasure.goods.empty()) shops.push_back(std::move(treasure));
        }
    }
    return shops;
}

// ---- Lua shop store -----------------------------------------------------------------------
class Store final {
public:
    explicit Store(xlua::Values& values) : v(values) {
        auto* stores = v.Get(v.GetGlobal("L_StoreManager"), "_stores");
        shop_ = v.Get(stores, "L_ShopStore");
        player_ = v.Get(stores, "L_PlayerStore");
        native::Require(v.IsTable(shop_) && v.IsTable(player_), "Game shop or player store is unavailable");
    }
    bool Cached(std::int32_t shop) { return v.Get(v.Path(shop_, {"data", "shopList"}), v.Box<std::int32_t>(shop)) != nullptr; }
    void List(std::int32_t shop) { v.CallMethod(shop_, "req_listShopItems", {v.Box<std::int32_t>(shop)}); }
    double Stock(std::int32_t shop, std::int32_t goods) {
        return First(v.CallMethod(shop_, "getStock", {v.Box<std::int32_t>(shop), v.Box<std::int32_t>(goods)}));
    }
    double Balance(std::int32_t currency, bool require_ready = false) {
        const auto result = v.CallMethod(player_, "getCurrencyNum", {v.Box<std::int32_t>(currency)});
        if (require_ready)
            native::Require(!result.empty() && result.front(), "Waiting for player currency");
        return First(result);
    }
    void Purchase(std::int32_t shop, std::int32_t goods, std::int32_t times) {
        auto* line = v.NewTable();
        v.Set(line, "goods_id", v.Box<std::int32_t>(goods));
        v.Set(line, "slot_id", v.Box<std::int32_t>(goods));  // the shop slot id is the goods id
        v.Set(line, "times", v.Box<std::int32_t>(times));
        auto* items = v.NewTable();
        v.Set(items, v.Box<std::int32_t>(1), line);
        auto* param = v.NewTable();
        v.Set(param, "shop_id", v.Box<std::int32_t>(shop));
        v.Set(param, "items", items);
        v.Set(param, "sign", v.Box<std::int32_t>(0));
        v.CallMethod(shop_, "req_purchaseShopItem", {param});
    }
private:
    double First(const std::vector<Object*>& values) {
        const double value = values.empty() || !values.front() ? 0.0 : v.Number(values.front());
        native::Require(std::isfinite(value), "Game returned a non-finite number");
        return value;
    }
    xlua::Values& v;
    Object* shop_{};
    Object* player_{};
};

void Resolve(Context& c, bool purchased) {
    std::scoped_lock lock(c.mutex);
    if (purchased) ++c.counters.purchased; else ++c.counters.skipped;
    if (c.counters.pending) --c.counters.pending;
}
bool Visible(const Context& c, Clock::time_point now) {
    return now - Clock::time_point(Clock::duration(c.drawn_at.load())) < kDrawnRecently;
}
void Skip(Context& c, const Job& job, std::string_view reason) {
    Log(c, "skipped goods " + std::to_string(job.goods) + " in shop " + std::to_string(job.shop) + ": " + std::string(reason),
        CABBIRD_CORE_LOG_LEVEL_V1_INFO);
    Resolve(c, false);
}
void LowerCap(Run& run, std::int32_t currency) {
    if (!run.balance_after) return;
    const auto [cap, inserted] = run.balance_cap.try_emplace(currency, *run.balance_after);
    if (!inserted) cap->second = std::min(cap->second, *run.balance_after);
}
void Finish(Context& c, std::string_view reason) {
    const auto began = c.run.began_at;
    c.run = {};
    Counters counters;
    {
        std::scoped_lock lock(c.mutex);
        if (!c.buying) return;  // idle failures and plugin Stop end no run
        counters = c.counters;
        c.buying = false;
        c.counters.pending = 0;
    }
    Info(c, "run ended (" + std::string(reason) + "): purchased " + std::to_string(counters.purchased) + " skipped " +
        std::to_string(counters.skipped) + " unprocessed " + std::to_string(counters.pending) + " in " + Ms(Clock::now() - began));
}

bool LoginCheckDue(const Context& c, Clock::time_point now) {
    return c.settings.BuyOnLogin() && !c.buying && !c.start.load() && now >= c.settle_until &&
        now >= c.next_login_check;
}

enum class PlayerState { Unknown, Offline, Ready };

PlayerState ReadPlayerState(xlua::Values& values) {
    auto* stores = values.Get(values.GetGlobal("L_StoreManager"), "_stores");
    if (!values.IsTable(stores)) return PlayerState::Unknown;
    auto* player = values.Get(stores, "L_PlayerStore");
    if (!player) return PlayerState::Offline;
    const auto info = values.CallMethod(player, "getPlayerBaseInfo");
    if (info.empty() || !info.front()) return PlayerState::Offline;
    if (!values.IsTable(info.front()) || !values.Get(info.front(), "home_lv")) return PlayerState::Unknown;
    return PlayerState::Ready;
}

bool ShouldStartOnLogin(Context& c, PlayerState state) {
    std::scoped_lock lock(c.mutex);
    // Missing scene objects, a Lua error or a shop refresh alone never rearm purchases.
    if (state == PlayerState::Offline) c.login_handled.fill(false);
    if (state != PlayerState::Ready) return false;
    if (c.settings.goods.empty()) c.login_handled.fill(true);
    return c.LoginPending() && !c.catalog.empty();
}

void BeginRun(Context& c, bool automatic = false) {
    std::vector<Job> jobs;
    {
        std::scoped_lock lock(c.mutex);
        // Render may have disabled automation or requested a manual start during the game reads.
        if (automatic && (!c.LoginPending() || c.start.load())) return;
        const std::set<std::int32_t> selected(c.settings.goods.begin(), c.settings.goods.end());
        for (const auto& shop : c.catalog) {
            if (automatic && !c.LoginPending(shop.tab)) continue;
            for (const auto& goods : shop.goods)
                if (selected.contains(goods.id))
                    jobs.push_back({shop.id, goods.id, goods.price, goods.currency, goods.limit, shop.tab});
        }
        c.login_handled.fill(true);
        c.counters = {0, static_cast<std::uint32_t>(jobs.size()), 0};
        c.buying = !jobs.empty();
    }
    c.run = {};
    c.run.jobs.assign(jobs.begin(), jobs.end());
    if (!jobs.empty()) c.run.began_at = Clock::now();
    std::uint32_t keep_home{}, keep_uni{};
    { std::scoped_lock lock(c.mutex); keep_home = c.settings.keep_home; keep_uni = c.settings.keep_uni; }
    Info(c, "run started: jobs " + std::to_string(jobs.size()) + " keep_home " + std::to_string(keep_home) + " keep_uni " +
        std::to_string(keep_uni));
}

// One step of the purchase loop; at most one request is in flight.
void Step(Context& c, Store& store, Clock::time_point now) {
    auto& run = c.run;
    if (run.wait == Run::Wait::Purchase) {
        const auto& job = run.jobs.front();
        if (const double after = store.Stock(job.shop, job.goods); after < run.stock_before) {
            Info(c, "purchased goods " + std::to_string(job.goods) + " in shop " + std::to_string(job.shop) + ": stock " +
                Num(run.stock_before) + " -> " + Num(after) + " after " + Ms(now - run.sent_at));
            LowerCap(run, job.currency);
            c.settle_until = {};
            run.wait = Run::Wait::None; run.jobs.pop_front(); Resolve(c, true);
            return;
        }
        if (now < run.deadline) return;
        LowerCap(run, job.currency);  // the request may still land later
        const auto skipped = job;
        run.wait = Run::Wait::None; run.jobs.pop_front();
        Skip(c, skipped, "purchase not confirmed within the reply timeout");
        return;
    }
    if (run.jobs.empty()) { Finish(c, "completed"); return; }
    const auto job = run.jobs.front();
    if (!store.Cached(job.shop)) {
        if (run.wait == Run::Wait::List && now >= run.deadline) {
            run.wait = Run::Wait::None;
            while (!run.jobs.empty() && run.jobs.front().shop == job.shop) {
                const auto skipped = run.jobs.front();
                run.jobs.pop_front();
                Skip(c, skipped, "shop stock did not arrive");
            }
            return;
        }
        if (run.wait == Run::Wait::List) return;
        if (!run.listed.insert(job.shop).second) {  // listed earlier in this run but evicted since
            run.jobs.pop_front(); Skip(c, job, "shop stock is no longer cached"); return;
        }
        store.List(job.shop);
        Info(c, "requested stock of shop " + std::to_string(job.shop));
        run.wait = Run::Wait::List; run.deadline = now + kReplyTimeout; run.sent_at = now;
        return;
    }
    if (run.wait == Run::Wait::List) Info(c, "stock of shop " + std::to_string(job.shop) + " arrived after " + Ms(now - run.sent_at));
    run.wait = Run::Wait::None;
    double keep{};
    bool selected{};
    {
        std::scoped_lock lock(c.mutex);  // edits made during the run apply from the next goods
        selected = std::find(c.settings.goods.begin(), c.settings.goods.end(), job.goods) != c.settings.goods.end();
        keep = static_cast<double>(job.tab == Uni ? c.settings.keep_uni : c.settings.keep_home);
    }
    if (!selected) { run.jobs.pop_front(); Skip(c, job, "unticked during the run"); return; }
    const double stock = std::min(store.Stock(job.shop, job.goods), static_cast<double>(job.limit));
    if (stock < 1) { run.jobs.pop_front(); Skip(c, job, "sold out or not restocked yet, stock " + Num(stock)); return; }
    run.balance_after.reset();
    auto times = static_cast<std::int32_t>(stock);
    std::string funds = "free";
    if (job.price != 0) {
        double balance = store.Balance(job.currency);
        funds = "balance " + Num(balance);
        if (const auto cap = run.balance_cap.find(job.currency); cap != run.balance_cap.end()) {
            funds += " cap " + Num(cap->second);
            balance = std::min(balance, cap->second);
        }
        funds += " keep " + Num(keep) + " price " + std::to_string(job.price);
        times = static_cast<std::int32_t>(std::min(stock, std::floor(std::max(0.0, balance - keep) / job.price)));
        if (times < 1) { run.jobs.pop_front(); Skip(c, job, "not enough currency above the reserve, " + funds); return; }
        run.balance_after = balance - static_cast<double>(times) * job.price;
    }
    run.stock_before = store.Stock(job.shop, job.goods);
    store.Purchase(job.shop, job.goods, times);
    Info(c, "purchase sent: goods " + std::to_string(job.goods) + " in shop " + std::to_string(job.shop) + " times " +
        std::to_string(times) + " stock " + Num(run.stock_before) + " limit " + std::to_string(job.limit) + " " + funds);
    run.wait = Run::Wait::Purchase; run.sent_at = now; run.deadline = c.settle_until = now + kReplyTimeout;
}

CabbirdStatusV1 CABBIRD_CALL GameTick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api) return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        native::Runtime runtime(*api, &c.metadata);
        const auto now = Clock::now();
        bool check_login;
        bool retry_catalog;
        {
            std::scoped_lock lock(c.mutex);
            check_login = LoginCheckDue(c, now);
            const bool pending = check_login && c.LoginPending();
            retry_catalog = pending && c.catalog.empty();
            if (check_login)
                c.next_login_check = now + std::chrono::seconds(pending ? 5 : 1);
        }
        const bool scan_pending = c.scan.load() || retry_catalog;
        if (scan_pending) {
            // Reading TDShopGroupTable before the game's player/Lua state is ready calls
            // TDBaseTable.RefreshDataR before the table is registered ("未找到配置表:shop_group").
            // That leaves the shared table with count=0 and also blanks the in-game shop UI.
            // Wait for the player store to be ready before the first catalog access.
            bool ready = false;
            try {
                xlua::Values probe(runtime);
                ready = ReadPlayerState(probe) == PlayerState::Ready;
            } catch (...) {}
            if (!ready) return Ok();
            c.scan.exchange(false);
            CatalogStats stats;
            auto catalog = LoadCatalog(runtime, stats);
            Tables tables(runtime);
            std::array<std::string, 3> names;
            for (const auto tab : {Home, Uni, Treasure})  // a missing row leaves the name empty; the label then shows the balance alone
                if (auto* row = tables.Row("Azur.Gameplay.Table.TDCurrencyTable", Currency(tab))) names[tab] = tables.Lang(row, "get_name");
            Log(c, "catalog groups=" + std::to_string(stats.groups) + " npc_groups=" + std::to_string(stats.npc_groups) +
                " shops=" + std::to_string(stats.shops) + " goods=" + std::to_string(stats.goods) +
                " kept=" + std::to_string(stats.kept), CABBIRD_CORE_LOG_LEVEL_V1_INFO);
            std::scoped_lock lock(c.mutex);
            c.catalog = std::move(catalog);
            c.currency_names = std::move(names);
        }
        if (c.stop.exchange(false)) {
            {
                std::scoped_lock lock(c.mutex);
                c.login_handled.fill(true);
            }
            Finish(c, "stopped");
        }
        if (c.start.load() && now < c.settle_until) {
            if (!c.start_deferred_logged) Info(c, "start waits " + Ms(c.settle_until - now) + " for the unconfirmed purchase");
            c.start_deferred_logged = true;
        } else {
            c.start_deferred_logged = false;
            if (c.start.exchange(false)) BeginRun(c);
        }
        bool buying;
        { std::scoped_lock lock(c.mutex); buying = c.buying; }
        const bool refresh = now >= c.next_balance && (buying || Visible(c, now));
        if (!buying && !refresh && !check_login) return Ok();
        if (refresh) c.next_balance = now + kBalanceRefresh;  // before Lua access, which throws outside the game
        xlua::Values values(runtime);
        const bool auto_start = check_login && !buying && ShouldStartOnLogin(c, ReadPlayerState(values));
        if (!buying && !refresh && !auto_start) return Ok();
        Store store(values);
        if (refresh || auto_start) {
            const auto home_balance = store.Balance(Currency(Home), auto_start);
            const auto uni_balance = store.Balance(Currency(Uni), auto_start);
            // Home and Shining Treasures both use kHomeCoin; query that balance once.
            const std::array<std::optional<double>, 3> balances{home_balance, uni_balance, home_balance};
            std::scoped_lock lock(c.mutex);
            c.balances = balances;
        }
        if (auto_start) BeginRun(c, true);
        if (buying) Step(c, store, now);
        return Ok();
    } catch (const std::exception& error) {
        Diagnostic(c, error.what());
        Finish(c, "error");
        return Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        Diagnostic(c, "Game update failed");
        Finish(c, "error");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.running.load()) return;
        const auto now = Clock::now();
        if (now < c.next_tick) return;
        c.next_tick = now + kTick;
        bool idle;
        {
            std::scoped_lock lock(c.mutex);
            idle = !c.buying && !LoginCheckDue(c, now);
        }
        const bool balance_due = now >= c.next_balance && Visible(c, now);
        if (idle && !c.start.load() && !c.stop.load() && !c.scan.load() && !balance_due) return;
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, GameTick, &c));
    } catch (...) {}
}

void SaveSettings(Context& c) {
    if (!c.config.Queue(Json(c.settings))) Log(c, "settings could not be queued for saving");
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (!c.window.id) return;
        const automation::WindowFrame frame(c.windows, c.window);
        if (!frame) return;
        c.drawn_at.store(Clock::now().time_since_epoch().count());
        const auto* ui = c.ui;
        std::scoped_lock lock(c.mutex);
        // Start / stop with run counters.
        if (c.buying) {
            if (ui->button(ui->user, StringView(c.text.Text("action.stop", "Stop")), 0, 0)) c.stop.store(true);
            ui->same_line(ui->user, 0, -1);
            const auto purchased = std::to_string(c.counters.purchased), pending = std::to_string(c.counters.pending),
                skipped = std::to_string(c.counters.skipped);
            const std::array<std::string_view, 3> args{purchased, pending, skipped};
            ui->text(ui->user, StringView(c.text.Format("run.counters", "Purchased {0}  Pending {1}  Skipped {2}", args)));
        } else {
            if (ui->button_enabled(ui->user, StringView(c.text.Text("action.start", "Start")), 0, 0,
                    !c.catalog.empty() && !c.settings.goods.empty() && !c.start.load()))
                c.start.store(true);
            // Rescan when the shop tables could not be read.
            if (c.catalog.empty()) {
                ui->same_line(ui->user, 0, -1);
                if (ui->button_enabled(ui->user, StringView(c.text.Text("action.scan", "Scan")), 0, 0, !c.scan.load()))
                    c.scan.store(true);
            }
        }
        // Shop tab switch.
        const auto tab_button = [&](Tab tab, std::string label) {
            if (ui->button_selected(ui->user, StringView(label), 0, 0, c.settings.tab == tab, 1) && c.settings.tab != tab) {
                c.settings.tab = tab; SaveSettings(c);
            }
        };
        tab_button(Home, c.text.Text("tab.home", "Home"));
        ui->same_line(ui->user, 0, -1);
        tab_button(Uni, c.text.Text("tab.uni", "Uni shops"));
        ui->same_line(ui->user, 0, -1);
        tab_button(Treasure, c.text.Text("tab.treasure", "Shining treasures"));
        int buy_on_login = c.settings.login_shops[c.settings.tab];
        if (ui->checkbox(ui->user, StringView(c.text.Text("settings.buy_on_login", "Buy this shop on login")), &buy_on_login)) {
            c.settings.login_shops[c.settings.tab] = buy_on_login != 0;
            c.login_handled[c.settings.tab] = true;  // Only this shop waits for the next login.
            SaveSettings(c);
        }
        // Currency reserve of the active tab.
        auto& keep = c.settings.tab == Uni ? c.settings.keep_uni : c.settings.keep_home;
        ui->text(ui->user, StringView(c.text.Text("settings.keep", "Keep at least")));
        ui->same_line(ui->user, 0, -1);
        ui->set_next_item_width(ui->user, 140);
        if (ui->input_uint32(ui->user, StringView("##keep"), &keep, 1000, 10000)) {
            keep = std::min(keep, kMaxKeep);
            SaveSettings(c);
        }
        ui->same_line(ui->user, 0, -1);
        const auto& balance = c.balances[c.settings.tab];
        const auto amount = balance ? std::to_string(static_cast<std::int64_t>(*balance)) : std::string("-");
        const auto& currency = c.currency_names[c.settings.tab];
        if (currency.empty()) {  // currency table unread: show the balance alone
            const std::array<std::string_view, 1> balance_args{amount};
            ui->text(ui->user, StringView(c.text.Format("settings.balance_only", "balance {0}", balance_args)));
        } else {
            const std::array<std::string_view, 2> keep_args{currency, amount};
            ui->text(ui->user, StringView(c.text.Format("settings.balance", "{0}, balance {1}", keep_args)));
        }
        // Goods list grouped by shop.
        if (!ui->begin_child(ui->user, StringView("auto-shop.goods"), 0, 0, 0)) { ui->end_child(ui->user); return; }
        bool first = true;
        for (const auto& shop : c.catalog) {
            if (shop.tab != c.settings.tab) continue;
            if (!first) ui->separator(ui->user);
            first = false;
            ui->text(ui->user, StringView(shop.name));  // game data
            if (!ui->begin_table(ui->user, StringView("##shop-" + std::to_string(shop.id) + '-' + std::to_string(shop.tab)), 2,
                    CABBIRD_UI_TABLE_V1_SIZING_FIXED_FIT, 0, 0)) continue;
            for (const auto& goods : shop.goods) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                std::string label = goods.name + "  [";
                auto append_original = [&]() {
                    const std::string word = c.text.Text("goods.original", "Original");
                    const std::string price = std::to_string(goods.original_price);
                    const std::string discount = std::to_string(goods.discount_percent);
                    const std::array<std::string_view, 3> original_args{word, price, discount};
                    label += c.text.Format("goods.original_suffix", ", {0} {1}, -{2}%", original_args);
                };
                if (goods.price == 0) {
                    label += c.text.Text("goods.free", "Free");
                    if (goods.original_price > 0) append_original();
                } else {
                    label += std::to_string(goods.price);
                    if (goods.original_price > goods.price) append_original();
                }
                label += "]  " + goods.limit_label;
                ui->text(ui->user, StringView(label));
                ui->table_next_column(ui->user);
                auto& selected = c.settings.goods;
                const auto found = std::find(selected.begin(), selected.end(), goods.id);
                int value = found != selected.end();
                if (ui->checkbox(ui->user, StringView("##goods-" + std::to_string(goods.id)), &value)) {
                    if (value && found == selected.end() && selected.size() < kMaxSelected) selected.push_back(goods.id);
                    else if (!value && found != selected.end()) selected.erase(found);
                    SaveSettings(c);
                }
            }
            ui->end_table(ui->user);
        }
        ui->end_child(ui->user);
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto runtime = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        if (runtime && runtime->struct_size >= sizeof(CabbirdIl2CppServiceV2)) c->il2cpp = runtime.get();
        if (!c->core || !c->ui || !c->ui->text || !c->ui->button || !c->ui->button_enabled || !c->ui->button_selected ||
            !c->ui->checkbox || !c->ui->input_uint32 || !c->ui->set_next_item_width || !c->ui->same_line || !c->ui->separator || !c->ui->begin_child || !c->ui->end_child ||
            !c->ui->begin_table || !c->ui->table_next_row || !c->ui->table_next_column || !c->ui->end_table ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->begin ||
            !c->windows->end || !c->windows->state || !c->il2cpp || !c->il2cpp->with_runtime_v2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto config_status = c->config.Bind(host, "auto-shop-settings", Schema());
        if (!Succeeded(config_status)) return config_status;
        // The host validates on write only; an unreadable stored document falls back to defaults.
        try {
            if (const auto value = c->config.Read(); value && value->is_object()) {
                auto saved = value->get<Settings>();
                if (const auto legacy = value->find("buy_on_login");
                    legacy != value->end() && legacy->is_boolean() && !value->contains("login_shops"))
                    saved.login_shops.fill(legacy->get<bool>());
                std::erase_if(saved.goods, [](std::int32_t id) { return id <= 0; });
                std::sort(saved.goods.begin(), saved.goods.end());
                saved.goods.erase(std::unique(saved.goods.begin(), saved.goods.end()), saved.goods.end());
                if ((saved.tab == Home || saved.tab == Uni || saved.tab == Treasure) && saved.goods.size() <= kMaxSelected && saved.keep_home <= kMaxKeep &&
                    saved.keep_uni <= kMaxKeep)
                    c->settings = std::move(saved);
            }
        } catch (const std::exception& error) {
            Log(*c, std::string("stored settings are unreadable, using defaults: ") + error.what());
        }
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Auto Shop");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec); spec.id = StringView("auto-shop"); spec.title = StringView(title);
        spec.initial_width = 380; spec.initial_height = 560;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) c.running.store(true);
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        c.start.store(false);
        c.stop.store(false);
        {
            std::scoped_lock lock(c.mutex);  // a later Start begins idle; BeginRun resets the game-thread run
            c.buying = false;
            c.counters = {};
            c.balances = {};
        }
        auto result = c.config.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else if (Succeeded(result)) result = status;
        }
        return result;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept { try { delete static_cast<Context*>(raw); } catch (...) {} }
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return {CABBIRD_STATUS_V1_INVALID_ARGUMENT, 0, {}};
    *d = {sizeof(*d), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.auto-shop"), StringView("Auto Shop"), StringView("Cabbird / Compeador"),
        StringView("1.2.1"), Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}

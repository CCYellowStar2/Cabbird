// Home actions ported from CabbirdAP/Kibo and the CarolBcsi maintenance branch
// The host owns scheduling, configuration, windows and the game-thread runtime
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/feature_hotkeys.hpp"
#include "cabbird/plugin_support/home_names.hpp"
#include "home_native.hpp"
#include "order_native.hpp"
#include "reward_mute.hpp"
#include "harvest_voice_mute.hpp"
#include "mill_panel.hpp"
#include "workshop_panel.hpp"
#include "care_panel.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cmath>
#include <mutex>
#include <set>

namespace cabbird::plugins::home {
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, water, harvest, replant, ranch, collect, autoSell, sellChange, sellGoods, replantSeeds, replantCounts)
}

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::automation;
using cabbird::sdk::Host;
using cabbird::sdk::Localizer;
using cabbird::sdk::Ok;

using Settings = cabbird::plugins::home::Settings;
using Reading = cabbird::plugins::home::Reading;

// Seed warehouse requests are paced like manual clicks: one Req_OperateSeed at a time, wait for
// the warehouse state to change, then pause before the next one.
constexpr std::int64_t kWarehouseRequestGapMs = 150;
constexpr std::int64_t kWarehouseStepTimeoutMs = 3000;
constexpr std::int64_t kWarehouseClearDeadlineMs = 30000;
constexpr std::int64_t kWarehouseRefillDeadlineMs = 120000;
struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    ConfigStore muteConfig;  // its own file: an older version would reject a new key in the settings above
    ConfigStore voiceConfig;  // independent of both action toggles and reward-window settings
    ConfigStore orderConfig;  // demand-order auto-submit & reserve flags (separate file for config compatibility)
    FeatureHotkeys hotkeys;
    cabbird::plugins::native::Cache metadata;
    cabbird::plugins::home::State native;
    cabbird::plugins::home::RewardMute mute;
    cabbird::plugins::home::HarvestVoiceMute voiceMute;
    cabbird::plugins::mill::Panel mill;
    cabbird::plugins::workshop::Panel workshop;
    kibo_care_embed::Context* care{};
    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::atomic_bool muteSetting{}, muteRewards{}, muteFailed{};  // saved, in effect (hotkey holds), hook error
    std::atomic_bool voiceSetting{}, voiceFailed{};
    std::atomic<std::uint32_t> voiceRevision{}, voiceHandled{};  // settings changed, last reconciled change
    std::atomic_bool running{}, visible{}, collectRequested{}, farmRequested{}, inventoryRequested{}, sellRequest{}, sellRunning{}, sellScanRequest{};
    std::atomic_bool orderAutoSubmit{false}, orderReserveGoods{true}, orderScanRequest{false}, orderSubmitRequest{false}, orderSubmitting{false}, orderInitialScanned{false};
    std::atomic_bool clearWarehouseRequested{}, clearBusy{};
    std::atomic_bool applyWarehouseRequested{}, applyBusy{};
    std::mutex mutex;
    Settings settings, effective;
    int applyStage{};  // game thread only: 0 idle, 1 clearing the warehouse, 2 adding seeds one at a time
    std::vector<int> applyTarget, applyCounts;
    std::size_t applyIndex{};  // next target seed to send in stage 2
    bool applyWaiting{};  // waiting for the last request to show up in the warehouse
    int applyPendingCount{}, applyPendingItem{}, applyPendingConfigured{}, applyPendingActual{};
    std::int64_t applyNext{}, applyStepDeadline{}, applyDeadline{};
    bool clearWaiting{};  // manual clear: waiting for the last removal to show up
    int clearPendingCount{}, clearTotal{};
    std::int64_t clearNext{}, clearStepDeadline{}, clearDeadline{};
    std::vector<cabbird::plugins::home::CabinLogEntry> cabinLogAdded, cabinLogSkipped;
    std::vector<cabbird::plugins::home::WarehouseSlot> warehouseSlots;
    Reading reading;
    std::vector<cabbird::plugins::home::SeedOption> seedOptions;
    std::set<std::string> seedGroupsOpen;
    bool replantSeedsExpanded{};  // master fold for the seed quantity list (default collapsed)
    std::map<int, std::string> replantInputs, replantSeen;  // UI-only quantity box buffers per seed
    std::vector<cabbird::plugins::home::SellEntry> sellItems;
    std::string sellNotice, lastSellNotice;
    bool sellValid{}, sellBusy{};
    std::chrono::steady_clock::time_point nextSellScan{}, sellNext{}, sellDeadline{}, sellCloseUntil{};
    int sellPhase{};
    cabbird::plugins::home_orders::DemandBoard orderBoard;
    std::string orderNotice, lastOrderNotice;
    bool orderValid{};
    std::uint32_t orderPendingGuid{};
    int orderSubmittedCount{};
    std::chrono::steady_clock::time_point orderNext{}, orderDeadline{}, orderLastBoardReq{}, orderAutoNextPoll{};
    std::chrono::steady_clock::time_point next;
    bool initialized{};
    std::string lastError, muteError, voiceError;
    std::chrono::steady_clock::time_point muteCheck{};  // when the hooks are looked at again
    std::chrono::steady_clock::time_point voiceCheck{};
    std::chrono::steady_clock::time_point voiceReleaseCheck{};
};

void SetToggle(Context& c, bool Settings::* member, bool value, bool transient) {
    std::scoped_lock lock(c.mutex);
    c.effective.*member = value;
    if (!transient) {
        c.settings.*member = value;
        c.config.Queue(Json(c.settings));
    }
}

void SetReplantQuantity(Context& c, int item, int count) {
    std::scoped_lock lock(c.mutex);
    auto& list = c.settings.replantSeeds;
    auto& counts = c.settings.replantCounts;
    counts.resize(list.size(), 0);
    const auto it = std::find(list.begin(), list.end(), item);
    if (count > 0) {
        if (it == list.end()) {
            list.push_back(item);
            counts.push_back(count);
        } else {
            counts[static_cast<std::size_t>(it - list.begin())] = count;
        }
    } else if (it != list.end()) {
        const auto index = static_cast<std::size_t>(it - list.begin());
        list.erase(it);
        if (index < counts.size()) counts.erase(counts.begin() + static_cast<std::ptrdiff_t>(index));
    }
    c.config.Queue(Json(c.settings));
}

void SetMute(Context& c, bool value, bool transient) {
    c.muteRewards.store(value);
    if (!value) cabbird::plugins::home::MuteWindow::Close();  // also while a hotkey holds it off
    if (transient) return;
    c.muteSetting.store(value);
    if (!value) c.muteFailed.store(false);
    c.muteConfig.Queue(Json{{"mute", value}});
}

void SetHarvestVoice(Context& c, bool value) {
    // The odd revision brackets a change, so the worker never uses a half-applied preference.
    c.voiceRevision.fetch_add(1);
    if (value) {
        c.voiceMute.Enable();
    } else {
        c.voiceMute.Disable();  // stops suppression immediately, before the worker releases the hooks
    }
    c.voiceSetting.store(value);
    c.voiceRevision.fetch_add(1);
    c.voiceConfig.Queue(Json{{"mute", value}});
}

CabbirdStatusV1 BindHotkeys(Context& c, const CabbirdHostApiV1* host) {
    std::vector<FeatureHotkeys::Entry> entries;
    const auto toggle = [&](const char* id, const char* label, const char* english, bool Settings::* member) {
        entries.push_back({id, label, english,
            [&c, member] { std::scoped_lock lock(c.mutex); return c.settings.*member; },
            [&c, member](bool value, bool transient) { SetToggle(c, member, value, transient); }});
    };
    toggle("water", "settings.water", "Auto water", &Settings::water);
    toggle("harvest", "settings.harvest", "Auto harvest", &Settings::harvest);
    toggle("replant", "settings.replant", "Auto replant", &Settings::replant);
    toggle("ranch", "settings.ranch", "Auto collect ranch", &Settings::ranch);
    toggle("collect", "settings.collect", "Auto collect home rewards", &Settings::collect);
    entries.push_back({"mute-rewards", "settings.mute", "No reward or EXP popups when claiming",
        [&c] { return c.muteSetting.load(); },
        [&c](bool value, bool transient) { SetMute(c, value, transient); }});
    entries.push_back({"farm-now", "action.farm", "Water, harvest and replant", {}, {},
        [&c] { c.farmRequested.store(true); }});
    entries.push_back({"collect-now", "action.collect", "Collect home rewards", {}, {},
        [&c] { c.collectRequested.store(true); }});
    entries.push_back({"plant-inventory", "action.inventory", "Plant the most abundant inventory seed", {}, {},
        [&c] { c.inventoryRequested.store(true); }});
    return c.hotkeys.Bind(host, c.text, std::move(entries));
}

void Failure(Context& c, std::string_view detail) noexcept {
    try {
        {
            std::scoped_lock lock(c.mutex);
            c.reading = {};
            c.reading.failed = true;
        }
        if (detail != c.lastError) {
            c.lastError = detail;
            const auto message = std::string("HomeAutomation: ") + c.lastError;
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
        }
    } catch (...) {}
}

// A hook that cannot be set only costs the windows; the claiming goes on.
// The hooks are set before anything is claimed, and released again once the setting is off.
void PrepareMute(Context& c, cabbird::plugins::native::Runtime& runtime, bool mute) noexcept {
    try {
        if (!mute) {
            if (c.mute.Live()) static_cast<void>(c.mute.Stop());
            c.muteCheck = {};
            return;
        }
        // Not every tick: a method missing on this client is looked up again after a while only.
        const auto now = std::chrono::steady_clock::now();
        if (now < c.muteCheck) return;
        c.muteCheck = now + std::chrono::seconds(5);
        try {
            c.mute.Install(runtime);
            c.muteFailed.store(false);
            c.muteError.clear();
        } catch (const std::exception& e) {
            c.muteCheck = now + std::chrono::seconds(30);
            c.muteFailed.store(true);
            if (c.muteError == e.what()) return;
            c.muteError = e.what();
            const auto message = "HomeAutomation: reward or home experience popups cannot be muted: " + c.muteError;
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
        }
    } catch (...) {}
}

// Voice suppression is independent of reward windows. Switching it off disables the detours
// immediately and releases them in the worker; a failed release stays pending for the next tick.
bool PrepareHarvestVoice(Context& c, cabbird::plugins::native::Runtime& runtime) noexcept {
    try {
        const auto now = std::chrono::steady_clock::now();
        const auto revision = c.voiceRevision.load();
        if (revision & 1u) return false;  // a setting change is in progress
        const bool mute = c.voiceSetting.load();
        if (!mute) {
            if (c.voiceMute.Live()) {
                if (now < c.voiceReleaseCheck) return false;
                if (!c.voiceMute.Stop()) {
                    c.voiceReleaseCheck = now + std::chrono::seconds(2);
                    const char* detail = "cannot release automatic harvest voice hooks";
                    c.voiceFailed.store(true);
                    if (c.voiceError != detail) {
                        c.voiceError = detail;
                        const std::string message = std::string("HomeAutomation: ") + detail + "; check the log";
                        c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
                    }
                    return false;
                }
            }
            c.voiceMute.Disable();
            c.voiceFailed.store(false);
            c.voiceError.clear();
            c.voiceCheck = {};
            c.voiceReleaseCheck = {};
            return true;
        }
        // Another claim may be needed before the next refresh (for example after a quick off/on).
        // Existing handles are only enabled again; creation and lookup still wait for the refresh.
        if (now < c.voiceCheck) {
            if (!c.voiceMute.Ready()) return false;
            c.voiceMute.Enable();
            return c.voiceRevision.load() == revision && c.voiceSetting.load() && c.voiceMute.Ready();
        }
        c.voiceCheck = now + std::chrono::seconds(5);
        try {
            c.voiceMute.Install(runtime);
            c.voiceFailed.store(false);
            c.voiceError.clear();
            c.voiceReleaseCheck = {};
            if (c.voiceRevision.load() != revision || !c.voiceSetting.load()) {
                // A toggle raced with installation. Do not claim with a possibly disabled hook set.
                c.voiceMute.Disable();
                return false;
            }
        } catch (const std::exception& e) {
            c.voiceCheck = now + std::chrono::seconds(30);
            c.voiceFailed.store(true);
            if (c.voiceError != e.what()) {
                c.voiceError = e.what();
                const std::string message = "HomeAutomation: automatic harvest voices cannot be muted: " + c.voiceError;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
            }
            return false;
        }
        return c.voiceMute.Ready();
    } catch (...) { return false; }
}

std::vector<cabbird::plugins::home::SellEntry> ReadSellEntries(cabbird::plugins::native::Runtime& r, Context& c, std::string& notice) {
    using namespace cabbird::plugins::home;
    std::vector<SellEntry> result;
    auto* store = Static(r, HomeStore, "GetStore", HomeStore);
    if (!store) { notice = c.text.Text("sell.notice.data_unavailable", "Sellable goods data is not ready"); return result; }
    auto* exchange = Call(r, store, "get_ExchangeModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Exchange");
    auto* list = Call(r, exchange, "GetAllExchangeItem", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeBagItemData>");
    for (auto* item : r.Items(list, 400)) {
        SellEntry e;
        try { e.id = r.Read<int>(item, "id", "System.Int32"); } catch (...) { continue; }
        try { e.num = r.Read<int>(item, "num", "System.Int32"); } catch (...) {}
        try { e.change = r.Read<int>(item, "finalPriceChangePercent", "System.Int32"); } catch (...) {}
        Object* config = nullptr;
        try {
            auto* cls = r.Class("Lens.Gameplay.UI.Home.HomeExchangeBagItemData");
            auto* field = r.Field(cls, "config", "Azur.Gameplay.Table.TDHomeExchangeItem");
            config = r.New("Azur.Gameplay.Table.TDHomeExchangeItem", false);
            void* payload = r.Api().v1.il2cpp_object_unbox(config);
            r.Api().v1.il2cpp_field_get_value(item, field, payload);
            e.itemId = r.Value<int>(r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeExchangeItem", "get_itemId", "System.Int32"), config));
        } catch (...) { e.itemId = 0; }
        if (config) {
            try {
                e.price = r.Value<int>(r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeExchangeItem", "get_price", "System.Int32"), config));
            } catch (...) { e.price = 0; }
        }
        if (auto* name = home_names::Shared().Find(home_names::Item, e.itemId)) e.name = *name;
        else if (auto* name = home_names::Shared().Find(home_names::Item, e.id)) e.name = *name;
        if (e.name.empty()) e.name = std::string(c.text.Text("sell.item_fallback_prefix", "Goods #")) + std::to_string(e.id);
        result.push_back(std::move(e));
    }
    return result;
}

void PollSell(cabbird::plugins::native::Runtime& r, Context& c) {
    try {
        std::string notice;
        auto entries = ReadSellEntries(r, c, notice);
        std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) {
            if (a.change != b.change) return a.change > b.change;
            return a.id < b.id;
        });
        const auto count = entries.size();
        bool changed{};
        {
            std::scoped_lock lock(c.mutex);
            changed = !c.sellValid || c.sellItems.size() != count;
            c.sellItems = std::move(entries); c.sellNotice = std::move(notice); c.sellValid = c.sellNotice.empty();
        }
        if (changed && c.sellValid && c.core) {
            const auto message = "HomeAutomation: sellable goods=" + std::to_string(count);
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
        }
    } catch (const std::exception& e) {
        const std::string detail = e.what(); const std::string_view detailArgs[]{detail};
        std::string error = c.text.Format("sell.notice.list_failed", "Failed to read sellable goods: {0}", detailArgs);
        { std::scoped_lock lock(c.mutex); c.sellValid = false; c.sellNotice = error; }
        if (c.core) { const auto message = "HomeAutomation: " + error; c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message)); }
    } catch (...) {
        { std::scoped_lock lock(c.mutex); c.sellValid = false; c.sellNotice = c.text.Text("sell.notice.list_failed_short", "Failed to read sellable goods"); }
        if (c.core) c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView("HomeAutomation: cannot read sellable goods list"));
    }
}


int ExchangeBoxCount(cabbird::plugins::native::Runtime& r, Object* exchange) {
    auto* box = r.Invoke(r.Method("Lens.Gameplay.UI.Home.HomeStoreModule_Exchange", "get_ExchangeBoxData", "Lens.Gameplay.UI.Home.HomeExchangeBoxData"), exchange);
    if (!box) return 0;
    auto* list = r.Ref(box, "itemList", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeBoxItemData>");
    return static_cast<int>(r.Items(list, 300).size());
}

void DismissSellReward(cabbird::plugins::native::Runtime& r, Context& c, std::chrono::steady_clock::time_point now) {
    if (!(now < c.sellCloseUntil)) return;
    for (const char* name : {"pageReward", "PageCommonRewardsTip"}) {
        try {
            auto* page = r.String(name);
            const bool visible = r.Value<bool>(r.Invoke(r.Method("Azur.Gameplay.UI.UIManager", "IsPageShowed", "System.Boolean", {"System.String"}, true), nullptr, {page}));
            if (!visible) continue;
            bool immediate = true;
            r.Invoke(r.Method("Azur.Gameplay.UI.UIManager", "Close", "System.Void", {"System.String", "Azur.Gameplay.UI.UIOptions", "System.Action", "System.Boolean"}, true), nullptr, {page, nullptr, nullptr, &immediate});
            if (c.core) {
                const auto message = std::string("HomeAutomation: closed sell reward page ") + name;
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
            }
        } catch (...) {}
    }
}

void SaveOrderConfig(Context& c) {
    c.orderConfig.Queue(Json{
        {"autoSubmit", c.orderAutoSubmit.load()},
        {"reserveGoods", c.orderReserveGoods.load()},
    });
}

void PollOrders(cabbird::plugins::native::Runtime& r, Context& c, bool forceRequest) {
    using namespace cabbird::plugins::home_orders;
    try {
        const auto now = std::chrono::steady_clock::now();
        if (forceRequest &&
            (c.orderLastBoardReq == std::chrono::steady_clock::time_point{} ||
             std::chrono::duration<double>(now - c.orderLastBoardReq).count() >= 3.0)) {
            c.orderLastBoardReq = now;
            try { static_cast<void>(RequestExchangeOrderBoard(r)); } catch (...) {}
        }
        auto board = ReadDemandBoard(r, true, &c.orderLastBoardReq);
        std::string notice;
        if (!board.valid) {
            notice = c.text.Text("order.notice.unavailable", "Demand order board is not ready yet");
        }
        {
            std::scoped_lock lock(c.mutex);
            c.orderBoard = std::move(board);
            c.orderValid = c.orderBoard.valid;
            if (!notice.empty() || !c.orderSubmitting.load()) c.orderNotice = std::move(notice);
        }
    } catch (const std::exception& e) {
        if (c.core) {
            const auto msg = std::string("HomeAutomation: order board scan failed: ") + e.what();
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(msg));
        }
        std::scoped_lock lock(c.mutex);
        c.orderValid = false;
        c.orderNotice = c.text.Text("order.notice.scan_failed", "Failed to read demand orders");
    } catch (...) {
        std::scoped_lock lock(c.mutex);
        c.orderValid = false;
        c.orderNotice = c.text.Text("order.notice.scan_failed", "Failed to read demand orders");
    }
}

void ProcessOrders(cabbird::plugins::native::Runtime& r, Context& c) {
    using namespace cabbird::plugins::home_orders;
    const auto now = std::chrono::steady_clock::now();
    if (now < c.orderNext) return;

    if (c.orderPendingGuid != 0) {
        try {
            auto board = ReadDemandBoard(r, false);
            bool stillUnclaimed = false;
            for (const auto& o : board.orders) {
                if (o.guid == c.orderPendingGuid && o.Unclaimed()) {
                    stillUnclaimed = true;
                    break;
                }
            }
            if (!stillUnclaimed && board.valid) {
                ++c.orderSubmittedCount;
                c.orderPendingGuid = 0;
                c.orderNext = now + std::chrono::milliseconds(200);
                c.sellCloseUntil = now + std::chrono::seconds(5);
                c.sellScanRequest.store(true);
                {
                    std::scoped_lock lock(c.mutex);
                    c.orderBoard = std::move(board);
                    c.orderValid = true;
                }
                DismissSellReward(r, c, now);
                return;
            }
            if (now < c.orderDeadline) {
                c.orderNext = now + std::chrono::milliseconds(150);
                return;
            }
            c.orderPendingGuid = 0;
            c.orderSubmittedCount = 0;
            c.orderSubmitting.store(false);
            c.orderSubmitRequest.store(false);
            c.orderNext = now + std::chrono::seconds(3);
            std::scoped_lock lock(c.mutex);
            c.orderNotice = c.text.Text("order.notice.submit_timeout",
                "Timed out waiting for demand order submission");
        } catch (const std::exception& e) {
            c.orderPendingGuid = 0;
            c.orderSubmittedCount = 0;
            c.orderSubmitting.store(false);
            c.orderNext = now + std::chrono::seconds(3);
            if (c.core) {
                const auto msg = std::string("HomeAutomation: order submit check failed: ") + e.what();
                c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(msg));
            }
            std::scoped_lock lock(c.mutex);
            c.orderNotice = c.text.Text("order.notice.submit_failed", "Demand order submission failed");
        } catch (...) {
            c.orderPendingGuid = 0;
            c.orderSubmittedCount = 0;
            c.orderSubmitting.store(false);
            c.orderNext = now + std::chrono::seconds(3);
            std::scoped_lock lock(c.mutex);
            c.orderNotice = c.text.Text("order.notice.submit_failed", "Demand order submission failed");
        }
        return;
    }

    const bool manualTrigger = c.orderSubmitRequest.exchange(false);
    const bool continuing = c.orderSubmitting.load();
    const bool autoDue = c.orderAutoSubmit.load() && now >= c.orderAutoNextPoll;
    if (!manualTrigger && !continuing && !autoDue) return;
    if (manualTrigger && !continuing) c.orderSubmittedCount = 0;

    try {
        auto board = ReadDemandBoard(r, true, &c.orderLastBoardReq);
        const DemandOrder* readyOrder = nullptr;
        for (const auto& o : board.orders) {
            if (o.Ready()) { readyOrder = &o; break; }
        }
        if (readyOrder) {
            if (c.muteRewards.load()) cabbird::plugins::home::MuteWindow::Open(std::chrono::seconds(15));
            const auto guid = readyOrder->guid;
            const bool sent = RequestFinishOrder(r, guid);
            if (sent) {
                c.orderPendingGuid = guid;
                c.orderSubmitting.store(true);
                c.orderNext = now + std::chrono::milliseconds(150);
                c.orderDeadline = now + std::chrono::seconds(6);
                std::scoped_lock lock(c.mutex);
                c.orderBoard = std::move(board);
                c.orderValid = c.orderBoard.valid;
                c.orderNotice = c.text.Text("order.notice.submitting", "Submitting demand order...");
            } else {
                c.orderSubmitting.store(false);
                c.orderNext = now + std::chrono::seconds(2);
                std::scoped_lock lock(c.mutex);
                c.orderBoard = std::move(board);
                c.orderValid = c.orderBoard.valid;
                c.orderNotice = c.text.Text("order.notice.submit_failed", "Demand order submission failed");
            }
            return;
        }

        c.orderSubmitting.store(false);
        c.orderAutoNextPoll = now + std::chrono::seconds(c.workshop.IsDemandCraftingActive() ? 2 : 3);
        std::string notice;
        if (c.orderSubmittedCount > 0) {
            const auto cnt = std::to_string(c.orderSubmittedCount);
            const std::string_view args[]{cnt};
            notice = c.text.Format("order.notice.submitted", "Submitted {0} demand orders", args);
            c.orderSubmittedCount = 0;
        } else if (manualTrigger) {
            notice = board.valid
                ? c.text.Text("order.notice.none_ready", "No demand orders are ready to submit")
                : c.text.Text("order.notice.unavailable", "Demand order board is not ready yet");
            c.orderNext = now + std::chrono::milliseconds(500);
        }
        std::scoped_lock lock(c.mutex);
        c.orderBoard = std::move(board);
        c.orderValid = c.orderBoard.valid;
        if (!notice.empty()) c.orderNotice = std::move(notice);
    } catch (const std::exception& e) {
        c.orderPendingGuid = 0;
        c.orderSubmittedCount = 0;
        c.orderSubmitting.store(false);
        c.orderAutoNextPoll = now + std::chrono::seconds(c.workshop.IsDemandCraftingActive() ? 2 : 3);
        c.orderNext = now + std::chrono::seconds(2);
        if (c.core) {
            const auto msg = std::string("HomeAutomation: order submit failed: ") + e.what();
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(msg));
        }
        std::scoped_lock lock(c.mutex);
        c.orderNotice = c.text.Text("order.notice.submit_failed", "Demand order submission failed");
    } catch (...) {
        c.orderPendingGuid = 0;
        c.orderSubmittedCount = 0;
        c.orderSubmitting.store(false);
        c.orderAutoNextPoll = now + std::chrono::seconds(c.workshop.IsDemandCraftingActive() ? 2 : 3);
        c.orderNext = now + std::chrono::seconds(2);
        std::scoped_lock lock(c.mutex);
        c.orderNotice = c.text.Text("order.notice.submit_failed", "Demand order submission failed");
    }
}

void ProcessSell(cabbird::plugins::native::Runtime& r, Context& c, const Settings& settings) {
    const auto now = std::chrono::steady_clock::now();
    DismissSellReward(r, c, now);
    if (now < c.sellNext) return;
    if (c.sellPhase == 0) {
        if (!c.sellRequest.exchange(false)) return;
        if (settings.sellGoods.empty()) {
            c.sellNext = now + std::chrono::milliseconds(500);
            std::scoped_lock lock(c.mutex);
            c.sellNotice = c.text.Text("sell.notice.pick_goods", "Tick some goods to sell first");
            return;
        }
        try {
            using namespace cabbird::plugins::home;
            auto* store = Static(r, HomeStore, "GetStore", HomeStore);
            if (!store) {
                c.sellNext = now + std::chrono::milliseconds(500);
                std::scoped_lock lock(c.mutex);
                c.sellNotice = c.text.Text("sell.notice.not_ready", "Sellable goods data is not ready yet; try again later");
                return;
            }
            auto* exchange = Call(r, store, "get_ExchangeModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Exchange");
            auto* all = Call(r, exchange, "GetAllExchangeItem", "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeBagItemData>");
            const bool reserveEnabled = c.orderReserveGoods.load();
            std::optional<cabbird::plugins::home_orders::DemandBoard> reserveBoard;
            if (reserveEnabled) {
                try {
                    reserveBoard = cabbird::plugins::home_orders::ReadDemandBoard(
                        r, true, &c.orderLastBoardReq);
                } catch (...) {}
            }
            auto reservePlan = cabbird::plugins::home_orders::PrepareSellReservation(
                reserveEnabled, reserveBoard ? &*reserveBoard : nullptr);
            if (!reservePlan.allowed) {
                c.sellNext = now + std::chrono::milliseconds(500);
                std::scoped_lock lock(c.mutex);
                if (reserveBoard) {
                    c.orderBoard = *reserveBoard;
                    c.orderValid = c.orderBoard.valid;
                }
                c.sellNotice = c.text.Text(
                    "sell.notice.order_reserve_unavailable",
                    "Demand order board is unavailable or stale; skipped selling to protect reserved goods");
                return;
            }
            auto& reservedByItem = reservePlan.remainingReserved;
            constexpr const char* kBag = "Lens.Gameplay.UI.Home.HomeExchangeBagItemData";
            int chosenCount = 0;
            int requested = 0;
            for (auto* item : r.Items(all, 500)) {
                auto id = r.Read<int>(item, "id", "System.Int32");
                auto guid = r.Read<int>(item, "guid", "System.Int32");
                auto change = r.Read<int>(item, "finalPriceChangePercent", "System.Int32");
                auto have = r.Read<int>(item, "num", "System.Int32");
                if (have <= 0) continue;
                if (std::find(settings.sellGoods.begin(), settings.sellGoods.end(), id) == settings.sellGoods.end()) continue;
                std::optional<int> itemId;
                if (!reservedByItem.empty()) {
                    try {
                        auto* cls = r.Class(kBag);
                        auto* field = r.Field(cls, "config", "Azur.Gameplay.Table.TDHomeExchangeItem");
                        auto* config = r.New("Azur.Gameplay.Table.TDHomeExchangeItem", false);
                        void* payload = r.Api().v1.il2cpp_object_unbox(config);
                        r.Api().v1.il2cpp_field_get_value(item, field, payload);
                        itemId = r.Value<int>(r.Invoke(r.Method("Azur.Gameplay.Table.TDHomeExchangeItem", "get_itemId", "System.Int32"), config));
                    } catch (...) {}
                }
                const int sellable = cabbird::plugins::home_orders::ComputeSellableQuantity(
                    have, itemId, reservedByItem);
                if (sellable <= 0) continue;
                auto maximum = r.Value<int>(r.Invoke(r.Method("Lens.Gameplay.UI.Home.HomeStoreModule_Exchange", "GetMaxAddableNum", "System.Int32", {kBag}), exchange, {r.Api().v1.il2cpp_object_unbox(item)}));
                auto amount = std::min(sellable, maximum);
                if (amount <= 0) continue;
                // A null callback is valid; never retain a managed callback without a GC root.
                r.Invoke(r.Method("Lens.Gameplay.UI.Home.HomeStoreModule_Exchange", "ReqAddExchangeBoxItem", "System.Void", {"System.Int32", "System.Int32", "System.Int32", "System.Action"}), exchange, {&id, &amount, &guid, static_cast<Object*>(nullptr)});
                ++chosenCount; requested += amount;
            }
            if (chosenCount == 0) { c.sellNext = now + std::chrono::milliseconds(3000); std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Text("sell.notice.none_addable", "No ticked goods can be added to the sell box (already at the selling limit or sold out)"); return; }
            c.sellPhase = 1; c.sellRunning.store(true); c.sellNext = now + std::chrono::milliseconds(150); c.sellDeadline = now + std::chrono::milliseconds(8000);
            const std::string kinds = std::to_string(chosenCount), pieces = std::to_string(requested);
            const std::string_view noticeArgs[]{kinds, pieces};
            std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Format("sell.notice.adding", "Requested {0} kinds / {1} items into the sell box; waiting for response...", noticeArgs);
        } catch (const std::exception& e) { c.sellNext = now + std::chrono::milliseconds(2500); const std::string detail = e.what(); const std::string_view detailArgs[]{detail};
            std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Format("sell.notice.add_failed", "Failed to fill the sell box: {0}", detailArgs); }
        return;
    }
    try {
        using namespace cabbird::plugins::home;
        auto* store = Static(r, HomeStore, "GetStore", HomeStore);
        auto* exchange = Call(r, store, "get_ExchangeModule", "Lens.Gameplay.UI.Home.HomeStoreModule_Exchange");
        const int box = ExchangeBoxCount(r, exchange);
        if (c.sellPhase == 1) {
            if (box <= 0) {
                if (now < c.sellDeadline) { c.sellNext = now + std::chrono::milliseconds(150); return; }
                c.sellPhase = 0; c.sellRunning.store(false); c.sellNext = now + std::chrono::seconds(3);
                c.sellScanRequest.store(true);
                std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Text("sell.notice.add_timeout", "Timed out waiting for items to be added; stopped without selling"); return;
            }
            if (c.muteRewards.load()) cabbird::plugins::home::MuteWindow::Open(std::chrono::seconds(15));
            r.Invoke(r.Method("Lens.Gameplay.UI.Home.HomeStoreModule_Exchange", "ReqSettleImmediately", "System.Void", {"System.Action"}), exchange, {static_cast<Object*>(nullptr)});
            c.sellPhase = 2; c.sellNext = now + std::chrono::milliseconds(150); c.sellDeadline = now + std::chrono::milliseconds(8000);
            const std::string boxText = std::to_string(box); const std::string_view boxArgs[]{boxText};
            std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Format("sell.notice.settling", "Sale submitted ({0} items); waiting for settlement...", boxArgs);
            return;
        }
        if (c.sellPhase == 2) {
            if (box == 0) {
                c.sellPhase = 0; c.sellRunning.store(false); c.sellNext = now + std::chrono::seconds(3); c.sellScanRequest.store(true); c.sellCloseUntil = now + std::chrono::seconds(5);
                { std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Text("sell.notice.settled", "Sale complete; the sell box is empty"); }
                DismissSellReward(r, c, now);
            } else if (now < c.sellDeadline) {
                c.sellNext = now + std::chrono::milliseconds(150);
            } else {
                c.sellPhase = 0; c.sellRunning.store(false); c.sellNext = now + std::chrono::seconds(3);
                c.sellScanRequest.store(true);
                std::scoped_lock lock(c.mutex); c.sellNotice = c.text.Text("sell.notice.settle_timeout", "Timed out waiting for settlement; the sell box is not empty; stopped without auto retry");
            }
        }
    } catch (const std::exception& e) { c.sellPhase = 0; c.sellRunning.store(false); c.sellNext = now + std::chrono::milliseconds(5000); std::scoped_lock lock(c.mutex); const std::string detail = e.what(); const std::string_view detailArgs[]{detail};
            c.sellNotice = c.text.Format("sell.notice.settle_failed", "Sale settlement failed: {0}", detailArgs); }
}

CabbirdStatusV1 CABBIRD_CALL GameWork(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        Require(api != nullptr, "The IL2CPP invocation API is unavailable");
        cabbird::plugins::native::Runtime runtime(*api, &c.metadata);
        Settings settings;
        { std::scoped_lock lock(c.mutex); settings = c.effective; }
        const auto now = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        const bool mute = c.muteRewards.load();
        const auto voiceRevision = c.voiceRevision.load();
        PrepareMute(c, runtime, mute);
        const bool voiceSynced = !(voiceRevision & 1u) && PrepareHarvestVoice(c, runtime);
        const bool voiceStable = !(voiceRevision & 1u) && c.voiceRevision.load() == voiceRevision;
        // A toggle can cross the preparation above. Do not send a wave with a half-applied
        // choice: keep manual requests pending and retry once the revision is stable.
        if (!voiceStable) return Ok();
        if (voiceSynced) c.voiceHandled.store(voiceRevision);
        const bool collect = c.collectRequested.exchange(false);
        const bool farm = c.farmRequested.exchange(false);
        const bool inventory = c.inventoryRequested.exchange(false);
        const auto voiceAllowed = [&c]() noexcept -> cabbird::plugins::home::VoiceMuteWindow::Grant {
            using VoiceWindow = cabbird::plugins::home::VoiceMuteWindow;
            // Capture first: if opting out closes the window after this point, Claim rejects the lease.
            const VoiceWindow::Token token = VoiceWindow::Capture();
            const auto revision = c.voiceRevision.load();
            if (revision & 1u) return {VoiceWindow::Policy::Pending, {}};
            if (!c.voiceSetting.load()) return {VoiceWindow::Policy::Off, {}};
            // Muting is optional; a failed hook must not stop the underlying automation. Keep
            // using the original requests and voice while the UI reports the failure and retries.
            if (c.voiceFailed.load()) return {VoiceWindow::Policy::Off, {}};
            if (!c.voiceMute.Ready() || c.voiceRevision.load() != revision) return {VoiceWindow::Policy::Pending, {}};
            return {VoiceWindow::Policy::Ready, token};
        };
        const auto reading = cabbird::plugins::home::Tick(runtime, c.native, settings,
            static_cast<std::uint64_t>(now), farm, collect, inventory, c.visible.load(), mute, voiceAllowed);
        // Tick performs inventory and care work even while voice suppression is pending. Only the
        // voice-sensitive manual requests are put back, so their button press is not lost.
        if (reading.deferred) {
            if (collect) c.collectRequested.store(true);
            if (farm) c.farmRequested.store(true);
        }
        if (c.sellScanRequest.exchange(false)) PollSell(runtime, c);
        if (c.orderScanRequest.exchange(false)) PollOrders(runtime, c, true);
        ProcessOrders(runtime, c);
        ProcessSell(runtime, c, settings);
        {
            std::string notice, orderNote;
            { std::scoped_lock lock(c.mutex); notice = c.sellNotice; orderNote = c.orderNotice; }
            if (notice != c.lastSellNotice) {
                c.lastSellNotice = notice;
                if (c.core && !notice.empty()) {
                    const auto message = "HomeAutomation: " + notice;
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
                }
            }
            if (orderNote != c.lastOrderNotice) {
                c.lastOrderNotice = orderNote;
                if (c.core && !orderNote.empty()) {
                    const auto message = "HomeAutomation: " + orderNote;
                    c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_INFO, StringView(message));
                }
            }
        }
        if (!reading.notice.empty()) {
            const auto message = "HomeAutomation: " + reading.notice;
            c.core->log(c.core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, StringView(message));
        }
        try {
            auto options = cabbird::plugins::home::ListSeeds(runtime, settings.replantSeeds);
            std::scoped_lock lock(c.mutex);
            c.seedOptions = std::move(options);
        } catch (...) {}
        try {
            using cabbird::plugins::home::CabinLogEntry;
            using cabbird::plugins::home::SeedInfo;
            using cabbird::plugins::home::SeedWarehouse;
            using cabbird::plugins::home::WarehouseSlot;
            const auto sameOrder = [](const std::vector<WarehouseSlot>& cells, const std::vector<int>& list) {
                if (cells.size() != list.size()) return false;
                for (std::size_t i = 0; i < cells.size(); ++i)
                    if (cells[i].item != list[i]) return false;
                return true;
            };
            const auto logLine = [&](CabbirdCoreLogLevelV1 level, const std::string& message) {
                if (c.core && c.core->log) c.core->log(c.core->user, level, StringView(message));
            };
            const auto abortWarehouse = [&](const std::string& reason) {
                logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, reason);
                c.applyStage = 0;
                c.applyWaiting = false;
                c.applyTarget.clear();
                c.applyCounts.clear();
                c.applyBusy.store(false);
            };
            // One snapshot per tick, reused by every stage and by the live grid. A failed read is
            // never treated as an empty warehouse (nullopt), so state transitions wait for data.
            const auto snapshot = SeedWarehouse(runtime);
            const bool readable = snapshot.has_value();
            const std::vector<WarehouseSlot> emptyCells;
            const auto& cells = readable ? *snapshot : emptyCells;
            // ---- paced clearing: one Req_OperateSeed(HoawtDel) at a time, 150ms apart, waiting
            // for the warehouse cell count to drop before the next request ----
            if (c.clearWarehouseRequested.exchange(false) && !c.clearBusy.load() && c.applyStage == 0) {
                c.clearBusy.store(true);
                c.clearWaiting = false;
                c.clearNext = now;
                c.clearStepDeadline = 0;
                c.clearDeadline = now + kWarehouseClearDeadlineMs;
                c.clearTotal = 0;
            }
            if (c.clearBusy.load()) {
                if (now >= c.clearDeadline) {
                    logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "HomeAutomation: seed warehouse clear timed out; stopped");
                    c.clearBusy.store(false);
                    c.clearWaiting = false;
                } else if (readable) {
                    if (cells.empty()) {
                        logLine(CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "HomeAutomation: seed warehouse clear done: removed " + std::to_string(c.clearTotal) + " cells");
                        c.clearBusy.store(false);
                        c.clearWaiting = false;
                    } else if (now >= c.clearNext) {
                        if (c.clearWaiting) {
                            if (cells.size() < static_cast<std::size_t>(c.clearPendingCount)) {
                                c.clearWaiting = false;
                                c.clearNext = now + kWarehouseRequestGapMs;
                            } else if (now >= c.clearStepDeadline) {
                                logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                                    "HomeAutomation: seed warehouse removal confirmation timed out; clear stopped");
                                c.clearBusy.store(false);
                                c.clearWaiting = false;
                            }
                        } else {
                            try {
                                if (cabbird::plugins::home::RemoveSeedWarehouseFirst(runtime) > 0) {
                                    c.clearWaiting = true;
                                    c.clearPendingCount = static_cast<int>(cells.size());
                                    c.clearStepDeadline = now + kWarehouseStepTimeoutMs;
                                    c.clearNext = now + kWarehouseRequestGapMs;
                                    ++c.clearTotal;
                                } else {
                                    c.clearBusy.store(false);
                                }
                            } catch (const std::exception& e) {
                                logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                                    std::string("HomeAutomation: clearing the seed warehouse failed: ") + e.what());
                                c.clearBusy.store(false);
                                c.clearWaiting = false;
                            }
                        }
                    }
                }
            }
            // ---- Start: refill the seed warehouse from the configured replant list ----
            if (c.applyWarehouseRequested.exchange(false) && c.applyStage == 0 && !c.clearBusy.load()) {
                std::vector<int> chosen, counts;
                {
                    std::scoped_lock lock(c.mutex);
                    const auto& seeds = c.settings.replantSeeds;
                    const auto& quantities = c.settings.replantCounts;
                    for (std::size_t i = 0; i < seeds.size(); ++i) {
                        if (i >= quantities.size() || quantities[i] <= 0) continue;
                        chosen.push_back(seeds[i]);
                        counts.push_back(quantities[i]);
                    }
                }
                if (chosen.size() > static_cast<std::size_t>(cabbird::plugins::home::kSeedWarehouseSlots)) {
                    chosen.resize(static_cast<std::size_t>(cabbird::plugins::home::kSeedWarehouseSlots));
                    counts.resize(static_cast<std::size_t>(cabbird::plugins::home::kSeedWarehouseSlots));
                }
                if (chosen.empty()) {
                    logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        "HomeAutomation: seed warehouse start: no seed or quantity configured, nothing to refill");
                } else if (!readable) {
                    logLine(CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        "HomeAutomation: seed warehouse start: warehouse could not be read; start skipped");
                } else {
                    bool matches = sameOrder(cells, chosen) && counts.size() == cells.size();
                    if (matches) for (std::size_t i = 0; i < counts.size(); ++i)
                        if (counts[i] != cells[i].count) { matches = false; break; }
                    if (matches) {
                        logLine(CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "HomeAutomation: seed warehouse start: already filled as configured");
                    } else {
                        c.applyTarget = chosen;
                        c.applyCounts = counts;
                        c.applyIndex = 0;
                        c.applyWaiting = false;
                        c.applyNext = now;
                        c.applyDeadline = now + kWarehouseRefillDeadlineMs;
                        {
                            std::scoped_lock lock(c.mutex);
                            c.cabinLogAdded.clear();
                            c.cabinLogSkipped.clear();
                        }
                        c.applyBusy.store(true);
                        c.applyStage = cells.empty() ? 2 : 1;
                    }
                }
            }
            // ---- stage 1: clear existing cells one by one before adding ----
            if (c.applyStage == 1) {
                if (now >= c.applyDeadline) {
                    abortWarehouse("HomeAutomation: seed warehouse did not clear in time; refill stopped");
                } else if (readable) {
                    if (cells.empty()) {
                        c.applyStage = 2;
                        c.applyWaiting = false;
                        c.applyNext = now;
                    } else if (now >= c.applyNext) {
                        if (c.applyWaiting) {
                            if (cells.size() < static_cast<std::size_t>(c.applyPendingCount)) {
                                c.applyWaiting = false;
                                c.applyNext = now + kWarehouseRequestGapMs;
                            } else if (now >= c.applyStepDeadline) {
                                abortWarehouse("HomeAutomation: seed warehouse removal confirmation timed out; refill stopped");
                            }
                        } else {
                            try {
                                if (cabbird::plugins::home::RemoveSeedWarehouseFirst(runtime) > 0) {
                                    c.applyWaiting = true;
                                    c.applyPendingCount = static_cast<int>(cells.size());
                                    c.applyStepDeadline = now + kWarehouseStepTimeoutMs;
                                    c.applyNext = now + kWarehouseRequestGapMs;
                                } else {
                                    abortWarehouse("HomeAutomation: seed warehouse removal was not accepted; refill stopped");
                                }
                            } catch (const std::exception& e) {
                                abortWarehouse(std::string("HomeAutomation: clearing the seed warehouse failed: ") + e.what());
                            }
                        }
                    }
                }
            }
            // ---- stage 2: add one seed per request, 150ms apart, waiting for each cell to appear ----
            if (c.applyStage == 2) {
                if (now >= c.applyDeadline) {
                    abortWarehouse("HomeAutomation: seed warehouse refill timed out; stopped");
                } else if (readable) {
                    if (now >= c.applyNext) {
                        bool handled = false;
                        if (c.applyWaiting) {
                            if (cells.size() >= static_cast<std::size_t>(c.applyPendingCount)) {
                                {
                                    std::scoped_lock lock(c.mutex);
                                    c.cabinLogAdded.push_back(
                                        {cabbird::plugins::home::DescribeSeed(runtime, c.applyPendingItem),
                                         c.applyPendingActual, c.applyPendingConfigured});
                                }
                                c.applyWaiting = false;
                                c.applyNext = now + kWarehouseRequestGapMs;
                                handled = true;
                            } else if (now >= c.applyStepDeadline) {
                                {
                                    std::scoped_lock lock(c.mutex);
                                    c.cabinLogSkipped.push_back(
                                        {cabbird::plugins::home::DescribeSeed(runtime, c.applyPendingItem),
                                         0, c.applyPendingConfigured});
                                }
                                c.applyWaiting = false;
                                c.applyNext = now + kWarehouseRequestGapMs;
                                handled = true;
                            }
                        }
                        if (!handled && !c.applyWaiting) {
                            while (c.applyIndex < c.applyTarget.size()) {
                                const int item = c.applyTarget[c.applyIndex];
                                const int configured = c.applyCounts[c.applyIndex];
                                const int actual = cabbird::plugins::home::AddSeedWarehouseOne(runtime, item, configured);
                                ++c.applyIndex;
                                if (actual > 0) {
                                    c.applyPendingItem = item;
                                    c.applyPendingConfigured = configured;
                                    c.applyPendingActual = actual;
                                    c.applyPendingCount = static_cast<int>(cells.size()) + 1;
                                    c.applyWaiting = true;
                                    c.applyStepDeadline = now + kWarehouseStepTimeoutMs;
                                    c.applyNext = now + kWarehouseRequestGapMs;
                                    break;
                                }
                                {
                                    std::scoped_lock lock(c.mutex);
                                    c.cabinLogSkipped.push_back(
                                        {cabbird::plugins::home::DescribeSeed(runtime, item), 0, configured});
                                }
                                c.applyNext = now + kWarehouseRequestGapMs;
                                break;
                            }
                        }
                    }
                    if (c.applyStage == 2 && c.applyIndex >= c.applyTarget.size() && !c.applyWaiting) {
                        int addedCount = 0, skippedCount = 0;
                        {
                            std::scoped_lock lock(c.mutex);
                            addedCount = static_cast<int>(c.cabinLogAdded.size());
                            skippedCount = static_cast<int>(c.cabinLogSkipped.size());
                        }
                        logLine(CABBIRD_CORE_LOG_LEVEL_V1_INFO,
                            "HomeAutomation: seed warehouse refill done: added " + std::to_string(addedCount) +
                            ", skipped " + std::to_string(skippedCount));
                        c.applyStage = 0;
                        c.applyTarget.clear();
                        c.applyCounts.clear();
                        c.applyBusy.store(false);
                    }
                }
            }
            if (readable) {
                std::scoped_lock lock(c.mutex);
                c.warehouseSlots = *snapshot;
            }
        } catch (...) {}
        c.initialized = c.native.owner != 0;
        c.lastError.clear();
        { std::scoped_lock lock(c.mutex); c.reading = reading; }
        return Ok();
    } catch (const std::exception& e) {
        Failure(c, e.what());
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        Failure(c, "Home action failed");
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Update(void* raw, double delta) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        if (c.care) kibo_care_embed::Update(c.care, delta);
        c.mill.Update(c.il2cpp);
        c.workshop.Update(c.il2cpp);
        CabbirdWindowStateV1 state{sizeof(state)};
        if (c.windows->state && Succeeded(c.windows->state(c.windows->user, c.window, &state)) && !state.open) {
            c.visible.store(false);
            c.hotkeys.CancelCapture();
        }
        { std::scoped_lock lock(c.mutex); c.effective = c.settings; }
        c.muteRewards.store(c.muteSetting.load());
        if (!c.voiceSetting.load()) c.voiceMute.Disable();
        c.hotkeys.Update();
        bool active;
        { std::scoped_lock lock(c.mutex); active = c.effective.Active(); }
        const bool voiceChanged = c.voiceRevision.load() != c.voiceHandled.load();
        if (!active && !c.visible.load() && !c.collectRequested.load() && !c.farmRequested.load() &&
            !c.inventoryRequested.load() && !voiceChanged && !c.sellRequest.load() && !c.sellRunning.load() &&
            !c.orderAutoSubmit.load() && !c.orderScanRequest.load() && !c.orderSubmitRequest.load() &&
            !c.orderSubmitting.load() &&
            !c.clearWarehouseRequested.load() && !c.clearBusy.load() && !c.applyBusy.load() && !c.applyWarehouseRequested.load()) return;
        const auto now = std::chrono::steady_clock::now();
        if (now < c.next) return;
        const bool warehouseBusy = c.applyBusy.load() || c.clearBusy.load();
        c.next = now + ((c.sellRunning.load() || c.orderSubmitting.load()) ? std::chrono::milliseconds(60)
                                             : warehouseBusy ? std::chrono::milliseconds(kWarehouseRequestGapMs)
                                                             : std::chrono::milliseconds(400));
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, GameWork, &c));
    } catch (...) { Failure(c, "Home update failed"); }
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        // Every part is cleaned up, even after one of them failed.
        const bool holds = c.hotkeys.ReleaseHolds();
        c.collectRequested.store(false); c.farmRequested.store(false); c.inventoryRequested.store(false); c.sellRequest.store(false); c.sellRunning.store(false);
        c.sellScanRequest.store(false);
        c.orderScanRequest.store(false); c.orderSubmitRequest.store(false); c.orderSubmitting.store(false);
        c.orderInitialScanned.store(false);
        c.orderPendingGuid = 0; c.orderSubmittedCount = 0;
        c.orderNext = c.orderDeadline = c.orderLastBoardReq = c.orderAutoNextPoll = {};
        c.clearWarehouseRequested.store(false);
        c.clearBusy.store(false);
        c.applyWarehouseRequested.store(false);
        c.applyBusy.store(false);
        c.applyStage = 0;
        c.applyWaiting = false;
        c.applyIndex = 0;
        c.clearWaiting = false;
        c.clearStepDeadline = 0;
        c.applyTarget.clear();
        c.applyCounts.clear();
        {
            std::scoped_lock lock(c.mutex);
            c.sellPhase = 0;
            c.sellNext = c.sellDeadline = c.sellCloseUntil = {};
            c.sellNotice.clear();
            c.orderNotice.clear();
            c.orderBoard = {};
            c.orderValid = false;
        }
        const bool hooks = c.mute.Stop();
        const bool voiceHooks = c.voiceMute.Stop();
        bool parts = true;
        const auto clean = [&](auto&& step) { try { step(); } catch (...) { parts = false; } };
        clean([&] { c.native.Clear(); });
        clean([&] { c.mill.Cleanup(); });
        clean([&] { c.workshop.Cleanup(); });
        c.initialized = false;
        return holds && hooks && voiceHooks && parts ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

void DrawSellSection(const CabbirdUiServiceV1* ui, Context& c) {
    if (!ui->separator || !ui->slider_float || !ui->begin_child || !ui->end_child || !ui->text ||
        !ui->button_enabled || !ui->checkbox) return;
    Settings settings;
    std::vector<cabbird::plugins::home::SellEntry> items;
    std::string notice;
    bool valid;
    cabbird::plugins::home_orders::DemandBoard orderBoard;
    std::string orderNotice;
    bool orderValid;
    {
        std::scoped_lock lock(c.mutex);
        settings = c.settings;
        items = c.sellItems;
        notice = c.sellNotice;
        valid = c.sellValid;
        orderBoard = c.orderBoard;
        orderNotice = c.orderNotice;
        orderValid = c.orderValid;
    }
    if (!orderValid && !c.orderInitialScanned.exchange(true)) {
        c.orderScanRequest.store(true);
    }

    // Today's high-priority demand orders
    ui->text(ui->user, StringView(c.text.Text("order.title", "Today's demand orders")));
    const bool orderBusy = c.orderSubmitting.load();
    const bool oneClickActive = c.workshop.IsDemandCraftingActive() && c.orderAutoSubmit.load();
    if (!oneClickActive) {
        const bool canStartDemand = !orderBusy && c.workshop.CanStartDemandGoods();
        if (ui->button_enabled(ui->user, StringView(c.text.Text("order.one_click_start", "Auto-craft & submit demand orders")), 0, 0, canStartDemand)) {
            c.orderAutoSubmit.store(true);
            SaveOrderConfig(c);
            c.orderScanRequest.store(true);
            c.workshop.StartDemandGoods();
        }
    } else {
        if (ui->button_enabled(ui->user, StringView(c.text.Text("order.one_click_stop", "Stop auto-craft & submit")), 0, 0, true)) {
            c.orderAutoSubmit.store(false);
            SaveOrderConfig(c);
            c.workshop.StopDemandGoods();
        }
    }
    if (ui->same_line) ui->same_line(ui->user, 0, 8.f);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("order.scan", "Refresh demand orders")), 0, 0, !orderBusy))
        c.orderScanRequest.store(true);
    int readyCount = 0;
    for (const auto& o : orderBoard.orders) if (o.Ready()) ++readyCount;
    if (ui->same_line) ui->same_line(ui->user, 0, 8.f);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("order.submit", "Submit ready orders")), 0, 0,
            orderValid && readyCount > 0 && !orderBusy))
        c.orderSubmitRequest.store(true);

    std::int32_t autoSub = c.orderAutoSubmit.load() ? 1 : 0;
    if (ui->checkbox(ui->user, StringView(c.text.Text("order.auto_submit", "Auto-submit completed demand orders")), &autoSub)) {
        c.orderAutoSubmit.store(autoSub != 0);
        SaveOrderConfig(c);
    }
    std::int32_t reserveGoods = c.orderReserveGoods.load() ? 1 : 0;
    if (ui->checkbox(ui->user, StringView(c.text.Text("order.reserve_goods", "Reserve demand order quantities during regular sell")), &reserveGoods)) {
        c.orderReserveGoods.store(reserveGoods != 0);
        SaveOrderConfig(c);
    }
    std::int32_t autoSubMat = c.workshop.AutoSubMaterials() ? 1 : 0;
    if (ui->checkbox(ui->user, StringView(c.text.Text("workshop.goods.auto_sub_materials", "Auto-craft missing intermediate materials")), &autoSubMat)) {
        c.workshop.SetAutoSubMaterials(autoSubMat != 0);
    }
    if (!orderNotice.empty()) ui->text(ui->user, StringView(orderNotice));
    if (orderValid && !orderBoard.orders.empty()) {
        for (const auto& order : orderBoard.orders) {
            std::string desc;
            for (const auto& it : order.items) {
                const std::string itemLabel = it.name.empty()
                    ? (std::string(c.text.Text("sell.item_fallback_prefix", "Goods #")) + std::to_string(it.itemId))
                    : it.name;
                desc += (desc.empty() ? "" : " + ") + itemLabel + " " +
                    std::to_string(it.have) + "/" + std::to_string(it.need);
            }
            const auto stateLabel = order.Done()
                ? c.text.Text("order.state.done", "Done")
                : (order.Ready() ? c.text.Text("order.state.ready", "Ready")
                                 : c.text.Text("order.state.short", "Short"));
            const auto rewardStr = std::to_string(order.coinReward);
            const std::string_view rowArgs[]{stateLabel, desc, rewardStr};
            const auto line = c.text.Format("order.row", "[{0}] {1}  +{2}", rowArgs);
            ui->text(ui->user, StringView(line));
        }
    }

    ui->separator(ui->user);
    ui->text(ui->user, StringView(c.text.Text("sell.title", "Auto sell goods")));
    if (ui->button_enabled(ui->user, StringView(c.text.Text("sell.scan", "Scan sellable goods")), 0, 0, !c.sellRunning.load()))
        c.sellScanRequest.store(true);
    if (!valid && notice.empty()) ui->text(ui->user, StringView(c.text.Text("sell.scan_hint", "Click Scan to read the sellable goods list.")));
    ui->text(ui->user, StringView(c.text.Text("sell.hint2", "Sorted by today's change, highest first; tick goods and press Sell the ticked goods now to submit.")));
    if (!notice.empty()) ui->text(ui->user, StringView(notice));
    if (ui->button_enabled(ui->user, StringView(c.text.Text("sell.action", "Sell the ticked goods now")), 0, 0, valid && !c.sellRunning.load()))
        c.sellRequest.store(true);
    const bool listOpen = ui->begin_child(ui->user, StringView("home-auto-sell-list"), 0, 260, 0);
    if (listOpen) {
        for (const auto& item : items) {
            if (item.num <= 0) continue;
            std::int32_t chosen = std::find(settings.sellGoods.begin(), settings.sellGoods.end(), item.id) != settings.sellGoods.end();
            const std::string sign = item.change > 0 ? "+" : "";
            const double factor = static_cast<double>(100 + item.change) / 100.0;
            const long long unit = item.price > 0 ? std::llround(static_cast<double>(item.price) * factor) : 0;
            const long long total = unit * static_cast<long long>(item.num);
            std::string label = item.name + "  x" + std::to_string(item.num);
            if (item.price > 0) {
                const std::string unitText = std::to_string(unit), totalText = std::to_string(total);
                const std::string_view priceArgs[]{unitText, totalText};
                label += c.text.Format("sell.item.prices", "  Unit price today {0}  Estimated total {1}", priceArgs);
            }
            const std::string changeText = sign + std::to_string(item.change) + "%";
            const std::string_view changeArgs[]{changeText};
            label += "  " + c.text.Format("sell.item.change", "Change {0}", changeArgs) + "###home-sell-" + std::to_string(item.id);
            if (ui->checkbox(ui->user, StringView(label), &chosen)) {
                std::scoped_lock lock(c.mutex);
                auto& goods = c.settings.sellGoods;
                auto at = std::find(goods.begin(), goods.end(), item.id);
                if (chosen) { if (at == goods.end()) goods.push_back(item.id); }
                else if (at != goods.end()) goods.erase(at);
                c.config.Queue(Json(c.settings));
            }
        }
    }
    ui->end_child(ui->user);
}

void DrawCabin(Context& c, const CabbirdUiServiceV1* ui) {
    if (!ui->text || !ui->button || !ui->button_enabled || !ui->same_line) return;
    using cabbird::plugins::home::CabinLogEntry;
    using cabbird::plugins::home::WarehouseSlot;
    std::vector<WarehouseSlot> slots;
    std::vector<CabinLogEntry> logAdded, logSkipped;
    {
        std::scoped_lock lock(c.mutex);
        slots = c.warehouseSlots;
        logAdded = c.cabinLogAdded;
        logSkipped = c.cabinLogSkipped;
    }
    const bool busy = c.applyBusy.load() || c.clearBusy.load();
    const auto& text = c.text;
    const auto star = [&](int value) {
        const std::string number = std::to_string(value);
        const std::string_view arguments[]{number};
        return text.Format("cabin.star", "{0} star", arguments);
    };
    const auto joinLog = [&](const std::vector<CabinLogEntry>& list, bool added) {
        if (list.empty()) return std::string(text.Text("cabin.log_none", "None"));
        std::string joined;
        for (const auto& entry : list) {
            const auto& seed = entry.seed;
            const std::string grade = seed.star > 0 ? " " + star(seed.star) : std::string{};
            std::string item = seed.name + grade;
            if (added) {
                item += " ×" + std::to_string(entry.actual);
                if (entry.configured > entry.actual) {
                    const std::string configured = std::to_string(entry.configured);
                    const std::string_view arguments[]{configured};
                    item += text.Format("cabin.log_capped", " (configured {0}, capped by owned)", arguments);
                }
            } else {
                item += " ×" + std::to_string(entry.configured) + std::string(text.Text("cabin.log_missing", " (not in bag)"));
            }
            joined += (joined.empty() ? "" : ", ") + item;
        }
        return joined;
    };
    ui->text(ui->user, StringView(text.Text("cabin.title", "Seed warehouse")));
    // Live view of the game's seed warehouse: 12 cells laid out in two rows of six.
    const bool canTable = ui->begin_table && ui->table_next_row && ui->table_next_column && ui->end_table;
    if (canTable && ui->begin_table(ui->user, StringView("cabin-warehouse-grid"), 6,
            CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
        for (int slot = 0; slot < cabbird::plugins::home::kSeedWarehouseSlots; ++slot) {
            if (slot % 6 == 0) ui->table_next_row(ui->user);
            if (!ui->table_next_column(ui->user)) continue;
            std::string cell = std::to_string(slot + 1) + ".";
            if (static_cast<std::size_t>(slot) < slots.size()) {
                const auto& entry = slots[static_cast<std::size_t>(slot)];
                cell += " " + entry.name;
                if (entry.star > 0) cell += " " + star(entry.star);
                cell += " ×" + std::to_string(entry.count);
            } else {
                cell += " " + std::string(text.Text("cabin.slot_empty", "Empty"));
            }
            ui->text(ui->user, StringView(cell));
        }
        ui->end_table(ui->user);
    } else {
        std::string row;
        for (int slot = 0; slot < cabbird::plugins::home::kSeedWarehouseSlots; ++slot) {
            if (slot % 6 == 0 && slot > 0) { ui->text(ui->user, StringView(row)); row.clear(); }
            std::string cell = std::to_string(slot + 1) + ".";
            if (static_cast<std::size_t>(slot) < slots.size()) {
                const auto& entry = slots[static_cast<std::size_t>(slot)];
                cell += " " + entry.name;
                if (entry.star > 0) cell += " " + star(entry.star);
                cell += " ×" + std::to_string(entry.count);
            } else {
                cell += " " + std::string(text.Text("cabin.slot_empty", "Empty"));
            }
            row += (row.empty() ? "" : "  |  ") + cell;
        }
        if (!row.empty()) ui->text(ui->user, StringView(row));
    }
    if (ui->button_enabled(ui->user, StringView(text.Text("cabin.start", "Start")), 0, 0, !busy))
        c.applyWarehouseRequested.store(true);
    if (busy) {
        ui->same_line(ui->user, 0, -1);
        ui->text(ui->user, StringView(text.Text("cabin.applying", "Writing the seed warehouse...")));
    }
    if (ui->separator) ui->separator(ui->user);
    ui->text(ui->user, StringView(text.Text("cabin.log", "Seed warehouse log")));
    ui->text(ui->user, StringView(std::string(text.Text("cabin.log_added", "Added: ")) + joinLog(logAdded, true)));
    ui->text(ui->user, StringView(std::string(text.Text("cabin.log_failed", "Failed: ")) + joinLog(logSkipped, false)));
}


std::string SeedGroupName(const std::string& name) {
    static constexpr std::array<std::string_view, 5> prefixes{  // i18n-data: seed quality prefixes in game item names
        "普通", "优质", "卓越", "完美", "臻品"};  // i18n-data: seed quality prefixes in game item names
    for (const auto prefix : prefixes)
        if (name.size() > prefix.size() && name.compare(0, prefix.size(), prefix.data(), prefix.size()) == 0)
            return name.substr(prefix.size());
    return name;
}

template<class Features, class Farming, class Care>
void DrawHomeTabs(Context& c, const CabbirdUiServiceV1* ui, Features&& features, Farming&& farming, Care&& care) {
    if (!ui->begin_tab_bar || !ui->end_tab_bar || !ui->begin_tab_item || !ui->end_tab_item) return;
    if (!ui->begin_tab_bar(ui->user, StringView("home-automation-tabs"), 0)) return;
    struct EndBar { const CabbirdUiServiceV1* ui; ~EndBar() { ui->end_tab_bar(ui->user); } } bar{ui};
    const auto tab = [&](std::string title, auto&& body) {
        const auto label = title + "###" + title;
        if (ui->begin_tab_item(ui->user, StringView(label), nullptr, 0, 1)) {
            struct EndItem { const CabbirdUiServiceV1* ui; ~EndItem() { ui->end_tab_item(ui->user); } } item{ui};
            body();
        }
    };
    tab(std::string(c.text.Text("tab.features", "Features")), features);
    tab(std::string(c.text.Text("mill.title", "Stone mill")), [&] { c.mill.Draw(ui); });
    tab(std::string(c.text.Text("tab.farming", "Farming")), farming);
    tab(std::string(c.text.Text("workshop.title", "Workshop")), [&] { c.workshop.Draw(ui); });
    tab(std::string(c.text.Text("tab.care", "Kibo petting")), care);
    tab(std::string(c.text.Text("tab.auto-sell", "Auto sell")), [&] { DrawSellSection(ui, c); });
    bool hotkeysDrawn{};
    tab(std::string(c.text.Text("hotkeys.title", "Hotkeys")), [&] { hotkeysDrawn = true; c.hotkeys.Draw(ui, false); });
    if (!hotkeysDrawn) c.hotkeys.CancelCapture();
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.workshop.FlushOutbox();
        if (!ui || ui->struct_size < sizeof(*ui) || !ui->checkbox || !ui->button_enabled || !ui->text) return;
        const WindowFrame frame(c.windows, c.window);
        c.visible.store(static_cast<bool>(frame));
        if (!frame) {
            c.hotkeys.CancelCapture();
            if (c.care) kibo_care_embed::WindowHidden(*c.care);
            return;
        }
        bool careDrawn{};
        DrawHomeTabs(c, ui,
            [&] {
                Settings settings;
                Reading reading;
                { std::scoped_lock lock(c.mutex); settings = c.settings; reading = c.reading; }
                const auto toggle = [&](const char* key, const char* fallback, bool Settings::* member) {
                    std::int32_t selected = settings.*member;
                    if (ui->checkbox(ui->user, StringView(c.text.Text(key, fallback)), &selected))
                        SetToggle(c, member, selected != 0, false);
                };
                toggle("settings.ranch", "Auto collect ranch", &Settings::ranch);
                toggle("settings.collect", "Auto collect home rewards", &Settings::collect);
                std::int32_t mute = c.muteSetting.load();
                if (ui->checkbox(ui->user, StringView(c.text.Text("settings.mute", "No reward or EXP popups when claiming")), &mute))
                    SetMute(c, mute != 0, false);
                if (mute && c.muteFailed.load()) {
                    ui->text(ui->user, StringView(c.text.Text("mute.failed", "Reward or EXP popups cannot be muted; check the log")));
                } else if (mute) {
                    const auto blocked = std::to_string(cabbird::plugins::home::MuteWindow::Blocked());
                    const std::string_view argument[]{blocked};
                    ui->text(ui->user, StringView(c.text.Format("mute.count", "Reward windows muted: {0}", argument)));
                    const auto experience = std::to_string(cabbird::plugins::home::MuteWindow::ExperienceBlocked());
                    const std::string_view experienceArgument[]{experience};
                    ui->text(ui->user, StringView(c.text.Format("mute.exp_count", "Home EXP popups muted: {0}", experienceArgument)));
                }
                if (ui->button_enabled(ui->user, StringView(c.text.Text("action.collect", "Collect home rewards")), 0, 0, reading.valid))
                    c.collectRequested.store(true);
                if (reading.valid) {
                    const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::system_clock::now().time_since_epoch()).count();
                    if (reading.ranchDrops || reading.eggs) {
                        const auto drops = std::to_string(reading.ranchDrops), eggs = std::to_string(reading.eggs);
                        const std::string_view arguments[]{drops, eggs};
                        ui->text(ui->user, StringView(c.text.Format("ranch.counts", "Ranch drops {0} / Eggs {1}", arguments)));
                    }
                    for (const auto& product : reading.production) {
                        const auto amount = std::to_string(product.amount), total = std::to_string(product.total);
                        auto status = product.claimable ? std::string(c.text.Text("production.claimable", "Ready to collect")) : std::string{};
                        if (status.empty()) {
                            if (product.finish) {
                                const auto remaining = product.finish > static_cast<std::uint64_t>(now) ? product.finish - now : 0;
                                char display[48]{};
                                std::snprintf(display, sizeof(display), "%llu:%02llu:%02llu", remaining / 3600,
                                    (remaining / 60) % 60, remaining % 60);
                                status = display;
                            } else status = c.text.Text("production.active", "Producing");
                        }
                        const std::string_view arguments[]{product.name, amount, total, status};
                        ui->text(ui->user, StringView(c.text.Format("production.row", "{0} / {1} of {2} / {3}", arguments)));
                    }
                }
                if (reading.failed) ui->text(ui->user,
                    StringView(c.text.Text("action.failed", "Cannot run home actions; check the log")));
            },
            [&] {
                Settings settings;
                Reading reading;
                std::set<std::string> seedGroupsOpen;
                { std::scoped_lock lock(c.mutex); settings = c.settings; reading = c.reading; seedGroupsOpen = c.seedGroupsOpen; }
                const auto toggle = [&](const char* key, const char* fallback, bool Settings::* member) {
                    std::int32_t selected = settings.*member;
                    if (ui->checkbox(ui->user, StringView(c.text.Text(key, fallback)), &selected))
                        SetToggle(c, member, selected != 0, false);
                };
                toggle("settings.water", "Auto water", &Settings::water);
                toggle("settings.harvest", "Auto harvest", &Settings::harvest);
                std::int32_t replantOn = settings.replant ? 1 : 0;
                if (ui->checkbox(ui->user, StringView(c.text.Text("settings.replant", "Auto replant")), &replantOn))
                    SetToggle(c, &Settings::replant, replantOn != 0, false);
                ui->same_line(ui->user, 0, -1);
                if (ui->button_enabled(ui->user, StringView(c.text.Text("settings.clear_seed_warehouse", "Clear seed warehouse")), 0, 0,
                        !c.clearBusy.load() && !c.applyBusy.load()))
                    c.clearWarehouseRequested.store(true);
                if (settings.replant) {
                    std::vector<cabbird::plugins::home::SeedOption> options;
                    std::vector<int> selected, quantities;
                    {
                        std::scoped_lock lock(c.mutex);
                        options = c.seedOptions;
                        selected = c.settings.replantSeeds;
                        quantities = c.settings.replantCounts;
                    }
                    ui->text(ui->user, StringView(c.text.Text("settings.replant_seeds_hint",
                        "Fixed replant: enter how many to replant for each seed (0 or empty = not used; used in the order entered; all 0 = original automatic choice)")));
                    const std::string foldLabel = c.replantSeedsExpanded
                        ? c.text.Text("settings.replant_seeds_collapse", "Collapse seed settings")
                        : c.text.Text("settings.replant_seeds_expand", "Expand seed settings");
                    if (ui->button(ui->user, StringView(foldLabel), 0, 0))
                        c.replantSeedsExpanded = !c.replantSeedsExpanded;
                    if (c.replantSeedsExpanded) {
                    std::vector<std::pair<std::string, std::vector<cabbird::plugins::home::SeedOption>>> groups;
                    for (const auto& option : options) {
                        const auto group = SeedGroupName(option.name);
                        auto at = std::find_if(groups.begin(), groups.end(),
                            [&](const auto& entry) { return entry.first == group; });
                        if (at == groups.end()) {
                            groups.push_back({group, {}});
                            at = std::prev(groups.end());
                        }
                        at->second.push_back(option);
                    }
                    for (const auto& [group, members] : groups) {
                        const auto picked = std::count_if(members.begin(), members.end(), [&](const auto& option) {
                            return std::find(selected.begin(), selected.end(), option.itemId) != selected.end();
                        });
                        std::string label = group + " (" + std::to_string(picked) + "/" + std::to_string(members.size()) + ")";
                        label += seedGroupsOpen.count(group) ? " ▲##farm-seed-group-" : " ▼##farm-seed-group-";
                        label += group;
                        if (ui->button(ui->user, StringView(label), 0, 0)) {
                            {
                                std::scoped_lock lock(c.mutex);
                                if (c.seedGroupsOpen.count(group)) c.seedGroupsOpen.erase(group);
                                else c.seedGroupsOpen.insert(group);
                            }
                            if (seedGroupsOpen.count(group)) seedGroupsOpen.erase(group);
                            else seedGroupsOpen.insert(group);
                        }
                        if (!seedGroupsOpen.count(group)) continue;
                        for (const auto& option : members) {
                            const auto at = std::find(selected.begin(), selected.end(), option.itemId);
                            const int quantity = at != selected.end() &&
                                    static_cast<std::size_t>(at - selected.begin()) < quantities.size()
                                ? quantities[static_cast<std::size_t>(at - selected.begin())] : 0;
                            ui->text(ui->user, StringView(option.name + " ×" + std::to_string(option.count)));
                            ui->same_line(ui->user, 0, -1);
                            const auto textOf = [](const std::string& value) {
                                const auto end = value.find('\0');
                                return end == std::string::npos ? value : value.substr(0, end);
                            };
                            auto& buffer = c.replantInputs[option.itemId];
                            auto& seen = c.replantSeen[option.itemId];
                            if (buffer.empty()) {
                                buffer.assign(quantity > 0 ? std::to_string(quantity) : std::string{});
                                buffer.resize(16, '\0');
                                seen = textOf(buffer);
                            }
                            if (ui->input_text && ui->set_next_item_width) {
                                ui->set_next_item_width(ui->user, 56);
                                ui->input_text(ui->user, StringView("##farm-seed-qty-" + std::to_string(option.itemId)),
                                    buffer.data(), buffer.size(), CABBIRD_UI_TEXT_INPUT_V1_DIGITS);
                                const std::string text = textOf(buffer);
                                if (text != seen) {
                                    seen = text;
                                    unsigned value = 0;
                                    for (const char ch : text) {
                                        if (ch < '0' || ch > '9') continue;
                                        const auto next = static_cast<std::uint64_t>(value) * 10ULL +
                                            static_cast<unsigned>(ch - '0');
                                        value = static_cast<unsigned>(std::min<std::uint64_t>(next, 999999999ULL));
                                    }
                                    SetReplantQuantity(c, option.itemId, static_cast<int>(value));
                                }
                            } else if (ui->input_uint32) {
                                std::uint32_t value = static_cast<std::uint32_t>(std::max(quantity, 0));
                                if (ui->input_uint32(ui->user, StringView("##farm-seed-qty-" + std::to_string(option.itemId)), &value, 1, 10))
                                    SetReplantQuantity(c, option.itemId, static_cast<int>(std::min<std::uint32_t>(value, 999999999u)));
                            }
                        }
                    }
                    }
                    if (options.empty())
                        ui->text(ui->user, StringView(c.text.Text("settings.replant_seeds_empty", "No seeds in the bag")));
                    if (ui->separator) ui->separator(ui->user);
                    DrawCabin(c, ui);
                }
                std::int32_t voice = c.voiceSetting.load();
                if (ui->checkbox(ui->user, StringView(c.text.Text("settings.harvest-voice", "Mute automatic harvest voices")), &voice))
                    SetHarvestVoice(c, voice != 0);
                if (voice && c.voiceFailed.load())
                    ui->text(ui->user, StringView(c.text.Text("voice.failed", "Automatic harvest voices cannot be muted; check the log")));
                if (ui->button_enabled(ui->user, StringView(c.text.Text("action.farm", "Water, harvest and replant")), 0, 0, reading.valid))
                    c.farmRequested.store(true);
                if (ui->button_enabled(ui->user, StringView(c.text.Text("action.inventory", "Plant the most abundant inventory seed")), 0, 0, reading.valid))
                    c.inventoryRequested.store(true);
                if (reading.valid) {
                    std::array<std::string, 4> counts;
                    std::array<std::string_view, 4> countArguments;
                    for (std::size_t i{}; i < counts.size(); ++i) {
                        counts[i] = std::to_string(reading.crops[i]);
                        countArguments[i] = counts[i];
                    }
                    ui->text(ui->user, StringView(c.text.Format("farm.counts",
                        "Growing {0} / Dry {1} / Ready {2} / Empty {3}", countArguments)));
                    if (reading.nextCrop) {
                        const auto now = std::chrono::duration_cast<std::chrono::seconds>(
                            std::chrono::system_clock::now().time_since_epoch()).count();
                        const auto remaining = reading.nextCrop > static_cast<std::uint64_t>(now) ? reading.nextCrop - now : 0;
                        char display[48]{};
                        std::snprintf(display, sizeof(display), "%llu:%02llu:%02llu", remaining / 3600,
                            (remaining / 60) % 60, remaining % 60);
                        const std::string_view argument[]{std::string_view(display)};
                        ui->text(ui->user, StringView(c.text.Format("farm.next", "Next crop: {0}", argument)));
                    }
                }
                if (reading.failed) ui->text(ui->user,
                    StringView(c.text.Text("action.failed", "Cannot run home actions; check the log")));
            },
            [&] {
                careDrawn = true;
                if (c.care) kibo_care_embed::DrawTab(*c.care, ui);
            });
        if (!careDrawn && c.care) kibo_care_embed::WindowHidden(*c.care);
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto invocation = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = invocation && invocation.get()->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? invocation.get() : nullptr;
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->begin || !c->windows->end || !c->lifecycle ||
            !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto boolean = Json{{"type", "boolean"}};
        auto configured = c->config.Bind(host, "home-automation-settings", ObjectSchema({
            {"water", boolean}, {"harvest", boolean}, {"replant", boolean},
            {"ranch", boolean}, {"collect", boolean}, {"autoSell", boolean},
            {"sellChange", {{"type", "integer"}, {"minimum", 0}, {"maximum", 100}}},
            {"sellGoods", {{"type", "array"}, {"maxItems", 2000}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2147483647}}}}},
            {"replantSeeds", {{"type", "array"}, {"maxItems", 1000}, {"items", {{"type", "integer"}, {"minimum", 1}, {"maximum", 2147483647}}}}},
            {"replantCounts", {{"type", "array"}, {"maxItems", 1000}, {"items", {{"type", "integer"}, {"minimum", 0}, {"maximum", 999999999}}}}}}));
        if (!Succeeded(configured)) return configured;
        try {
            if (const auto saved = c->config.Read()) {
                c->settings = saved->get<Settings>();
                // Keep the two replant arrays aligned; old configs without quantities keep only
                // entries that have a positive amount (none => old automatic choice).
                auto& ids = c->settings.replantSeeds;
                auto& counts = c->settings.replantCounts;
                counts.resize(ids.size(), 0);
                std::vector<int> keptIds, keptCounts;
                std::size_t dropped = 0;
                for (std::size_t i = 0; i < ids.size(); ++i) {
                    if (counts[i] <= 0) { ++dropped; continue; }
                    keptIds.push_back(ids[i]);
                    keptCounts.push_back(counts[i]);
                }
                if (dropped > 0 && keptIds.empty())
                    c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                        StringView("HomeAutomation: fixed-replant seeds from an older config had no quantities; cleared, please enter quantities again"));
                ids = std::move(keptIds);
                counts = std::move(keptCounts);
            }
        } catch (...) { c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            StringView("HomeAutomation: invalid saved settings; using defaults")); }
        c->effective = c->settings;
        configured = c->muteConfig.Bind(host, "home-automation-reward-windows", ObjectSchema({{"mute", boolean}}));
        if (!Succeeded(configured)) return configured;
        try { if (const auto saved = c->muteConfig.Read()) c->muteSetting.store(saved->at("mute").get<bool>()); } catch (...) {}
        configured = c->voiceConfig.Bind(host, "home-automation-harvest-voice", ObjectSchema({{"mute", boolean}}));
        if (!Succeeded(configured)) return configured;
        try { if (const auto saved = c->voiceConfig.Read()) c->voiceSetting.store(saved->at("mute").get<bool>()); } catch (...) {}
        configured = c->orderConfig.Bind(host, "home-automation-demand-orders", ObjectSchema({
            {"autoSubmit", boolean}, {"reserveGoods", boolean}}));
        if (!Succeeded(configured)) return configured;
        try {
            if (const auto saved = c->orderConfig.Read()) {
                c->orderAutoSubmit.store(saved->at("autoSubmit").get<bool>());
                c->orderReserveGoods.store(saved->at("reserveGoods").get<bool>());
            }
        } catch (...) {}
        const auto hookService = Query<CabbirdUnityMethodHookServiceV1>(host, CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID);
        c->mute.Bind(hookService);
        c->voiceMute.Bind(hookService);
        std::size_t size{};
        configured = c->core->plugin_directory(c->core->user, nullptr, &size);
        if (!Succeeded(configured) && configured.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return configured;
        std::string directory(size, '\0');
        configured = c->core->plugin_directory(c->core->user, directory.data(), &size);
        if (!Succeeded(configured)) return configured;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        home_names::Shared().Load(std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()), directory.size())) / "assets" / "names.json");
        home_names::Shared().SetLocale(c->text.Locale());
        configured = c->mill.Bind(host, c->text, c->core);
        if (!Succeeded(configured)) return configured;
        configured = c->workshop.Bind(host, c->text, c->core);
        if (!Succeeded(configured)) return configured;
        configured = BindHotkeys(*c, host);
        if (!Succeeded(configured)) return configured;
        configured = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(configured)) return configured;
        void* careRaw{};
        const auto careStatus = kibo_care_embed::Load(host, &careRaw);
        if (!Succeeded(careStatus)) {
            static_cast<void>(c->lifecycle->unregister_stop_cleanup(c->lifecycle->user, c->cleanup));
            return careStatus;
        }
        c->care = static_cast<kibo_care_embed::Context*>(careRaw);
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", "Home Automation");
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("home-automation");
        spec.title = StringView(title);
        spec.initial_width = 480; spec.initial_height = 520;
        spec.minimum_width = 100; spec.minimum_height = 100;
        spec.maximum_width = 8192; spec.maximum_height = 8192; spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) {
            c.running.store(true);
            c.voiceRevision.fetch_add(2);  // reconcile the saved voice preference once the worker runs
            if (c.care) {
                const auto careStatus = kibo_care_embed::Start(c.care);
                if (!Succeeded(careStatus)) {
                    c.running.store(false);
                    static_cast<void>(c.windows->release_window(c.windows->user, c.window));
                    c.window = {};
                    return careStatus;
                }
            }
        }
        return status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        bool careStopped = true;
        if (c.care) {
            careStopped = Succeeded(kibo_care_embed::Stop(c.care, 0));
        }
        const bool hotkeysSaved = c.hotkeys.Stop();
        const bool saved = c.config.Stop();
        const bool muteSaved = c.muteConfig.Stop();
        const bool voiceSaved = c.voiceConfig.Stop();
        const bool orderSaved = c.orderConfig.Stop();
        const bool millSaved = c.mill.Stop();
        const bool workshopSaved = c.workshop.Stop();
        if (c.initialized || !careStopped || !hotkeysSaved || !saved || !muteSaved || !voiceSaved || !orderSaved || !millSaved || !workshopSaved) return Status(CABBIRD_STATUS_V1_FAILED);
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.cleanup = {};
        }
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return status;
            c.window = {};
        }
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        if (c.care) {
            kibo_care_embed::Unload(c.care);
            c.care = nullptr;
        }
        delete &c;
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("cabbird.home-automation"), StringView("Home Automation"),
        StringView("Cabbird / Sakuya / YuFermion (Kibo Care)"), StringView("1.5.0"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}

// Applied Energistics 2 (AE2-inspired) home crafting planner and order terminal.
// Reads owned production buildings, unlocked recipes, bag/wallet stock, and queues on the Game domain;
// computes multi-tier crafting plans with Low-to-High or High-to-Low star ingredient policies and
// displays material consumption/remaining/missing previews before dispatching orders bottom-up.
#include "home_bridge.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/profile.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/il2cpp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace cabbird::plugins::ae2 {
struct Settings {
    int starPolicy{0};        // 0: LowToHigh, 1: HighToLow
    int facilityPriority{1};  // 0: LowTierFirst, 1: HighTierFirst
    int useInFlight{1};       // 1: reuse in-flight building output for intermediates
    int autoCollect{1};       // 1: automatically collect completed production queues
    int category{0};          // 0: All, 1: Cook, 2: Mill, 3: Goods, 4: Material
    float interval{2.0f};
    float confirmWait{5.0f};
    bool operator==(const Settings&) const = default;
};
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(Settings, starPolicy, facilityPriority, useInFlight, autoCollect, category, interval, confirmWait)
} // namespace cabbird::plugins::ae2

namespace {
using namespace cabbird::plugins;
using namespace cabbird::plugins::ae2;
using cabbird::sdk::Host;
using cabbird::sdk::Localizer;
using cabbird::sdk::Ok;
using cabbird::sdk::StringView;
using cabbird::sdk::Succeeded;

constexpr auto kPluginId = "cabbird.applied-energistics-2";
constexpr auto kPluginName = "Applied Energistics 2";
constexpr auto kPluginAuthor = "EeeMaoY";
constexpr auto kPluginVersion = "0.1.0";
constexpr std::size_t kMaxLogLines = 80;
constexpr std::size_t kFilterBufSize = 96;

struct TargetKey {
    bool isAutoMultiStar{};
    int targetItem{};
    int recipeId{};
    RecipeKind kind{RecipeKind::Normal};
    bool operator==(const TargetKey&) const = default;
};

struct TargetEntry {
    bool isAutoMultiStar{};
    int targetItem{};
    int recipeId{};
    RecipeKind kind{RecipeKind::Normal};
    Category category{Category::Material};
    int quality{};
    int rarity{};
    int gameOrder{};
    std::string name;
    std::string buildingTag;
    std::vector<std::string> buildingTags;
    std::vector<int> availableQualities;

    TargetKey Key() const noexcept { return {isAutoMultiStar, targetItem, recipeId, kind}; }
};

enum class CmdKind { Refresh, StartPlan, StopPlan };
struct Command {
    CmdKind kind{};
    CraftPlan plan;
};

struct Snapshot {
    bool scanned{};
    bool running{};
    ExecOutcome lastOutcome{ExecOutcome::Idle};
    Catalog catalog;
    std::vector<BuildingStatus> buildings;
    std::vector<StepProgress> progress;
    std::string error;
    std::deque<std::string> log;
    std::uint64_t version{};
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}

    Localizer text;
    ConfigStore config;
    native::Cache metadata;
    HomeBridge bridge;
    OrderExecutor executor;
    Layout layout{};
    std::string layoutError;

    const CabbirdCoreServiceV1* core{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    CabbirdGenerationHandleV1 window{};
    CabbirdGenerationHandleV1 cleanup{};
    std::atomic_bool active{};
    std::atomic_bool initialScanPending{true};

    // Shared across Game/Render under mutex
    std::mutex mutex;
    Settings settings;
    std::vector<Command> inbox;
    Snapshot shared;

    // Game-domain state
    Snapshot local;
    std::vector<Command> work;
    Clock::time_point nextTick{};

    // Render-domain UI state
    Snapshot uiSnap;
    std::uint64_t uiSnapVersion{};
    std::vector<TargetEntry> targets;
    int selectedTargetIdx{-1};
    std::optional<TargetKey> selectedKey;
    int selectedQuality{0};  // 0 = Auto (by StarPolicy), 1..5 = specific star
    std::string materialBuildingFilter;  // empty = all buildings under Material category
    std::uint32_t targetUnits{1};
    std::uint32_t maxCraftable{0};
    char searchBuf[kFilterBufSize]{};
    CraftPlan previewPlan;
    bool previewDirty{true};
};

bool ValidSettings(const Settings& s) noexcept {
    return (s.starPolicy == 0 || s.starPolicy == 1) &&
           (s.facilityPriority == 0 || s.facilityPriority == 1) &&
           Toggle(s.useInFlight) && Toggle(s.autoCollect) &&
           s.category >= 0 && s.category <= 4 &&
           Range(s.interval, 1.0, 30.0) && Range(s.confirmWait, 2.0, 30.0);
}

Json SettingsSchema() {
    return ObjectSchema({
        {"starPolicy", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}},
        {"facilityPriority", {{"type", "integer"}, {"minimum", 0}, {"maximum", 1}}},
        {"useInFlight", ToggleSchema()},
        {"autoCollect", ToggleSchema()},
        {"category", {{"type", "integer"}, {"minimum", 0}, {"maximum", 4}}},
        {"interval", NumberSchema(1.0, 30.0)},
        {"confirmWait", NumberSchema(2.0, 30.0)}
    });
}

std::string BuildingLabel(const Localizer& text, const std::string& tag) {
    if (tag == "mill") return text.Text("building.mill", "Stone Mill");
    if (tag == "cook") return text.Text("building.cook", "Cooking Pot");
    if (tag == "workbench") return text.Text("building.workbench", "Workbench");
    if (tag == "studio") return text.Text("building.studio", "Studio");
    if (tag == "furnace") return text.Text("building.furnace", "Furnace");
    if (tag == "tannery") return text.Text("building.tannery", "Tannery");
    if (tag == "textile") return text.Text("building.textile", "Textile");
    if (tag == "smelt") return text.Text("building.smelt", "Smelter");
    if (tag == "element_furnace") return text.Text("building.element_furnace", "Element Furnace");
    if (tag == "resonance") return text.Text("building.resonance", "Resonance Altar");
    if (tag == "alchemy") return text.Text("building.alchemy", "Alchemy Table");
    return tag;
}

std::string StarSuffix(const Localizer& text, int quality) {
    if (quality <= 0) return {};
    const auto qStr = std::to_string(quality);
    const std::string_view args[]{qStr};
    return " [" + text.Format("common.star", "{0}*", args) + "]";
}

void PushLog(Context& c, std::string line) {
    const auto now = std::time(nullptr);
    std::tm tm{};
    char stamp[16]{};
    if (localtime_s(&tm, &now) == 0 && std::strftime(stamp, sizeof(stamp), "%H:%M:%S  ", &tm) > 0) {
        line.insert(0, stamp);
    }
    c.local.log.push_back(std::move(line));
    while (c.local.log.size() > kMaxLogLines) c.local.log.pop_front();
}

void RebuildTargetList(Context& c) {
    c.targets.clear();
    // Group multi-star cooking and mill recipes by (kind, recipeId) so the player can pick
    // either Auto (star-policy driven) or a specific star grade.
    std::map<std::pair<int, int>, TargetEntry> grouped;
    std::vector<TargetEntry> singles;

    for (const auto& r : c.uiSnap.catalog.recipes) {
        if (r.locked) continue;
        if (r.kind == RecipeKind::Cook || r.kind == RecipeKind::Mill) {
            auto key = std::make_pair(static_cast<int>(r.kind), r.recipeId);
            auto& entry = grouped[key];
            if (entry.recipeId == 0) {
                entry.isAutoMultiStar = true;
                entry.recipeId = r.recipeId;
                entry.kind = r.kind;
                entry.category = r.category;
                entry.rarity = r.rarity;
                entry.gameOrder = r.gameOrder;
                entry.name = r.name;
                entry.buildingTag = r.buildingTag;
                entry.buildingTags = r.buildingTags;
            } else {
                entry.rarity = std::min(entry.rarity, r.rarity);
                entry.gameOrder = std::min(entry.gameOrder, r.gameOrder);
                for (const auto& tag : r.buildingTags) {
                    if (std::find(entry.buildingTags.begin(), entry.buildingTags.end(), tag) == entry.buildingTags.end()) {
                        entry.buildingTags.push_back(tag);
                    }
                }
            }
            if (r.quality > 0 &&
                std::find(entry.availableQualities.begin(), entry.availableQualities.end(), r.quality) ==
                    entry.availableQualities.end()) {
                entry.availableQualities.push_back(r.quality);
            }
        } else {
            TargetEntry e;
            e.isAutoMultiStar = false;
            e.targetItem = r.outputItem;
            e.recipeId = r.recipeId;
            e.kind = r.kind;
            e.category = r.category;
            e.quality = r.quality;
            e.rarity = r.rarity;
            e.gameOrder = r.gameOrder;
            e.name = r.name;
            e.buildingTag = r.buildingTag;
            e.buildingTags = r.buildingTags;
            if (e.buildingTags.empty() && !e.buildingTag.empty()) e.buildingTags.push_back(e.buildingTag);
            singles.push_back(std::move(e));
        }
    }

    for (auto& [k, e] : grouped) {
        std::sort(e.availableQualities.begin(), e.availableQualities.end());
        if (e.availableQualities.size() <= 1) {
            // Single-quality dish or mill product: treat as exact item target.
            for (const auto& r : c.uiSnap.catalog.recipes) {
                if (!r.locked && r.kind == e.kind && r.recipeId == e.recipeId) {
                    e.isAutoMultiStar = false;
                    e.targetItem = r.outputItem;
                    e.quality = r.quality;
                    break;
                }
            }
        }
        c.targets.push_back(std::move(e));
    }
    for (auto& e : singles) c.targets.push_back(std::move(e));

    std::sort(c.targets.begin(), c.targets.end(), [](const TargetEntry& a, const TargetEntry& b) {
        if (a.rarity != b.rarity) return a.rarity < b.rarity;
        if (a.gameOrder != b.gameOrder) return a.gameOrder < b.gameOrder;
        return a.recipeId < b.recipeId;
    });

    if (c.selectedKey.has_value()) {
        int restored = -1;
        for (int i = 0; i < static_cast<int>(c.targets.size()); ++i) {
            if (c.targets[static_cast<std::size_t>(i)].Key() == *c.selectedKey) {
                restored = i;
                break;
            }
        }
        c.selectedTargetIdx = restored;
        if (restored < 0) {
            c.selectedKey.reset();
            c.selectedQuality = 0;
        }
    } else if (c.selectedTargetIdx >= static_cast<int>(c.targets.size())) {
        c.selectedTargetIdx = c.targets.empty() ? -1 : 0;
        c.selectedQuality = 0;
    }
    c.previewDirty = true;
}

void RecomputePreview(Context& c, const Settings& s) {
    c.previewPlan = {};
    c.maxCraftable = 0;
    c.previewDirty = false;
    if (c.selectedTargetIdx < 0 || c.selectedTargetIdx >= static_cast<int>(c.targets.size())) return;

    const auto& entry = c.targets[static_cast<std::size_t>(c.selectedTargetIdx)];
    PlanRequest req;
    req.starPolicy = s.starPolicy == 1 ? StarPolicy::HighToLow : StarPolicy::LowToHigh;
    req.useInFlight = s.useInFlight != 0;

    if (entry.isAutoMultiStar) {
        if (c.selectedQuality == 0) {
            req.autoRecipeId = entry.recipeId;
            req.autoKind = entry.kind;
        } else {
            for (const auto& r : c.uiSnap.catalog.recipes) {
                if (!r.locked && r.kind == entry.kind && r.recipeId == entry.recipeId && r.quality == c.selectedQuality) {
                    req.targetItem = r.outputItem;
                    break;
                }
            }
        }
    } else {
        req.targetItem = entry.targetItem;
    }

    const auto maxUnits = ComputeMaxCraftable(c.uiSnap.catalog, req, 100000);
    c.maxCraftable = static_cast<std::uint32_t>(std::clamp<std::int64_t>(maxUnits, 0, 100000));

    if (c.maxCraftable == 0) {
        c.targetUnits = 0;
        req.units = 1;
        c.previewPlan = BuildPlan(c.uiSnap.catalog, req);
        return;
    }

    if (c.targetUnits > c.maxCraftable) {
        c.targetUnits = c.maxCraftable;
    } else if (c.targetUnits == 0) {
        c.targetUnits = 1;
    }

    req.units = static_cast<std::int64_t>(c.targetUnits);
    c.previewPlan = BuildPlan(c.uiSnap.catalog, req);
}

// ------------------------------------------------------------------------------------------------
// Game domain

CabbirdStatusV1 CABBIRD_CALL RunGameWork(void* user, const CabbirdIl2CppApiV2* api) noexcept {
    if (!user || !api) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    auto& c = *static_cast<Context*>(user);
    try {
        native::Runtime r(*api, &c.metadata);
        Settings s;
        {
            std::scoped_lock lock(c.mutex);
            s = c.settings;
        }

        bool needFullScan = false;
        bool needBuildingRefresh = false;
        for (const auto& cmd : c.work) {
            if (cmd.kind == CmdKind::Refresh) {
                needFullScan = true;
            } else if (cmd.kind == CmdKind::StopPlan) {
                if (c.executor.Active()) {
                    c.executor.Reset();
                    PushLog(c, c.text.Text("log.stopped", "Crafting plan stopped"));
                }
                c.local.running = false;
                c.local.lastOutcome = ExecOutcome::Idle;
                needFullScan = true;
            } else if (cmd.kind == CmdKind::StartPlan) {
                if (c.executor.Begin(cmd.plan)) {
                    c.local.running = true;
                    c.local.lastOutcome = ExecOutcome::Idle;
                    c.nextTick = {};
                    const auto stepsStr = std::to_string(cmd.plan.steps.size());
                    const std::string_view args[]{stepsStr};
                    PushLog(c, c.text.Format("log.started", "Started crafting plan ({0} steps)", args));
                }
            }
        }
        c.work.clear();

        if (c.executor.Active() && Clock::now() >= c.nextTick) {
            const auto tick = c.executor.Tick(r, c.layout, s.autoCollect != 0, static_cast<double>(s.confirmWait),
                                              s.facilityPriority == 1);
            c.local.lastOutcome = tick.outcome;
            if (tick.collected > 0) {
                const auto cnt = std::to_string(tick.collected);
                const std::string_view args[]{cnt};
                PushLog(c, c.text.Format("log.collected", "Collected {0} building queues", args));
            }
            if (!tick.sentName.empty() && tick.sentUnits > 0) {
                const auto u = std::to_string(tick.sentUnits);
                const std::string_view args[]{tick.sentName, u};
                PushLog(c, c.text.Format("log.ordered", "Ordered {0} x{1}", args));
            }
            if (!tick.refusedName.empty()) {
                const std::string_view args[]{tick.refusedName};
                PushLog(c, c.text.Format("log.refused", "Order refused or timed out: {0}", args));
            }
            if (tick.outcome == ExecOutcome::Done) {
                PushLog(c, c.text.Text("log.done", "All crafting steps completed"));
                c.local.running = false;
                needFullScan = true;
            } else if (tick.outcome == ExecOutcome::Stalled) {
                PushLog(c, c.text.Text("log.stalled", "Stopped: remaining steps lack materials or were refused"));
                c.local.running = false;
                needFullScan = true;
            } else if (tick.outcome == ExecOutcome::NoBuilding) {
                PushLog(c, c.text.Text("log.no_building", "Stopped: no production buildings found in home"));
                c.local.running = false;
            } else {
                const double waitSec = (tick.outcome == ExecOutcome::Sent || tick.outcome == ExecOutcome::WaitConfirm)
                                           ? 0.5
                                           : static_cast<double>(s.interval);
                c.nextTick = Clock::now() + std::chrono::milliseconds(static_cast<std::int64_t>(waitSec * 1000.0));
                needBuildingRefresh = true;
            }
        }

        if (needFullScan) {
            c.local.catalog = c.bridge.ScanCatalog(r, c.layout, c.text, c.local.buildings);
            c.local.scanned = true;
        } else if (needBuildingRefresh) {
            c.local.buildings = c.bridge.ScanBuildings(r, c.layout);
        }
        c.local.running = c.executor.Active();
        c.local.progress = c.executor.Progress();
        c.local.error.clear();
        ++c.local.version;
        return Ok();
    } catch (const std::exception& error) {
        c.local.error = error.what();
        ++c.local.version;
        return Ok();
    } catch (...) {
        c.local.error = "Unknown runtime error";
        ++c.local.version;
        return Ok();
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    if (!raw) return;
    auto& c = *static_cast<Context*>(raw);
    if (!c.active.load() || !c.layoutError.empty()) return;
    try {
        {
            std::scoped_lock lock(c.mutex);
            if (c.initialScanPending.exchange(false)) {
                c.work.push_back({CmdKind::Refresh, {}});
            }
            c.work.insert(c.work.end(), c.inbox.begin(), c.inbox.end());
            c.inbox.clear();
        }
        if (c.work.empty() && !(c.executor.Active() && Clock::now() >= c.nextTick)) return;
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, RunGameWork, &c));
        std::scoped_lock lock(c.mutex);
        c.shared = c.local;
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    if (!raw) return Ok();
    auto& c = *static_cast<Context*>(raw);
    try {
        c.executor.Reset();
        c.bridge.ResetCache();
        c.metadata.Clear();
        c.work.clear();
        c.local.running = false;
        c.local.progress.clear();
        ++c.local.version;
        std::scoped_lock lock(c.mutex);
        c.inbox.clear();
        c.shared = c.local;
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// ------------------------------------------------------------------------------------------------
// Render domain

void DrawTerminalTab(Context& c, const CabbirdUiServiceV1* ui, Settings& s, bool& settingsChanged) {
    // Top bar: Refresh + Star Policy selector
    if (ui->button(ui->user, StringView(c.text.Text("action.refresh", "Refresh")), 0, 0)) {
        std::scoped_lock lock(c.mutex);
        c.inbox.push_back({CmdKind::Refresh, {}});
    }
    ui->same_line(ui->user, 0, 12);
    ui->text(ui->user, StringView(c.text.Text("policy.label", "Ingredient Star Order:")));
    ui->same_line(ui->user, 0, 6);

    const bool lowFirst = s.starPolicy == 0;
    const auto lowLabel = c.text.Text("policy.low_to_high", "Low -> High") + "##ae2_pol_low";
    const auto highLabel = c.text.Text("policy.high_to_low", "High -> Low") + "##ae2_pol_high";
    if (ui->button_selected) {
        if (ui->button_selected(ui->user, StringView(lowLabel), 0, 0, lowFirst ? 1 : 0, 1)) {
            if (s.starPolicy != 0) { s.starPolicy = 0; settingsChanged = true; c.previewDirty = true; }
        }
        ui->same_line(ui->user, 0, 4);
        if (ui->button_selected(ui->user, StringView(highLabel), 0, 0, !lowFirst ? 1 : 0, 1)) {
            if (s.starPolicy != 1) { s.starPolicy = 1; settingsChanged = true; c.previewDirty = true; }
        }
    } else {
        if (ui->button(ui->user, StringView(lowLabel), 0, 0) && s.starPolicy != 0) {
            s.starPolicy = 0; settingsChanged = true; c.previewDirty = true;
        }
        ui->same_line(ui->user, 0, 4);
        if (ui->button(ui->user, StringView(highLabel), 0, 0) && s.starPolicy != 1) {
            s.starPolicy = 1; settingsChanged = true; c.previewDirty = true;
        }
    }

    if (!c.uiSnap.error.empty()) {
        const std::string_view args[]{c.uiSnap.error};
        ui->text_wrapped(ui->user, StringView(c.text.Format("status.error", "Error: {0}", args)));
    }

    ui->separator(ui->user);

    // Category filter row
    const std::array<std::string, 5> catLabels{
        c.text.Text("cat.all", "All"),
        c.text.Text("cat.cook", "Cooking"),
        c.text.Text("cat.mill", "Mill"),
        c.text.Text("cat.goods", "Goods"),
        c.text.Text("cat.material", "Other")
    };
    for (int i = 0; i < 5; ++i) {
        if (i > 0) ui->same_line(ui->user, 0, 4);
        const auto lbl = catLabels[static_cast<std::size_t>(i)] + "##ae2_cat_" + std::to_string(i);
        const bool sel = s.category == i;
        const bool clicked = ui->button_selected
                                 ? ui->button_selected(ui->user, StringView(lbl), 0, 0, sel ? 1 : 0, 1) != 0
                                 : ui->button(ui->user, StringView(lbl), 0, 0) != 0;
        if (clicked && s.category != i) {
            s.category = i;
            settingsChanged = true;
        }
    }

    // Sub-filter by production building when "Materials" category is active
    if (s.category == static_cast<int>(Category::Material)) {
        static const std::array<const char*, 7> kBuildingOrder{
            "furnace", "tannery", "textile",
            "smelt", "element_furnace", "resonance", "alchemy"
        };
        std::vector<std::string> presentTags;
        for (const char* tag : kBuildingOrder) {
            const bool hasAny = std::any_of(c.targets.begin(), c.targets.end(), [&](const TargetEntry& t) {
                return t.category == Category::Material &&
                       std::find(t.buildingTags.begin(), t.buildingTags.end(), tag) != t.buildingTags.end();
            });
            if (hasAny) presentTags.emplace_back(tag);
        }
        if (!presentTags.empty()) {
            const auto allLbl = c.text.Text("cat.building_all", "All Facilities") + "##ae2_mb_all";
            const bool allSel = c.materialBuildingFilter.empty();
            const bool allClick = ui->button_selected
                                      ? ui->button_selected(ui->user, StringView(allLbl), 0, 0, allSel ? 1 : 0, 1) != 0
                                      : ui->button(ui->user, StringView(allLbl), 0, 0) != 0;
            if (allClick) c.materialBuildingFilter.clear();

            for (const auto& tag : presentTags) {
                ui->same_line(ui->user, 0, 4);
                const auto lbl = BuildingLabel(c.text, tag) + "##ae2_mb_" + tag;
                const bool sel = c.materialBuildingFilter == tag;
                const bool clicked = ui->button_selected
                                         ? ui->button_selected(ui->user, StringView(lbl), 0, 0, sel ? 1 : 0, 1) != 0
                                         : ui->button(ui->user, StringView(lbl), 0, 0) != 0;
                if (clicked) c.materialBuildingFilter = tag;
            }
        }
    }

    ui->set_next_item_width(ui->user, 220.0f);
    ui->input_text(ui->user, StringView(c.text.Text("terminal.search", "Search") + "##ae2_search"),
                   c.searchBuf, sizeof(c.searchBuf), CABBIRD_UI_TEXT_INPUT_V1_NONE);

    // Target list child (ImGui/Cabbird requires end_child unconditionally after begin_child)
    if (ui->begin_child(ui->user, StringView("ae2_targets"), 0, 160.0f, 0)) {
        if (!c.uiSnap.scanned) {
            ui->text(ui->user, StringView(c.text.Text("terminal.not_scanned", "Click Refresh inside Home to load recipes")));
        } else if (c.targets.empty()) {
            ui->text(ui->user, StringView(c.text.Text("terminal.no_recipes", "No unlocked production recipes found")));
        } else {
            const std::string_view filter(c.searchBuf);
            for (int i = 0; i < static_cast<int>(c.targets.size()); ++i) {
                const auto& t = c.targets[static_cast<std::size_t>(i)];
                if (s.category != 0 && static_cast<int>(t.category) != s.category) continue;
                if (s.category == static_cast<int>(Category::Material) &&
                    !c.materialBuildingFilter.empty() &&
                    std::find(t.buildingTags.begin(), t.buildingTags.end(), c.materialBuildingFilter) == t.buildingTags.end()) {
                    continue;
                }
                if (!filter.empty() && ui->filter_match &&
                    !ui->filter_match(ui->user, StringView(filter), StringView(t.name))) {
                    continue;
                }
                const auto label = t.name + "##ae2_tgt_" + std::to_string(i);
                const bool sel = c.selectedTargetIdx == i;
                const bool clicked = ui->button_selected
                                         ? ui->button_selected(ui->user, StringView(label), -1.0f, 0, sel ? 1 : 0, 1) != 0
                                         : ui->button(ui->user, StringView(label), -1.0f, 0) != 0;
                if (clicked) {
                    c.selectedTargetIdx = i;
                    c.selectedKey = t.Key();
                    c.selectedQuality = 0;
                    c.targetUnits = 1;
                    c.previewDirty = true;
                }
            }
        }
    }
    ui->end_child(ui->user);

    ui->separator(ui->user);

    // Selected target controls & AE2 crafting plan preview
    if (c.selectedTargetIdx < 0 || c.selectedTargetIdx >= static_cast<int>(c.targets.size())) return;
    const auto& entry = c.targets[static_cast<std::size_t>(c.selectedTargetIdx)];

    const std::string_view targetArgs[]{entry.name};
    ui->text(ui->user, StringView(c.text.Format("terminal.selected", "Target: {0}", targetArgs)));

    if (c.previewDirty) RecomputePreview(c, s);

    // Quantity input + quick subtract/add buttons (strictly clamped to [minUnits, maxCraftable])
    const std::uint32_t minUnits = c.maxCraftable > 0 ? 1u : 0u;
    const bool canSub = c.targetUnits > minUnits;
    const bool canAdd = c.targetUnits < c.maxCraftable;

    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.sub_50", "-50") + "##ae2_s50"), 0, 0, canSub ? 1 : 0)) {
        c.targetUnits = c.targetUnits > minUnits + 50u ? (c.targetUnits - 50u) : minUnits;
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 4);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.sub_10", "-10") + "##ae2_s10"), 0, 0, canSub ? 1 : 0)) {
        c.targetUnits = c.targetUnits > minUnits + 10u ? (c.targetUnits - 10u) : minUnits;
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 4);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.sub_1", "-1") + "##ae2_s1"), 0, 0, canSub ? 1 : 0)) {
        c.targetUnits = c.targetUnits > minUnits ? (c.targetUnits - 1u) : minUnits;
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 6);
    ui->set_next_item_width(ui->user, 110.0f);
    if (ui->input_uint32(ui->user, StringView(c.text.Text("terminal.units", "Units") + "##ae2_units"),
                         &c.targetUnits, 1, 10)) {
        if (c.targetUnits > c.maxCraftable) c.targetUnits = c.maxCraftable;
        if (c.maxCraftable > 0 && c.targetUnits == 0) c.targetUnits = 1;
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 6);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.add_1", "+1") + "##ae2_u1"), 0, 0, canAdd ? 1 : 0)) {
        c.targetUnits = std::min<std::uint32_t>(c.maxCraftable, c.targetUnits + 1u);
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 4);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.add_10", "+10") + "##ae2_u10"), 0, 0, canAdd ? 1 : 0)) {
        c.targetUnits = std::min<std::uint32_t>(c.maxCraftable, c.targetUnits + 10u);
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 4);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.add_50", "+50") + "##ae2_u50"), 0, 0, canAdd ? 1 : 0)) {
        c.targetUnits = std::min<std::uint32_t>(c.maxCraftable, c.targetUnits + 50u);
        c.previewDirty = true;
    }
    ui->same_line(ui->user, 0, 4);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("terminal.max", "Max") + "##ae2_umax"), 0, 0, canAdd ? 1 : 0)) {
        c.targetUnits = c.maxCraftable;
        c.previewDirty = true;
    }

    // Star selection for multi-star recipes
    if (entry.isAutoMultiStar) {
        ui->text(ui->user, StringView(c.text.Text("terminal.star_mode", "Target Star:")));
        ui->same_line(ui->user, 0, 6);
        const auto autoLbl = c.text.Text("terminal.star_auto", "Auto (By Policy)") + "##ae2_q0";
        const bool autoSel = c.selectedQuality == 0;
        const bool autoClick = ui->button_selected
                                   ? ui->button_selected(ui->user, StringView(autoLbl), 0, 0, autoSel ? 1 : 0, 1) != 0
                                   : ui->button(ui->user, StringView(autoLbl), 0, 0) != 0;
        if (autoClick && c.selectedQuality != 0) {
            c.selectedQuality = 0;
            c.previewDirty = true;
        }
        for (int q : entry.availableQualities) {
            ui->same_line(ui->user, 0, 4);
            const auto qStr = std::to_string(q);
            const std::string_view qArgs[]{qStr};
            const auto qLbl = c.text.Format("common.star", "{0}*", qArgs) + "##ae2_q" + qStr;
            const bool qSel = c.selectedQuality == q;
            const bool qClick = ui->button_selected
                                    ? ui->button_selected(ui->user, StringView(qLbl), 0, 0, qSel ? 1 : 0, 1) != 0
                                    : ui->button(ui->user, StringView(qLbl), 0, 0) != 0;
            if (qClick && c.selectedQuality != q) {
                c.selectedQuality = q;
                c.previewDirty = true;
            }
        }
    }

    if (c.previewDirty) RecomputePreview(c, s);

    // Plan summary & Execute button
    const auto& plan = c.previewPlan;
    if (plan.valid) {
        const auto maxStr = std::to_string(c.maxCraftable);
        const auto reqStr = std::to_string(plan.requestedUnits);
        const auto stepStr = std::to_string(plan.steps.size());
        if (c.maxCraftable > 0 && plan.feasible) {
            const std::string_view args[]{reqStr, maxStr, stepStr};
            ui->text(ui->user, StringView(c.text.Format("plan.ready", "Plan ready: {0} / {1} max units, {2} steps", args)));
        } else {
            ui->text(ui->user, StringView(c.text.Text("plan.insufficient", "Insufficient materials (0 craftable)")));
        }

        const bool canStart = c.maxCraftable > 0 && plan.feasible && !c.uiSnap.running;
        if (ui->button_enabled(ui->user, StringView(c.text.Text("action.start", "Start Craft") + "##ae2_start"),
                               0, 0, canStart ? 1 : 0)) {
            std::scoped_lock lock(c.mutex);
            c.inbox.push_back({CmdKind::StartPlan, plan});
        }
        if (c.uiSnap.running) {
            ui->same_line(ui->user, 0, 8);
            if (ui->button(ui->user, StringView(c.text.Text("action.stop", "Stop") + "##ae2_stop"), 0, 0)) {
                std::scoped_lock lock(c.mutex);
                c.inbox.push_back({CmdKind::StopPlan, {}});
            }
            std::size_t doneSteps = 0;
            for (const auto& p : c.uiSnap.progress) {
                if (p.remainingCrafts <= 0) ++doneSteps;
            }
            std::string stateTag;
            if (c.uiSnap.lastOutcome == ExecOutcome::WaitingQueue) {
                stateTag = c.text.Text("exec.wait_queue", "Waiting for queue slot");
            } else if (c.uiSnap.lastOutcome == ExecOutcome::WaitingUpstream) {
                stateTag = c.text.Text("exec.wait_upstream", "Waiting for upstream output");
            } else if (c.uiSnap.lastOutcome == ExecOutcome::WaitConfirm || c.uiSnap.lastOutcome == ExecOutcome::Sent) {
                stateTag = c.text.Text("exec.confirming", "Confirming order");
            } else {
                stateTag = c.text.Text("exec.running_short", "Running");
            }
            const auto dStr = std::to_string(doneSteps);
            const auto tStr = std::to_string(c.uiSnap.progress.size());
            const std::string_view pArgs[]{dStr, tStr, stateTag};
            ui->same_line(ui->user, 0, 10);
            ui->text(ui->user, StringView(c.text.Format("exec.inline_progress", "Progress: {0}/{1} steps ({2})", pArgs)));
        }

        // Material Consumption & Remainder table (omit Missing column when fully craftable)
        ui->separator(ui->user);
        ui->text(ui->user, StringView(c.text.Text("plan.materials_title", "Materials (Consumption & Remainder)")));
        const bool showMissing = (c.maxCraftable == 0 || !plan.feasible);
        const std::int32_t matCols = showMissing ? 5 : 4;
        if (ui->begin_table(ui->user, StringView(showMissing ? "ae2_mat_table_5" : "ae2_mat_table_4"),
                            matCols, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.item", "Item")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.stock", "Stock")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.consume", "Consume")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.remain", "Remain")));
            if (showMissing) {
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.missing", "Missing")));
            }

            for (const auto& m : plan.materials) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user);
                const auto display = m.name + StarSuffix(c.text, m.quality);
                ui->text(ui->user, StringView(display));

                ui->table_next_column(ui->user);
                std::string stockText = std::to_string(m.initialStock);
                if (m.inFlightUsed > 0) stockText += " (+" + std::to_string(m.inFlightUsed) + ")";
                ui->text(ui->user, StringView(stockText));

                ui->table_next_column(ui->user);
                const auto consText = m.consumed > 0 ? ("-" + std::to_string(m.consumed)) : std::string("0");
                ui->text(ui->user, StringView(consText));

                ui->table_next_column(ui->user);
                ui->text(ui->user, StringView(std::to_string(m.remaining)));

                if (showMissing) {
                    ui->table_next_column(ui->user);
                    const auto missText = m.missing > 0 ? ("-" + std::to_string(m.missing)) : std::string("0");
                    ui->text(ui->user, StringView(missText));
                }
            }
            ui->end_table(ui->user);
        }

        // Bottom-up Craft Steps table
        ui->separator(ui->user);
        ui->text(ui->user, StringView(c.text.Text("plan.steps_title", "Crafting Steps (Bottom-Up)")));
        if (ui->begin_table(ui->user, StringView("ae2_step_table"), 5, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.step", "#")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.facility", "Facility")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.product", "Product")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.craft", "Craft")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.reuse", "Reuse")));

            for (std::size_t i = 0; i < plan.steps.size(); ++i) {
                const auto& st = plan.steps[i];
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(i + 1)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(BuildingLabel(c.text, st.buildingTag)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(st.name + StarSuffix(c.text, st.quality)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(st.craftsNeeded)));
                ui->table_next_column(ui->user);
                const std::int64_t reused = st.reusedStock + st.reusedInFlight;
                ui->text(ui->user, StringView(std::to_string(reused)));
            }
            ui->end_table(ui->user);
        }
    }
}

void DrawMonitorTab(Context& c, const CabbirdUiServiceV1* ui) {
    if (c.uiSnap.running) {
        if (ui->button(ui->user, StringView(c.text.Text("action.stop", "Stop") + "##ae2_mon_stop"), 0, 0)) {
            std::scoped_lock lock(c.mutex);
            c.inbox.push_back({CmdKind::StopPlan, {}});
        }
        ui->separator(ui->user);
    }

    if (c.uiSnap.progress.empty()) {
        ui->text(ui->user, StringView(c.text.Text("monitor.empty", "No active crafting plan")));
    } else if (ui->begin_table(ui->user, StringView("ae2_prog_table"), 5, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.step", "#")));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.facility", "Facility")));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.product", "Product")));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.progress", "Ordered / Total")));
        ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.status", "Status")));

        for (std::size_t i = 0; i < c.uiSnap.progress.size(); ++i) {
            const auto& p = c.uiSnap.progress[i];
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(i + 1)));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(BuildingLabel(c.text, p.buildingTag)));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(p.name + StarSuffix(c.text, p.quality)));
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView(std::to_string(p.orderedCrafts) + " / " + std::to_string(p.totalCrafts)));
            ui->table_next_column(ui->user);
            std::string stText;
            if (p.refused) stText = c.text.Text("step.refused", "Refused");
            else if (p.remainingCrafts <= 0) stText = c.text.Text("step.done", "Ordered");
            else stText = c.text.Text("step.pending", "Pending");
            ui->text(ui->user, StringView(stText));
        }
        ui->end_table(ui->user);
    }

    if (!c.uiSnap.buildings.empty()) {
        ui->separator(ui->user);
        ui->text(ui->user, StringView(c.text.Text("monitor.buildings", "Facility Queues")));
        if (ui->begin_table(ui->user, StringView("ae2_bld_table"), 4, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) {
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.facility", "Facility")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.queue", "Queue")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.making", "In Progress")));
            ui->table_next_column(ui->user); ui->text(ui->user, StringView(c.text.Text("col.ready", "Ready")));

            for (const auto& b : c.uiSnap.buildings) {
                ui->table_next_row(ui->user);
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(BuildingLabel(c.text, b.tag)));
                ui->table_next_column(ui->user);
                ui->text(ui->user, StringView(std::to_string(b.queued) + " / " + std::to_string(b.maxQueue)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(b.left)));
                ui->table_next_column(ui->user); ui->text(ui->user, StringView(std::to_string(b.done)));
            }
            ui->end_table(ui->user);
        }
    }
}

void DrawSettingsAndLogTab(Context& c, const CabbirdUiServiceV1* ui, Settings& s, bool& settingsChanged) {
    ui->text(ui->user, StringView(c.text.Text("opt.facility_priority", "Facility dispatch priority:")));
    ui->same_line(ui->user, 0, 6);
    const auto lowFacLbl = c.text.Text("opt.facility_low", "Low-tier first") + "##ae2_fac_low";
    const auto highFacLbl = c.text.Text("opt.facility_high", "High-tier first") + "##ae2_fac_high";
    if (ui->button_selected) {
        if (ui->button_selected(ui->user, StringView(lowFacLbl), 0, 0, s.facilityPriority == 0 ? 1 : 0, 1) && s.facilityPriority != 0) {
            s.facilityPriority = 0;
            settingsChanged = true;
        }
        ui->same_line(ui->user, 0, 4);
        if (ui->button_selected(ui->user, StringView(highFacLbl), 0, 0, s.facilityPriority == 1 ? 1 : 0, 1) && s.facilityPriority != 1) {
            s.facilityPriority = 1;
            settingsChanged = true;
        }
    } else {
        if (ui->button(ui->user, StringView(lowFacLbl), 0, 0) && s.facilityPriority != 0) {
            s.facilityPriority = 0;
            settingsChanged = true;
        }
        ui->same_line(ui->user, 0, 4);
        if (ui->button(ui->user, StringView(highFacLbl), 0, 0) && s.facilityPriority != 1) {
            s.facilityPriority = 1;
            settingsChanged = true;
        }
    }

    if (ui->checkbox(ui->user, StringView(c.text.Text("opt.use_inflight", "Reuse in-flight intermediates")), &s.useInFlight)) {
        settingsChanged = true;
        c.previewDirty = true;
    }
    if (ui->checkbox(ui->user, StringView(c.text.Text("opt.auto_collect", "Auto-collect completed products")), &s.autoCollect)) {
        settingsChanged = true;
    }
    ui->set_next_item_width(ui->user, 180.0f);
    if (ui->slider_float(ui->user, StringView(c.text.Text("opt.interval", "Check interval (s)")), &s.interval, 1.0f, 30.0f)) {
        settingsChanged = true;
    }
    ui->set_next_item_width(ui->user, 180.0f);
    if (ui->slider_float(ui->user, StringView(c.text.Text("opt.confirm_wait", "Order confirm wait (s)")), &s.confirmWait, 2.0f, 30.0f)) {
        settingsChanged = true;
    }

    ui->separator(ui->user);
    ui->text(ui->user, StringView(c.text.Text("tab.log", "Log")));
    if (ui->begin_child(ui->user, StringView("ae2_log_child"), 0, 0, 0)) {
        for (const auto& line : c.uiSnap.log) {
            ui->text_wrapped(ui->user, StringView(line));
        }
    }
    ui->end_child(ui->user);
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    if (!raw || !ui) return;
    auto& c = *static_cast<Context*>(raw);
    if (!c.active.load() || !c.window.id) return;
    if (!ui->begin_tab_bar || !ui->end_tab_bar || !ui->begin_tab_item || !ui->end_tab_item ||
        !ui->begin_table || !ui->end_table || !ui->table_next_row || !ui->table_next_column ||
        !ui->begin_child || !ui->end_child || !ui->input_text || !ui->input_uint32 ||
        !ui->button_enabled || !ui->same_line || !ui->set_next_item_width || !ui->text_wrapped) {
        return;
    }

    try {
        int visible = 0;
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0u, &visible))) return;
        if (!visible) {
            c.windows->end(c.windows->user, c.window);
            return;
        }

        Settings s;
        bool snapUpdated = false;
        {
            std::scoped_lock lock(c.mutex);
            s = c.settings;
            if (c.uiSnapVersion != c.shared.version) {
                c.uiSnap = c.shared;
                c.uiSnapVersion = c.shared.version;
                snapUpdated = true;
            }
        }
        if (snapUpdated) RebuildTargetList(c);

        if (!c.layoutError.empty()) {
            const std::string_view args[]{c.layoutError};
            ui->text_wrapped(ui->user, StringView(c.text.Format("status.profile_error", "Profile unavailable: {0}", args)));
            c.windows->end(c.windows->user, c.window);
            return;
        }

        bool settingsChanged = false;
        if (ui->begin_tab_bar(ui->user, StringView("ae2_tabs"), CABBIRD_UI_TAB_BAR_V1_NONE)) {
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.terminal", "Crafting Terminal")), nullptr,
                                   CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawTerminalTab(c, ui, s, settingsChanged);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.monitor", "Order Monitor")), nullptr,
                                   CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawMonitorTab(c, ui);
                ui->end_tab_item(ui->user);
            }
            if (ui->begin_tab_item(ui->user, StringView(c.text.Text("tab.settings", "Settings & Log")), nullptr,
                                   CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawSettingsAndLogTab(c, ui, s, settingsChanged);
                ui->end_tab_item(ui->user);
            }
            ui->end_tab_bar(ui->user);
        }

        if (settingsChanged && ValidSettings(s)) {
            std::scoped_lock lock(c.mutex);
            c.settings = s;
            c.config.Queue(Json(c.settings));
        }

        c.windows->end(c.windows->user, c.window);
    } catch (...) {}
}

// ------------------------------------------------------------------------------------------------
// Lifecycle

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
        if (!c->core || !c->core->log || !c->core->plugin_directory ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 ||
            !c->windows || !c->windows->register_window || !c->windows->release_window ||
            !c->windows->begin || !c->windows->end ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup) {
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        }

        const auto cfgStatus = c->config.Bind(host, "applied-energistics-2-settings", SettingsSchema());
        if (!Succeeded(cfgStatus)) return cfgStatus;
        try {
            if (const auto saved = c->config.Read()) {
                auto loaded = saved->get<Settings>();
                if (ValidSettings(loaded)) c->settings = loaded;
            }
        } catch (...) {
            c->core->log(c->core->user, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                         StringView("AppliedEnergistics2: invalid saved settings; using defaults"));
        }

        // Load shared home item/recipe names for Chinese UI display.
        std::size_t dirSize{};
        auto dirStatus = c->core->plugin_directory(c->core->user, nullptr, &dirSize);
        if (Succeeded(dirStatus) || dirStatus.code == CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) {
            std::string directory(dirSize, '\0');
            dirStatus = c->core->plugin_directory(c->core->user, directory.data(), &dirSize);
            if (Succeeded(dirStatus)) {
                while (!directory.empty() && directory.back() == '\0') directory.pop_back();
                home_names::Shared().Load(
                    std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()), directory.size())) /
                    "assets" / "names.json");
                home_names::Shared().SetLocale(c->text.Locale());
            }
        }

        // Load compatibility profile (building group ids & particle range).
        const auto profile = cabbird::sdk::LoadProfile(Host(host), "compatibility.profile.json",
                                                       {"ap", "GameAssembly.dll", "il2cpp", "cabbird.ae2.v1"});
        if (profile) {
            try {
                const auto& v = profile.value();
                c->layout.millGroup = static_cast<std::int32_t>(v.Value("millGroupId", INT32_MAX));
                c->layout.cookGroup = static_cast<std::int32_t>(v.Value("cookGroupId", INT32_MAX));
                c->layout.cookShopGroup = static_cast<std::int32_t>(v.Value("cookShopGroupId", INT32_MAX));
                c->layout.workbenchGroup = static_cast<std::int32_t>(v.Value("workbenchGroupId", INT32_MAX));
                c->layout.studioGroup = static_cast<std::int32_t>(v.Value("studioGroupId", INT32_MAX));
                c->layout.goodsTab = static_cast<std::int32_t>(v.Value("goodsTabId", INT32_MAX));
                c->layout.goodsItemType = static_cast<std::int32_t>(v.Value("goodsItemType", INT32_MAX));
                c->layout.furnaceGroup = static_cast<std::int32_t>(v.Value("furnaceGroupId", INT32_MAX));
                c->layout.tanneryGroup = static_cast<std::int32_t>(v.Value("tanneryGroupId", INT32_MAX));
                c->layout.textileGroup = static_cast<std::int32_t>(v.Value("textileGroupId", INT32_MAX));
                c->layout.smeltGroup = static_cast<std::int32_t>(v.Value("smeltGroupId", INT32_MAX));
                c->layout.elementFurnaceGroup = static_cast<std::int32_t>(v.Value("elementFurnaceGroupId", INT32_MAX));
                c->layout.resonanceGroup = static_cast<std::int32_t>(v.Value("resonanceGroupId", INT32_MAX));
                c->layout.alchemyGroup = static_cast<std::int32_t>(v.Value("alchemyGroupId", INT32_MAX));
                c->layout.particleItemMin = static_cast<std::int32_t>(v.Value("particleItemMin", INT32_MAX));
                c->layout.particleItemMax = static_cast<std::int32_t>(v.Value("particleItemMax", INT32_MAX));
            } catch (const std::exception& err) {
                c->layoutError = err.what();
            }
        } else {
            c->layoutError = profile.error();
        }

        const auto lcStatus = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(lcStatus)) return lcStatus;

        *output = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    if (!raw) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto title = c.text.Text("window.title", kPluginName);
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("applied-energistics-2");
        spec.title = StringView(title);
        spec.initial_width = 760.0f;
        spec.initial_height = 600.0f;
        spec.minimum_width = 360.0f;
        spec.minimum_height = 280.0f;
        spec.maximum_width = 8192.0f;
        spec.maximum_height = 8192.0f;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (Succeeded(status)) {
            c.initialScanPending.store(true);
            c.active.store(true);
        }
        return status;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    if (!raw) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    try {
        auto& c = *static_cast<Context*>(raw);
        c.active.store(false);
        const bool saved = c.config.Stop();
        if (c.cleanup.id) {
            const auto st = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (!Succeeded(st) && st.code != CABBIRD_STATUS_V1_NOT_FOUND) return st;
            c.cleanup = {};
        }
        if (c.window.id) {
            const auto st = c.windows->release_window(c.windows->user, c.window);
            if (!Succeeded(st) && st.code != CABBIRD_STATUS_V1_NOT_FOUND) return st;
            c.window = {};
        }
        return saved ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        if (!raw) return;
        delete static_cast<Context*>(raw);
    } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(
    CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR) {
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    }
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
                   StringView(kPluginId), StringView(kPluginName),
                   StringView(kPluginAuthor), StringView(kPluginVersion),
                   Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}

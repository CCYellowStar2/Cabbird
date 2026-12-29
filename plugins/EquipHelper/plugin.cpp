// Sorts the player's accessories and soul essences by rule, then locks the good ones and smelts
// or decomposes the rest at a configurable pace.
//
// The Game domain reads the bag in bounded steps and publishes an immutable view; the window only
// reads that view and hands commands back through atomics. Requests go through the game's own
// manager methods, each item is checked again right before its request, and a smelt counts only
// once its items have left the bag.
#include "cabbird/plugin_support/automation.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "equip_native.hpp"
#include "craft_popup_mute.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>
#include <windows.h>

namespace {
namespace sdk = cabbird::sdk;
namespace native = cabbird::plugins::native;
using namespace cabbird::plugins;
using equiphelper::Block;
using equiphelper::Guards;
using equiphelper::Item;
using equiphelper::Kind;
using equiphelper::Rule;
using equiphelper::game::Action;
using sdk::Ok;
using sdk::StringView;
using sdk::Succeeded;

constexpr std::string_view kId = "sakuya.equip-helper";
constexpr std::string_view kSettingsId = "equip-helper-settings";
constexpr std::size_t kScanStep = 150;     // items read per Game frame while scanning
constexpr std::size_t kShownRows = 500;    // rows drawn per list; a smelt covers only these, a lock every match

// Default particle selection: 700..706 on (green accessories), 707/708 off (gold-only light/dark).
constexpr std::array<bool, equiphelper::kParticleCount> kDefaultParticles{true, true, true, true, true, true, true, false, false};

struct Settings {
    Rule accessoryLock, accessorySmelt, soulLock, soulSmelt;
    Guards guards;
    double lockDelay{0.8};
    double smeltDelay{1.5};
    double replyTimeout{12.0};
    int smeltBatch{100};
    // M2 green enhance. enhanceTarget is the +N level the game shows (3 or 5), which is the internal level.
    int enhanceTarget{3};
    std::array<bool, equiphelper::kParticleCount> enhanceParticles{kDefaultParticles};
    std::array<int, equiphelper::kParticleCount> particleFloor{};   // per-particle reserve, default 0
    int whiteReserve{0};    // 1600031 floor
    int greenReserve{0};    // 1600032 floor
    int uniReserve{0};
    double upgradeDelay{0.8};
    double upgradeTimeout{6.0};
    // T26 craft: make-green + one-key overflow guard.
    int craftMaxCount{10};           // most green pieces to make in one run
    int craftShardReserve{0};        // 313001 floor (shared by every recipe)
    int craftFiberReserve{0};        // 353000 floor (200006..200010 recipes)
    int craftType1Reserve{0};        // 313013 floor (200011..200015 recipes)
    double craftOrderTimeout{5.0};   // seconds to confirm the order by its material deduction
    double craftFinishTimeout{60.0}; // seconds to wait for a made piece to reach the bag
    double craftDelay{1.0};          // seconds between two pieces
    bool craftMutePopup{true};
    bool craftOnly{false};           // make green only; do not enhance afterwards
    bool overflowWatch{false};       // background auto one-key overflow guard
    double overflowCheckInterval{60.0};
    int overflowTriggerPercent{90};  // auto-trigger when a selected particle reaches this % of its live cap
    double overflowScanTimeout{60.0};// give up a watch-requested scan that never lands after this many seconds
    double overflowRetryDelay{300.0};// wait this long before retrying the auto guard after a transient failure
    bool operator==(const Settings&) const = default;
};
void to_json(Json& j, const Settings& s) {
    j = Json{
        {"accessoryLock", s.accessoryLock}, {"accessorySmelt", s.accessorySmelt},
        {"soulLock", s.soulLock}, {"soulSmelt", s.soulSmelt}, {"guards", s.guards},
        {"lockDelay", s.lockDelay}, {"smeltDelay", s.smeltDelay}, {"replyTimeout", s.replyTimeout},
        {"smeltBatch", s.smeltBatch}, {"enhanceTarget", s.enhanceTarget},
        {"enhanceParticles", s.enhanceParticles}, {"particleFloor", s.particleFloor},
        {"whiteReserve", s.whiteReserve}, {"greenReserve", s.greenReserve}, {"uniReserve", s.uniReserve},
        {"upgradeDelay", s.upgradeDelay}, {"upgradeTimeout", s.upgradeTimeout},
        {"craftMaxCount", s.craftMaxCount}, {"craftShardReserve", s.craftShardReserve},
        {"craftFiberReserve", s.craftFiberReserve}, {"craftType1Reserve", s.craftType1Reserve},
        {"craftOrderTimeout", s.craftOrderTimeout}, {"craftFinishTimeout", s.craftFinishTimeout},
        {"craftMutePopup", s.craftMutePopup},
        {"craftDelay", s.craftDelay}, {"craftOnly", s.craftOnly},
        {"overflowWatch", s.overflowWatch}, {"overflowCheckInterval", s.overflowCheckInterval},
        {"overflowTriggerPercent", s.overflowTriggerPercent}, {"overflowScanTimeout", s.overflowScanTimeout},
        {"overflowRetryDelay", s.overflowRetryDelay},
    };
}
// M7: a hand-edited or older config whose fixed-length particle arrays are the wrong length must
// fall back to the default for that one field, not throw and lose the whole Settings. Every other
// field uses value()'s own default fallback.
void from_json(const Json& j, Settings& s) {
    const Settings def;
    if (!j.is_object()) { s = def; return; }
    s.accessoryLock = j.value("accessoryLock", def.accessoryLock);
    s.accessorySmelt = j.value("accessorySmelt", def.accessorySmelt);
    s.soulLock = j.value("soulLock", def.soulLock);
    s.soulSmelt = j.value("soulSmelt", def.soulSmelt);
    s.guards = j.value("guards", def.guards);
    s.lockDelay = j.value("lockDelay", def.lockDelay);
    s.smeltDelay = j.value("smeltDelay", def.smeltDelay);
    s.replyTimeout = j.value("replyTimeout", def.replyTimeout);
    s.smeltBatch = j.value("smeltBatch", def.smeltBatch);
    s.enhanceTarget = j.value("enhanceTarget", def.enhanceTarget);
    s.whiteReserve = j.value("whiteReserve", def.whiteReserve);
    s.greenReserve = j.value("greenReserve", def.greenReserve);
    s.uniReserve = j.value("uniReserve", def.uniReserve);
    s.upgradeDelay = j.value("upgradeDelay", def.upgradeDelay);
    s.upgradeTimeout = j.value("upgradeTimeout", def.upgradeTimeout);
    // T26 craft fields: missing in a 0.2.0 config, so each falls back to its default here.
    s.craftMaxCount = j.value("craftMaxCount", def.craftMaxCount);
    s.craftShardReserve = j.value("craftShardReserve", def.craftShardReserve);
    s.craftFiberReserve = j.value("craftFiberReserve", def.craftFiberReserve);
    s.craftType1Reserve = j.value("craftType1Reserve", def.craftType1Reserve);
    s.craftOrderTimeout = j.value("craftOrderTimeout", def.craftOrderTimeout);
    s.craftFinishTimeout = j.value("craftFinishTimeout", def.craftFinishTimeout);
    s.craftDelay = j.value("craftDelay", def.craftDelay);
    s.craftMutePopup = j.value("craftMutePopup", def.craftMutePopup);
    s.craftOnly = j.value("craftOnly", def.craftOnly);
    s.overflowWatch = j.value("overflowWatch", def.overflowWatch);
    s.overflowCheckInterval = j.value("overflowCheckInterval", def.overflowCheckInterval);
    s.overflowTriggerPercent = j.value("overflowTriggerPercent", def.overflowTriggerPercent);
    s.overflowScanTimeout = j.value("overflowScanTimeout", def.overflowScanTimeout);
    s.overflowRetryDelay = j.value("overflowRetryDelay", def.overflowRetryDelay);
    const auto readArray = [&](const char* key, auto& out, const auto& fallback) {
        out = fallback;
        const auto it = j.find(key);
        if (it == j.end() || !it->is_array() || it->size() != out.size()) return;
        try { out = it->template get<std::decay_t<decltype(out)>>(); } catch (...) { out = fallback; }
    };
    readArray("enhanceParticles", s.enhanceParticles, def.enhanceParticles);
    readArray("particleFloor", s.particleFloor, def.particleFloor);
}

equiphelper::EnhanceSettings EnhanceOf(const Settings& s) {
    equiphelper::EnhanceSettings e;
    e.target = s.enhanceTarget;
    for (std::size_t i = 0; i < equiphelper::kParticleCount; ++i) {
        e.particles[i] = s.enhanceParticles[i];
        e.particleFloor[i] = s.particleFloor[i];
    }
    e.whiteReserve = s.whiteReserve;
    e.greenReserve = s.greenReserve;
    e.uniReserve = s.uniReserve;
    return e;
}
equiphelper::CraftSettings CraftOf(const Settings& s) {
    equiphelper::CraftSettings c;
    c.maxCount = s.craftMaxCount;
    c.shardReserve = s.craftShardReserve;
    c.fiberReserve = s.craftFiberReserve;
    c.type1Reserve = s.craftType1Reserve;
    return c;
}

Json IntList() { return Json{{"type", "array"}, {"items", Json{{"type", "integer"}}}}; }
Json RuleSchema() {
    return ObjectSchema({
        {"rarities", IntList()}, {"slots", IntList()}, {"sets", IntList()}, {"qualities", IntList()}, {"configs", IntList()},
        {"scoreMin", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 999}}},
        {"scoreMax", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 999}}},
    });
}
Json Schema() {
    return ObjectSchema({
        {"accessoryLock", RuleSchema()}, {"accessorySmelt", RuleSchema()},
        {"soulLock", RuleSchema()}, {"soulSmelt", RuleSchema()},
        {"guards", ObjectSchema({{"enhanced", ToggleSchema()}, {"starred", ToggleSchema()},
            {"gold", ToggleSchema()}, {"legend", ToggleSchema()}})},
        {"lockDelay", NumberSchema(0.2, 10.0)},
        {"smeltDelay", NumberSchema(0.5, 30.0)},
        {"replyTimeout", NumberSchema(3.0, 60.0)},
        {"smeltBatch", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 500}}},
        {"enhanceTarget", Json{{"type", "integer"}, {"enum", Json::array({3, 5})}}},
        {"enhanceParticles", Json{{"type", "array"}, {"minItems", equiphelper::kParticleCount}, {"maxItems", equiphelper::kParticleCount}, {"items", Json{{"type", "boolean"}}}}},
        {"particleFloor", Json{{"type", "array"}, {"minItems", equiphelper::kParticleCount}, {"maxItems", equiphelper::kParticleCount}, {"items", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000}}}}},
        {"whiteReserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"greenReserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"uniReserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"upgradeDelay", NumberSchema(0.3, 10.0)},
        {"upgradeTimeout", NumberSchema(2.0, 60.0)},
        {"craftMaxCount", Json{{"type", "integer"}, {"minimum", 1}, {"maximum", 500}}},
        {"craftShardReserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"craftFiberReserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"craftType1Reserve", Json{{"type", "integer"}, {"minimum", 0}, {"maximum", 1000000000}}},
        {"craftOrderTimeout", NumberSchema(2.0, 30.0)},
        {"craftFinishTimeout", NumberSchema(10.0, 600.0)},
        {"craftDelay", NumberSchema(0.3, 10.0)},
        {"craftMutePopup", Json{{"type", "boolean"}}},
        {"craftOnly", Json{{"type", "boolean"}}},
        {"overflowWatch", Json{{"type", "boolean"}}},
        {"overflowCheckInterval", NumberSchema(10.0, 3600.0)},
        {"overflowTriggerPercent", Json{{"type", "integer"}, {"minimum", 50}, {"maximum", 100}}},
        {"overflowScanTimeout", NumberSchema(10.0, 600.0)},
        {"overflowRetryDelay", NumberSchema(30.0, 3600.0)},
    });
}
bool ValidRule(const Rule& rule) {
    return rule.scoreMin >= 0 && rule.scoreMax <= 999 && rule.scoreMin <= rule.scoreMax;
}
bool Valid(const Settings& s) {
    for (const auto floor : s.particleFloor) if (floor < 0 || floor > 1000000) return false;
    return ValidRule(s.accessoryLock) && ValidRule(s.accessorySmelt) && ValidRule(s.soulLock) && ValidRule(s.soulSmelt) &&
        Toggle(s.guards.enhanced) && Toggle(s.guards.starred) && Toggle(s.guards.gold) && Toggle(s.guards.legend) &&
        Range(s.lockDelay, 0.2, 10.0) && Range(s.smeltDelay, 0.5, 30.0) && Range(s.replyTimeout, 3.0, 60.0) &&
        s.smeltBatch >= 1 && s.smeltBatch <= 500 &&
        (s.enhanceTarget == 3 || s.enhanceTarget == 5) &&
        s.whiteReserve >= 0 && s.whiteReserve <= 1000000000 && s.greenReserve >= 0 && s.greenReserve <= 1000000000 && s.uniReserve >= 0 && s.uniReserve <= 1000000000 &&
        Range(s.upgradeDelay, 0.3, 10.0) && Range(s.upgradeTimeout, 2.0, 60.0) &&
        s.craftMaxCount >= 1 && s.craftMaxCount <= 500 &&
        s.craftShardReserve >= 0 && s.craftShardReserve <= 1000000000 && s.craftFiberReserve >= 0 && s.craftFiberReserve <= 1000000000 &&
        s.craftType1Reserve >= 0 && s.craftType1Reserve <= 1000000000 &&
        Range(s.craftOrderTimeout, 2.0, 30.0) && Range(s.craftFinishTimeout, 10.0, 600.0) &&
        Range(s.craftDelay, 0.3, 10.0) && Range(s.overflowCheckInterval, 10.0, 3600.0) &&
        s.overflowTriggerPercent >= 50 && s.overflowTriggerPercent <= 100 &&
        Range(s.overflowScanTimeout, 10.0, 600.0) && Range(s.overflowRetryDelay, 30.0, 3600.0);
}
Rule& LockRule(Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessoryLock : s.soulLock; }
Rule& SmeltRule(Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessorySmelt : s.soulSmelt; }
const Rule& LockRule(const Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessoryLock : s.soulLock; }
const Rule& SmeltRule(const Settings& s, Kind kind) { return kind == Kind::Accessory ? s.accessorySmelt : s.soulSmelt; }

// Chinese names keyed by game id. The JP client's own names are Japanese; a Chinese plugin UI
// shows these instead. assets/equip-names.json: {"zh-CN"|"zh-TW": {"accessory"|"set"|"soul": {id: name}}}.
class Names final {
public:
    enum Table { Accessory, Set, Soul, Count };
    // False when a Chinese UI finds no usable names; other languages need none.
    bool Load(const std::filesystem::path& file, std::string_view locale) {
        if (locale.starts_with("zh-TW") || locale.starts_with("zh-HK") || locale.starts_with("zh-Hant")) language_ = "zh-TW";
        else if (locale.starts_with("zh")) language_ = "zh-CN";
        else return true;
        std::ifstream input(file, std::ios::binary);
        if (!input) return false;
        const auto document = Json::parse(input, nullptr, false);
        const auto found = document.is_object() ? document.find(language_) : document.end();
        if (found == document.end() || !found->is_object()) return false;
        constexpr std::array<const char*, Count> sections{"accessory", "set", "soul"};
        for (std::size_t table{}; table < sections.size(); ++table) {
            const auto entries = found->find(sections[table]);
            if (entries == found->end() || !entries->is_object()) continue;
            for (const auto& [id, name] : entries->items()) {
                int key{};
                const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), key);
                if (error == std::errc{} && end == id.data() + id.size() && name.is_string())
                    tables_[table][key] = name.get<std::string>();
            }
        }
        return true;
    }
    const std::string* Find(Table table, int id) const {
        const auto found = tables_[table].find(id);
        return found == tables_[table].end() ? nullptr : &found->second;
    }
private:
    std::string language_;
    std::array<std::unordered_map<int, std::string>, Count> tables_;
};

struct Row {
    Item item;
    std::string name, setName;
};
using Rows = std::array<std::vector<Row>, 2>;
struct View {
    std::uint64_t generation{};
    std::uint32_t owner{};
    std::shared_ptr<const Rows> rows;   // shared by every view of the same scan
    bool ready{};      // a complete scan exists
    bool scanning{};
    bool unavailable{}; // the last scan could not reach the bag yet
    bool stale{};       // a scan is owed after a run; the rows may be out of date
    equiphelper::Balances balances;     // particle/essence/material/uni snapshot from this scan
    bool balancesRead{};                // the balances above were actually read
    int accessoryListed{};              // accessory guids this scan listed (the idle-cache key)
};
struct OpView {
    bool active{};
    Kind kind{};
    Action action{};
    int total{}, done{}, skipped{};
    std::int32_t code{};
    bool changed{};    // the run was refused because the list changed or was being read
};
// Set once when an enhance run consumes a non-whitelisted essence; never cleared until reload.
struct FatalLatch {
    std::int32_t guid{};
    int config{};
    int essence{};
    long long amount{};
};
struct Command {
    enum Type { Scan, Run, Cancel } type{Scan};
    Kind kind{};
    Action action{};
    std::vector<std::int32_t> guids;
    std::uint64_t generation{};
    int particle{};   // SmeltPiggy: the particle currency being filled
    // M3: the enhance settings snapshot the preview was built with, so the Game domain runs exactly
    // what the window showed; planSteps is that preview's step count, used as the progress total.
    equiphelper::EnhanceSettings enhance;
    int planSteps{};
    // T26 craft: the make-green steps the preview built, the craft/enhance settings snapshots, and
    // whether the run chains into an enhance pass once crafting finishes (one-key overflow guard).
    std::vector<equiphelper::CraftStep> craftSteps;
    equiphelper::CraftSettings craftSet;
    bool chainEnhance{};
};

// Render domain: text derived from one scan, the filter choices with their counts and the
// localized cells of every row. Rebuilt when the scan or the language changes, not every frame.
struct Section {
    char rule{};   // which rule list it edits: r rarity, p slot, t set, q quality, i item
    std::string title;
    std::vector<int> values;
    std::vector<std::string> labels;
};
struct Derived {
    std::uint64_t generation{};
    std::string locale;
    std::vector<Section> sections;
    std::vector<std::array<std::string, 3>> cells;   // slot, rarity, quality by row index
    std::array<std::string, 10> blocks;              // state text by Block
    std::string equipped, locked, equippedLocked;
};
struct Candidate {
    std::size_t index{};   // into the scan's rows of this kind
    Block block{};
    bool ticked{};
};
// The rows the current rule matches, sorted, and the guids each action would send. Rebuilt when
// the scan, the rules, the guards or the ticks change.
struct Selection {
    std::uint64_t generation{};
    int mode{-1};
    Rule rule, keep;
    Guards guards;
    std::uint64_t ticks{};
    int category{};              // accessory list category: 0 all, 1 blank, 2 piggy
    std::uint64_t particleMask{};// accessory list particle filter; 0 means all
    std::vector<Candidate> list;
    std::vector<std::int32_t> lockIds, unlockIds, smeltIds;
};

constexpr auto kRequiredUiSize = offsetof(CabbirdUiServiceV1, button_selected) + sizeof(CabbirdUiServiceV1::button_selected);

struct Layout {
    float scale{1}, digit{9}, available{};

    void Measure(const CabbirdUiServiceV1* ui) {
        *this = {};
        if (ui->struct_size >= offsetof(CabbirdUiServiceV1, overlay_measure_text) + sizeof(ui->overlay_measure_text) &&
            ui->overlay_measure_text) {
            float w{}, h{};
            ui->overlay_measure_text(ui->user, StringView("0"), 0.0f, &w, &h);
            if (h > 0) scale = std::clamp(h / 16.0f, 1.0f, 4.0f);
            digit = std::max(w, 9.0f * scale);
        }
        float width{}, height{};
        if (ui->struct_size >= offsetof(CabbirdUiServiceV1, get_window_size) + sizeof(ui->get_window_size) &&
            ui->get_window_size) ui->get_window_size(ui->user, &width, &height);
        available = std::max(0.0f, (width > 0 ? width : 640.0f) - 48.0f * scale); // padding and scrollbar
    }
    float TextWidth(const CabbirdUiServiceV1* ui, std::string_view label) const {
        label = label.substr(0, label.find("##"));
        float w{}, h{};
        if (ui->struct_size >= offsetof(CabbirdUiServiceV1, overlay_measure_text) + sizeof(ui->overlay_measure_text) &&
            ui->overlay_measure_text) ui->overlay_measure_text(ui->user, StringView(label), 0, &w, &h);
        return w > 0 ? w : digit * static_cast<float>(label.size());
    }
    float Input(float base = 150, int digits = 10) const {
        const float frame = 16.0f * scale * 1.6f;
        return std::max(base * scale, digit * static_cast<float>(digits) + 2.5f * frame + 12 * scale);
    }
    int Columns(float item, float gap) const {
        return std::clamp(static_cast<int>((available + gap * scale) / (item + gap * scale)), 1, 3);
    }
    std::string Field(const CabbirdUiServiceV1* ui, const std::string& label, float width) const {
        const bool stack = width + TextWidth(ui, label) + 8 * scale > available;
        if (stack) ui->text(ui->user, StringView(label.substr(0, label.find("##"))));
        ui->set_next_item_width(ui->user, width);
        if (label.find("##") == std::string::npos) return (stack ? "" : label) + "###" + label;
        return stack ? "##" + label : label;
    }
};

struct Context {
    const CabbirdCoreServiceV1* core{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    sdk::Localizer text;
    ConfigStore config;
    Names names;
    equiphelper::Costs costs;   // offline enhance/piggy cost asset, loaded once
    std::string costsError;     // why the asset could not be used (empty when loaded)
    CabbirdGenerationHandleV1 window{}, cleanup{};
    native::Cache cache;

    // Game domain.
    Settings settings;
    equiphelper::game::Tables tables;
    equiphelper::game::Runner runner;
    equiphelper::game::UpgradeRunner upgradeRunner;
    equiphelper::game::CraftRunner craftRunner;
    equiphelper::popup::UiOpenMute craftMute;
    bool enhanceFatal{};        // an enhance run latched fatally; refuse new runs until reload
    int piggyParticle{};        // the particle currency of the running piggy smelt
    // T26 one-key overflow guard orchestration (all written in the Game domain).
    bool chainEnhance{};                        // craft succeeded -> enhance after the next rescan
    equiphelper::EnhanceSettings chainSettings; // the enhance snapshot the chained pass runs with
    std::uint32_t chainOwner{};                 // the account the craft/chain flow started on
    bool pendingEnhanceAfterScan{};             // a chained enhance waits for a fresh scan to land
    bool overflowFlow{};                        // a craft-initiated flow (auto or manual) is running
    bool autoRun{};                             // the active run was started by the background watch
    bool pendingWatchEval{};                    // a watch found a particle over trigger; plan once a scan lands
    std::uint64_t watchBeforeGen{};             // the scan generation when the watch asked for a rescan
    std::uint32_t watchOwner{};                 // the account that armed the pending watch eval
    ULONGLONG watchDeadline{};                  // give up the pending watch eval after this time
    std::string lastWatchSkip;                  // the last watch skip reason, to log each reason once
    std::string lastEvalSummary;                // the last watch eval summary line, logged only on change
    // Idle cache: when a watch scan found a particle over trigger but there was nothing to do, that
    // scan's accessory items (plus owner, settings and the accessory count) are kept here. While the
    // account, settings and accessory count stay the same the next watch reads only the live balances
    // and re-runs the two (pure) plan builders over the cached items; if both stay empty it skips the
    // whole rescan and logs the (deduplicated) no-work skip. A forced rescan after kMaxCachedSkips
    // catches item changes the balance/count miss (a manual unlock, an unequip).
    struct WatchCache {
        bool valid{};
        std::uint32_t owner{};
        Settings settings;
        std::vector<equiphelper::Item> items;   // cached accessory items from that no-work scan
        int accessoryCount{};                    // guid-list count at that scan, the cheap invalidation key
        int skips{};                             // consecutive cached skips; force a rescan at the cap
    } watchCache;
    static constexpr int kMaxCachedSkips = 10;  // force a real scan after this many cached no-work skips
    // overflowAutoFailed is read on the Render thread and written on the Game thread, so it is atomic.
    std::atomic<bool> overflowAutoFailed{false}; // the last auto run failed permanently; a manual run re-arms it
    // A transient auto failure never latches; it waits (overflowRetryDelay x a growing backoff factor)
    // then retries. overflowRetryWaiting is read on the Render thread for the status line, so it is
    // atomic; the timer and count are Game-thread only.
    std::atomic<bool> overflowRetryWaiting{false};
    ULONGLONG overflowRetryAt{};                // the watch skips until this time after a transient failure
    int overflowTransientFails{};               // consecutive transient auto failures; grows the retry wait
    bool autoCancelRequested{};                 // a manual cancel hit an in-flight auto run; latch it hard (Game thread only)
    ULONGLONG overflowNextCheck{};              // next background watch time
    struct Scan {
        bool active{};
        int kind{};
        bool listed{};
        std::vector<std::int32_t> guids;
        std::size_t index{};
        std::array<std::vector<Row>, 2> rows;
        std::uint32_t owner{};
        int accessoryListed{};   // accessory guids listed (captured when kind 0 finishes)
    } scan;
    std::uint64_t generation{};
    bool rescan{};   // a run ended on a failure; read the bag again once the game answers
    ULONGLONG nextTick{}, retryAt{};
    ULONGLONG heldUntil{};   // a command the runtime did not take waits this long before the next try
    int failures{};   // scan starts or steps failed in a row, for the retry backoff
    std::string lastError;

    // Shared through atomics only.
    std::atomic<std::shared_ptr<const View>> view;
    std::atomic<std::shared_ptr<const OpView>> op;
    std::atomic<std::shared_ptr<const FatalLatch>> fatal;
    std::atomic<std::shared_ptr<const Settings>> pendingSettings;
    std::atomic<std::shared_ptr<const Command>> command;
    std::atomic<ULONGLONG> seenAt{0};

    // Render domain.
    Layout layout;
    Settings draft;
    int tab{};
    std::array<int, 2> mode{};   // 0 lock rule, 1 smelt rule
    std::array<std::set<std::int32_t>, 4> excluded;   // unticked guids by kind and mode
    std::array<std::uint64_t, 4> excludedVersion{};
    std::array<Derived, 2> derived;
    std::array<Selection, 2> selections;
    bool showSettings{};
    bool armed{};                // the first click of a two-click action
    Action armedAction{};
    std::uint64_t armedGeneration{};
    std::vector<std::int32_t> armedIds;   // exactly what the second click would send
    equiphelper::EnhanceSettings armedEnhance;   // M3: enhance settings the armed plan was built with
    int piggyChoice{};           // M4: index 0..8 of the chosen particle
    int listCategory{};          // accessory list: 0 all, 1 blank white/green, 2 piggy (enhanced white/green)
    std::uint64_t listParticleMask{};   // accessory list: bit i set means show particle 700+i; 0 means all
    std::uint32_t ticksOwner{};           // the account the unticked guids belong to
    ULONGLONG lastDrawAt{};               // on_draw stops while the window is closed or the overlay hidden
    std::string openSection;
    std::map<std::string, int> sectionPage;

    // M5: the enhance and piggy plans are rebuilt only when their inputs change, not every frame.
    // The key is the scan generation (balances and items come from one scan) plus the settings or
    // selection the plan depends on.
    struct EnhanceCache {
        bool valid{};
        std::uint64_t generation{};
        equiphelper::EnhanceSettings settings;
        equiphelper::EnhancePlan plan;
        std::vector<std::int32_t> guids;
    } enhanceCache;
    struct PiggyCache {
        bool valid{};
        std::uint64_t generation{};
        int choice{-1};
        Rule keep;
        Guards guards;
        equiphelper::PiggyPlan plan;
        std::vector<std::int32_t> guids;
    } piggyCache;
    // T26: the make-green plan, rebuilt only when the scan or the enhance/craft settings change.
    struct CraftCache {
        bool valid{};
        std::uint64_t generation{};
        equiphelper::EnhanceSettings enhance;
        equiphelper::CraftSettings craft;
        equiphelper::CraftPlan plan;
        std::map<std::pair<int, int>, int> pieces;
        bool hasEnhanceWork{};   // the enhance plan over the current items has at least one step
    } craftCache;
    bool armedCraftChain{};                          // the armed one-key run will enhance after crafting
    std::vector<equiphelper::CraftStep> armedCraftSteps;  // exactly the steps the second click sends
    equiphelper::CraftSettings armedCraftSet;        // the craft snapshot the armed run was built with
};

void Log(Context& c, std::uint32_t level, const std::string& line) {
    c.core->log(c.core->user, level, StringView("EquipHelper: " + line));
}

std::string ActionName(const sdk::Localizer& text, Kind kind, Action action) {
    switch (action) {
    case Action::Lock: return text.Text("op.lock", "Lock");
    case Action::Unlock: return text.Text("op.unlock", "Unlock");
    case Action::Upgrade: return text.Text("op.upgrade", "Enhance");
    case Action::Craft: return text.Text("op.craft", "Make green");
    case Action::SmeltPiggy: return text.Text("op.smelt", "Smelt");
    default: return kind == Kind::Accessory ? text.Text("op.smelt", "Smelt") : text.Text("op.decompose", "Decompose");
    }
}
std::string CodeText(const sdk::Localizer& text, std::int32_t code) {
    using namespace equiphelper::game;
    switch (code) {
    case kTooFrequent: return text.Text("error.too-frequent", "requests too frequent");
    case kNoReply: return text.Text("error.no-reply", "the server did not answer");
    case kUnconfirmed: return text.Text("error.unconfirmed", "answered but the items are still in the bag; not sent again");
    case kAccountChanged: return text.Text("error.account", "the account changed");
    case kCancelled: return text.Text("error.cancelled", "stopped");
    case kUnavailable: return text.Text("error.unavailable", "the bag is not available");
    case kSendFailed: return text.Text("error.send", "the request could not be sent");
    case kReconcileMismatch: return text.Text("error.reconcile", "the essence change did not match the table; rescan");
    case kFatalEssence: return text.Text("error.fatal", "a protected essence was consumed; enhance locked until reload");
    case kLevelUnconfirmed: return text.Text("error.level", "answered but the level did not rise; rescan");
    case kCraftNoDeduct: return text.Text("error.craft-no-deduct", "the order was sent but no material was deducted; stopped");
    case kCraftMismatch: return text.Text("error.craft-mismatch", "the material deduction did not match the recipe; stopped");
    case kCraftNoFinish: return text.Text("error.craft-no-finish", "the order may still be crafting; the piece will reach the bag later");
    case kCraftQueueBusy: return text.Text("error.craft-queue", "the quick-production queue is busy; try again later");
    case kProductUnavailable: return text.Text("error.craft-unavailable", "the production module is not available");
    case kCraftAllSkipped: return text.Text("error.craft-all-skipped", "every recipe was locked or short on materials; nothing made");
    case kInBattle: return text.Text("error.in-battle", "in battle; enhance is unavailable, try again after leaving combat");
    case 10019: case 10013: case 10036: return text.Text("error.equipped", "an item is equipped");
    case 10021: case 10035: return text.Text("error.locked", "an item is locked");
    case 10027: case 10026: return text.Text("error.missing", "an item no longer exists");
    case 10591: return text.Text("error.smelt-limit", "the smelt limit is reached");
    default: {
        const auto value = std::to_string(code);
        const std::string_view args[]{value};
        return text.Format("error.code", "server code {0}", args);
    }
    }
}

// ---------------------------------------------------------------- Game domain

void Publish(Context& c, bool unavailable = false) {
    auto view = std::make_shared<View>();
    if (const auto old = c.view.load()) {
        view->rows = old->rows; view->ready = old->ready; view->owner = old->owner;
        view->balances = old->balances; view->balancesRead = old->balancesRead;
        view->accessoryListed = old->accessoryListed;
    }
    view->generation = c.generation;
    view->scanning = c.scan.active;
    view->unavailable = unavailable;
    view->stale = c.rescan;
    c.view.store(std::move(view));
}
void PublishOp(Context& c) {
    auto op = std::make_shared<OpView>();
    op->active = c.runner.Active();
    op->kind = c.runner.GetKind();
    op->action = c.runner.GetAction();
    op->total = c.runner.Total();
    op->done = c.runner.Done();
    op->skipped = c.runner.Skipped();
    op->code = c.runner.Code();
    c.op.store(std::move(op));
}
void PublishUpgradeOp(Context& c) {
    auto op = std::make_shared<OpView>();
    op->active = c.upgradeRunner.Active();
    op->kind = Kind::Accessory;
    op->action = Action::Upgrade;
    op->total = c.upgradeRunner.Total();
    op->done = c.upgradeRunner.Done();
    op->skipped = c.upgradeRunner.Skipped();
    op->code = c.upgradeRunner.Code();
    c.op.store(std::move(op));
    if (c.upgradeRunner.Fatal() && !c.enhanceFatal) {
        c.enhanceFatal = true;
        auto latch = std::make_shared<FatalLatch>();
        latch->guid = c.upgradeRunner.FatalGuid();
        latch->config = c.upgradeRunner.FatalConfig();
        latch->essence = c.upgradeRunner.FatalEssence();
        latch->amount = c.upgradeRunner.FatalAmount();
        c.fatal.store(std::move(latch));
    }
}
void PublishCraftOp(Context& c) {
    auto op = std::make_shared<OpView>();
    op->active = c.craftRunner.Active();
    op->kind = Kind::Accessory;
    op->action = Action::Craft;
    op->total = c.craftRunner.Total();
    op->done = c.craftRunner.Done();
    op->skipped = c.craftRunner.Skipped();
    op->code = c.craftRunner.Code();
    c.op.store(std::move(op));
}
// A run that never started: code 0 means the list changed under the window.
void PublishRefusal(Context& c, const Command& command, std::int32_t code) {
    auto op = std::make_shared<OpView>();
    op->kind = command.kind;
    op->action = command.action;
    op->total = static_cast<int>(command.guids.size());
    op->code = code;
    op->changed = code == 0;
    c.op.store(std::move(op));
}
// The bag must be read again from `at` on; until then the window treats its list as out of date.
void Owe(Context& c, ULONGLONG at) {
    c.rescan = true;
    c.retryAt = at;
    Publish(c);
}
// 2 s, doubling up to 30 s while the bag keeps failing to read; Refresh starts over.
ULONGLONG Backoff(Context& c, ULONGLONG now) {
    const auto wait = std::min<ULONGLONG>(30000, 2000ULL << std::min(c.failures, 4));
    ++c.failures;
    return now + wait;
}
bool Empty(const View& view) { return !view.rows || ((*view.rows)[0].empty() && (*view.rows)[1].empty()); }

// A requested scan stays owed (rescan) until one completes, so a start that fails or a scan that
// is cut off is tried again once the game answers.
void StartScan(Context& c, native::Runtime& r, ULONGLONG now) {
    c.rescan = true;
    const auto owner = cabbird::plugins::inventory::Owner(r);
    if (owner == 0 || !equiphelper::game::TablesReady(r) || !equiphelper::game::Manager(r, Kind::Accessory) ||
        !equiphelper::game::Manager(r, Kind::Soul)) {
        c.retryAt = Backoff(c, now);
        Publish(c, true);
        return;
    }
    c.scan = {};
    c.scan.active = true;
    c.scan.owner = owner;
    Publish(c);
}

void ScanStep(Context& c, native::Runtime& r, ULONGLONG now) {
    auto& scan = c.scan;
    // A scan spans many frames; one cut by a logout or account switch is dropped and read again.
    if (cabbird::plugins::inventory::Owner(r) != scan.owner) {
        scan = {};
        Owe(c, now);
        return;
    }
    const auto kind = static_cast<Kind>(scan.kind);
    auto* manager = equiphelper::game::Manager(r, kind);
    native::Require(manager != nullptr, "item manager unavailable");
    if (!scan.listed) {
        scan.guids = equiphelper::game::Guids(r, manager, kind);
        scan.index = 0;
        scan.listed = true;
        return;
    }
    for (std::size_t n{}; n < kScanStep && scan.index < scan.guids.size(); ++n) {
        auto* object = equiphelper::game::Find(r, manager, kind, scan.guids[scan.index++]);
        if (!object) continue;
        Row row;
        row.item = equiphelper::game::ReadItem(r, c.tables, kind, object);
        const auto& info = c.tables.Get(r, kind, row.item.config);
        const auto* name = c.names.Find(kind == Kind::Accessory ? Names::Accessory : Names::Soul, row.item.config);
        row.name = name ? *name : info.name;
        if (row.name.empty()) row.name = "#" + std::to_string(row.item.config);
        if (kind == Kind::Accessory && row.item.set > 0) {
            const auto* set = c.names.Find(Names::Set, row.item.set);
            row.setName = set ? *set : c.tables.SetName(r, row.item.set);
            if (row.setName.empty()) row.setName = "#" + std::to_string(row.item.set);
        }
        scan.rows[scan.kind].push_back(std::move(row));
    }
    if (scan.index < scan.guids.size()) return;
    if (scan.kind == 0) { scan.accessoryListed = static_cast<int>(scan.guids.size()); scan.kind = 1; scan.listed = false; return; }
    auto view = std::make_shared<View>();
    view->rows = std::make_shared<const Rows>(std::move(scan.rows));
    view->owner = scan.owner;
    view->ready = true;
    view->accessoryListed = scan.accessoryListed;   // the count that produced these items
    view->generation = ++c.generation;
    // Read the particle/essence/material/uni snapshot for the overview and plan builders. A read
    // failure (world not fully ready) leaves balances zeroed and marks them unread.
    try { view->balancesRead = equiphelper::game::ReadBalances(r, c.costs, view->balances); } catch (...) { view->balancesRead = false; }
    scan = {};
    c.rescan = false;
    c.failures = 0;
    // Right after login the bag may not have arrived yet; an empty bag is read again shortly.
    if (Empty(*view)) c.retryAt = now + 3000;
    c.view.store(std::move(view));
}

bool AllowedNow(Context& c, native::Runtime& r, Kind kind, Action action, native::Object* object) {
    const auto item = equiphelper::game::ReadItem(r, c.tables, kind, object);
    switch (action) {
    case Action::Lock: return item.known && !item.locked;
    case Action::Unlock: return item.known && item.locked;
    case Action::SmeltPiggy: {
        // The piggy list bypasses the enhanced guard, but every other protection still applies and
        // the particle must not overflow its cap once this item's stored return is credited.
        if (!item.known || item.rarity > 1 || item.level <= 0 || item.locked || item.equipped) return false;
        // The lock rule and the live guards (starred/gold/legend) still protect the item; only the
        // enhanced guard is lifted, since the piggy smelt targets enhanced items (M4).
        Guards piggyGuards = c.settings.guards;
        piggyGuards.enhanced = 0;
        if (equiphelper::SmeltBlock(item, Kind::Accessory, LockRule(c.settings, Kind::Accessory), piggyGuards) != Block::None) return false;
        const auto* cost = c.costs.Find(item.config);
        if (!cost || cost->particle != c.piggyParticle) return false;
        if (item.level >= static_cast<int>(cost->ret.size())) return false;
        long long back = 0;
        for (const auto& ci : cost->ret[static_cast<std::size_t>(item.level)])
            if (ci[0] == 10 && ci[1] == c.piggyParticle) back += ci[2];
        if (back <= 0) return false;
        auto* mine = equiphelper::game::MyPlayer(r);
        const long long cap = equiphelper::game::CurrencyMax(r, mine, c.piggyParticle);
        if (cap <= 0) return false;
        return equiphelper::game::Currency(r, mine, c.piggyParticle) + back <= cap;
    }
    default:
        return equiphelper::Matches(item, SmeltRule(c.settings, kind), kind) &&
            equiphelper::SmeltBlock(item, kind, LockRule(c.settings, kind), c.settings.guards) == Block::None;
    }
}

struct TickInput {
    Context* context{};
    std::shared_ptr<const Command> command;
    bool autoScan{};
    bool autoWatch{};   // the background overflow guard is due this frame
    ULONGLONG now{};
    bool entered{};   // Tick ran; otherwise the command was not handled
};

void LogFinished(Context& c) {
    Log(c, c.runner.Code() == 0 ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        "done " + std::to_string(c.runner.Done()) + "/" + std::to_string(c.runner.Total()) +
        " skipped=" + std::to_string(c.runner.Skipped()) + " code=" + std::to_string(c.runner.Code()));
}
void LogFinishedUpgrade(Context& c) {
    Log(c, c.upgradeRunner.Code() == 0 ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        "upgrade done " + std::to_string(c.upgradeRunner.Done()) + "/" + std::to_string(c.upgradeRunner.Total()) +
        " skipped=" + std::to_string(c.upgradeRunner.Skipped()) + " code=" + std::to_string(c.upgradeRunner.Code()) +
        (c.upgradeRunner.Fatal() ? " FATAL" : ""));
}
void LogFinishedCraft(Context& c) {
    Log(c, c.craftRunner.Code() == 0 ? CABBIRD_CORE_LOG_LEVEL_V1_INFO : CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
        std::string(c.autoRun ? "auto " : "") + "craft done " + std::to_string(c.craftRunner.Done()) + "/" +
        std::to_string(c.craftRunner.Total()) + " skipped=" + std::to_string(c.craftRunner.Skipped()) +
        " code=" + std::to_string(c.craftRunner.Code()));
}
// A transient outcome is a timing/connectivity failure that a fresh scan-and-retry can clear, so it
// does not latch the auto guard permanently; every other failure (reconcile/craft mismatch, fatal,
// account change, manual cancel, unknown code) latches at once. The craft-queue/product/all-skipped
// skips are handled apart (not failures) and never reach here as transient.
bool IsTransientFail(std::int32_t code) {
    using namespace equiphelper::game;
    return code == kNoReply || code == kUnavailable || code == kSendFailed ||
           code == kCraftNoDeduct || code == kCraftNoFinish;
}
// Records the outcome of an auto (background-watch) run and updates the retry state. Only called for
// auto runs. A success clears the latch and the transient counter. A transient failure (no reply,
// connectivity) never latches: it arms a delayed retry whose wait grows with the consecutive-failure
// count (overflowRetryDelay x RetryBackoffFactor, capped at 8x) so a persistent outage backs off
// without ever permanently pausing the guard. A transient skip (queue busy / module unavailable /
// all skipped / in battle) is not a failure either and simply retries next interval. Only a hard
// failure (reconcile/craft mismatch, fatal, account change, manual cancel, unknown code) latches.
void ResetOverflowRetry(Context& c) {
    c.overflowTransientFails = 0;
    c.overflowRetryAt = 0;
    c.overflowRetryWaiting.store(false);
}
void RegisterAutoOutcome(Context& c, ULONGLONG now, bool ok, bool transientSkip, std::int32_t code) {
    c.autoRun = false;
    if (ok) { c.overflowAutoFailed = false; ResetOverflowRetry(c); return; }
    if (transientSkip) return;   // queue busy / module unavailable / all skipped / in battle: retry next interval
    // A manual cancel of an auto flow latches at once, whatever code the (possibly still-observing)
    // runner ended on; the cancel request is recorded on the Game thread and consumed here.
    if (c.autoCancelRequested) { c.autoCancelRequested = false; c.overflowAutoFailed = true; ResetOverflowRetry(c); return; }
    if (IsTransientFail(code)) {
        // A transient failure never latches; it waits a growing interval and retries. The wait is
        // overflowRetryDelay x min(2^(n-1), 8) for the nth consecutive transient failure.
        ++c.overflowTransientFails;
        const double wait = c.settings.overflowRetryDelay *
            static_cast<double>(equiphelper::RetryBackoffFactor(c.overflowTransientFails)) * 1000.0;
        c.overflowRetryAt = now + static_cast<ULONGLONG>(wait);
        c.overflowRetryWaiting.store(true);
        return;
    }
    c.overflowAutoFailed = true; ResetOverflowRetry(c);   // hard failure
}
// On a no-reply outcome, log the five battle probes (booleans only) so a silent server refusal can
// be told from a genuine connectivity drop, and so the gate can be corrected if a combat state the
// two gating probes miss shows up in the other flags. The probes are the runner's snapshot
// taken when the reply window lapsed, not a fresh read at settlement.
void LogNoReplyProbes(Context& c) {
    const auto& p = c.upgradeRunner.NoReplyProbe();
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO,
        "no reply; battle probes controlling=" + std::to_string(p.controlling ? 1 : 0) +
        " mine=" + std::to_string(p.mine ? 1 : 0) + " field=" + std::to_string(p.field ? 1 : 0) +
        " kibo=" + std::to_string(p.kibo ? 1 : 0) + " boss=" + std::to_string(p.boss ? 1 : 0));
}
// One settlement for an enhance run that has ended, reached whether it finished normally, was
// cancelled while still Picking, or ended on a Tick exception (the caller guards on TakeFinished()
// so this fires exactly once). It records the auto outcome (latch, delayed retry or clear), clears the
// auto and craft-flow flags, logs, publishes and owes a rescan at oweAt. A manual cancel of an auto
// run counts as a (hard) failure (Code() is non-zero then). An in-battle stop is a skip, not a failure.
void SettleUpgrade(Context& c, ULONGLONG now, ULONGLONG oweAt) {
    PublishUpgradeOp(c);
    LogFinishedUpgrade(c);
    if (c.upgradeRunner.Code() == equiphelper::game::kNoReply) LogNoReplyProbes(c);
    const bool ok = c.upgradeRunner.Code() == 0 && !c.upgradeRunner.Fatal();
    // An in-battle stop counts as a skip: no failure, no retry wait, no latch; the next interval's
    // own in-battle gate re-judges once combat ends.
    const bool inBattleSkip = c.upgradeRunner.Code() == equiphelper::game::kInBattle;
    if (c.autoRun) RegisterAutoOutcome(c, now, ok, inBattleSkip, c.upgradeRunner.Code());
    // a chained enhance that is part of a craft flow re-arms auto only when it actually advanced at
    // least one step. A standalone enhance-tab run (overflowFlow false) never clears the latch.
    else if (c.overflowFlow && ok && c.upgradeRunner.Done() >= 1) { c.overflowAutoFailed = false; ResetOverflowRetry(c); }
    c.overflowFlow = false;   // the craft/chain flow (if any) ends here
    Owe(c, oweAt);
}
// Only one run (lock/smelt/piggy, enhance or craft) is ever in flight.
bool Busy(const Context& c) { return c.runner.Active() || c.upgradeRunner.Active() || c.craftRunner.Active(); }

// the one accessory-item list used by both the Game-domain plan builders (chain / auto watch)
// and the Render-domain previews, so the two never drift. Defined here so the Game domain can use it.
std::vector<equiphelper::Item> AccessoryItems(const View& view) {
    std::vector<equiphelper::Item> items;
    if (view.rows) {
        const auto& list = (*view.rows)[0];
        items.reserve(list.size());
        for (const auto& row : list) items.push_back(row.item);
    }
    return items;
}
// Started: an enhance run began. Nothing: the account is right but there is nothing to enhance.
// Abandoned: the chain could not run (account changed, fatal latch, cost asset gone) — a failure.
enum class ChainResult { Started, Nothing, Abandoned };
// Starts the chained enhance pass from a fresh scan (after a craft run), using the stored enhance
// snapshot and a plan rebuilt here so the new pieces are included.
ChainResult StartChainEnhance(Context& c, native::Runtime& r) {
    const auto view = c.view.load();
    if (c.enhanceFatal || !c.costs.Loaded() || !view || !view->ready || !view->balancesRead) return ChainResult::Abandoned;
    // the chained enhance must run on the same account that started the craft. If the account
    // changed while waiting for the scan, abandon it (the caller treats this as a failure, not an
    // empty run) so a fresh account is never enhanced from the old account's snapshot.
    if (view->owner != c.chainOwner || cabbird::plugins::inventory::Owner(r) != c.chainOwner) return ChainResult::Abandoned;
    const auto items = AccessoryItems(*view);
    const auto plan = equiphelper::BuildEnhancePlan(items, view->balances, c.chainSettings, c.costs);
    std::vector<std::int32_t> guids;
    std::set<std::int32_t> seen;
    for (const auto& st : plan.steps) if (seen.insert(st.guid).second) guids.push_back(st.guid);
    if (guids.empty()) return ChainResult::Nothing;
    c.upgradeRunner.Begin(r, view->owner, guids, &c.costs, c.chainSettings, static_cast<int>(plan.steps.size()));
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, std::string(c.autoRun ? "auto " : "") + "chain enhance target=" +
        std::to_string(c.chainSettings.target) + " items=" + std::to_string(guids.size()) +
        " steps=" + std::to_string(plan.steps.size()));
    PublishUpgradeOp(c);
    return ChainResult::Started;
}

// logs a watch skip reason only when it differs from the previous one, so a steady state (e.g.
// home-busy every interval) does not flood the log. Any run that actually proceeds clears this.
bool AnyParticleOverTrigger(const Context& c, const equiphelper::Balances& balances, const equiphelper::EnhanceSettings& enh) {
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        if (!enh.particles[static_cast<std::size_t>(i)]) continue;
        const long long cur = balances.particle[static_cast<std::size_t>(i)];
        const long long cap = balances.particleCap[static_cast<std::size_t>(i)];
        if (cap > 0 && cur * 100 >= cap * static_cast<long long>(c.settings.overflowTriggerPercent)) return true;
    }
    return false;
}
void LogWatchSkip(Context& c, const std::string& reason) {
    if (c.lastWatchSkip == reason) return;
    c.lastWatchSkip = reason;
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "overflow watch skipped: " + reason);
}

// The background overflow guard (§5, default off). each interval it reads the LIVE balances (not
// a possibly hours-old view) to decide whether any selected particle is over its trigger; only then
// does it ask for a fresh scan and set pendingWatchEval, so the plan is built and the run started from
// freshly scanned items once that scan lands (EvalWatchAfterScan). It does nothing (logging the reason
// once) while busy, fatally latched, after a failed auto run, out of battle-/home-readiness, etc. The
// caller gates on !Busy and schedules it.
void RunOverflowWatch(Context& c, native::Runtime& r, ULONGLONG now) {
    std::string skip;
    if (c.enhanceFatal) skip = "fatal-latched";
    else if (c.overflowAutoFailed.load()) skip = "previous-auto-failed";
    else if (now < c.overflowRetryAt) skip = "retry-wait";   // transient failure; waiting to retry
    else if (!c.costs.Loaded() || !c.costs.CraftLoaded()) skip = "cost-asset-missing";
    else {
        c.overflowRetryWaiting.store(false);   // the retry window has passed; no longer waiting
        const auto owner = cabbird::plugins::inventory::Owner(r);
        if (owner == 0 || !equiphelper::game::TablesReady(r) ||
            !equiphelper::game::Manager(r, Kind::Accessory) || !equiphelper::game::Manager(r, Kind::Soul))
            skip = "world-not-ready";
        else if (equiphelper::game::InBattle(r))
            skip = "in-battle";   // a real battle gate, independent of the home-store check below
        // ProductModule is only reached once the world is ready (and no longer throws), so a load
        // mid-flight reads as world-/home-not-ready rather than an exception out of the watch.
        else if (auto* module = equiphelper::game::ProductModule(r); !module || !equiphelper::game::QuickQueueIdle(r, module))
            skip = "home-busy";   // the home store / quick-production queue is also unusable in battle
        else {
            // read the live balances now; a stale view must not drive the trigger.
            equiphelper::Balances balances;
            bool read = false;
            try { read = equiphelper::game::ReadBalances(r, c.costs, balances); } catch (...) { read = false; }
            if (!read) { skip = "balances-unread"; }
            else if (!AnyParticleOverTrigger(c, balances, EnhanceOf(c.settings))) {
                return;   // nothing to burn yet; not a block, so not logged
            } else {
                // Over the trigger. Before paying for a full rescan, see whether the cheap state
                // (account, settings, accessory count) still matches the last no-work scan; if so,
                // re-run the two pure plan builders over the cached items with the fresh live balances.
                // Both empty means there is still nothing to do, so skip the rescan. A forced
                // rescan after kMaxCachedSkips catches item changes the count/balance miss.
                const int accCount = equiphelper::game::AccessoryCount(r, equiphelper::game::Manager(r, Kind::Accessory));
                if (c.watchCache.valid && c.watchCache.owner == owner && c.watchCache.settings == c.settings &&
                    c.watchCache.accessoryCount == accCount && c.watchCache.skips < Context::kMaxCachedSkips) {
                    const auto enh = EnhanceOf(c.settings);
                    const auto craftPlan = equiphelper::BuildCraftPlan(c.watchCache.items, balances, enh, CraftOf(c.settings), c.costs);
                    const bool enhWork = !c.settings.craftOnly &&
                        !equiphelper::BuildEnhancePlan(c.watchCache.items, balances, enh, c.costs).steps.empty();
                    if (craftPlan.steps.empty() && !enhWork) {
                        ++c.watchCache.skips;
                        LogWatchSkip(c, "no-work");
                        return;
                    }
                }
                // Cache missed, expired, or the re-simulation found work: request a fresh scan and
                // evaluate + run once it lands. The cache no longer applies to this reading.
                c.watchCache.valid = false;
                c.watchBeforeGen = c.generation;
                StartScan(c, r, now);
                // arm the pending eval only once the scan actually started (StartScan stands down
                // without setting scan.active when the world is not ready, and a throw never reaches
                // here). Record the account and a deadline so a scan that never lands, or an account
                // switch, clears the flag in EvalWatchAfterScan instead of spinning forever.
                if (c.scan.active) {
                    c.pendingWatchEval = true;
                    c.watchOwner = owner;
                    c.watchDeadline = now + static_cast<ULONGLONG>(c.settings.overflowScanTimeout * 1000.0);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "overflow watch over trigger; scanning to plan");
                }
                return;
            }
        }
    }
    LogWatchSkip(c, skip);
}

// Short, non-localized reason codes for the eval summary log. Not shown in the UI.
const char* EnhanceBlockCode(equiphelper::EnhanceBlock b) {
    using B = equiphelper::EnhanceBlock;
    switch (b) {
    case B::EssenceForbidden: return "EssenceForbidden";
    case B::EssenceReserve: return "EssenceReserve";
    case B::ParticleFloor: return "ParticleFloor";
    case B::Material: return "Material";
    case B::UniReserve: return "UniReserve";
    case B::MaxLevel: return "MaxLevel";
    default: return "None";
    }
}
const char* CraftBlockCode(equiphelper::CraftBlock b) {
    using B = equiphelper::CraftBlock;
    switch (b) {
    case B::NoSurplus: return "NoSurplus";
    case B::NoRecipe: return "NoRecipe";
    case B::AbsorbedByBlanks: return "AbsorbedByBlanks";
    case B::MaxCount: return "MaxCount";
    case B::Material: return "Material";
    case B::Essence: return "Essence";
    default: return "None";
    }
}
// one summary line of why the watch did or did not act, built from the two plans over the fresh
// scan. Only counts and balances (never guids, config ids or account ids). The caller logs it only
// when it differs from the previous summary, so a steady state does not flood the log.
std::string BuildEvalSummary(const Context& c, const equiphelper::Balances& bal, const equiphelper::EnhanceSettings& enh,
                             const equiphelper::CraftPlan& craft, const equiphelper::EnhancePlan& enhance) {
    std::string s = "over=[";
    bool first = true;
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        if (!enh.particles[static_cast<std::size_t>(i)]) continue;
        const long long cur = bal.particle[static_cast<std::size_t>(i)], cap = bal.particleCap[static_cast<std::size_t>(i)];
        if (cap <= 0 || cur * 100 < cap * static_cast<long long>(c.settings.overflowTriggerPercent)) continue;
        if (!first) s += " ";
        first = false;
        s += std::to_string(equiphelper::kParticleFirst + i) + "=" + std::to_string(cur) + "/" + std::to_string(cap);
    }
    s += "] craft=pieces:" + std::to_string(craft.pieceCount);
    for (const auto& b : craft.blocked) s += " " + std::to_string(b.particle) + ":" + CraftBlockCode(b.reason);
    s += " enh=cand:" + std::to_string(enhance.candidateCount) + " steps:" + std::to_string(enhance.steps.size());
    std::map<int, int> byReason;
    for (const auto& b : enhance.blocked) ++byReason[static_cast<int>(b.reason)];
    for (const auto& [reason, count] : byReason)
        s += " " + std::string(EnhanceBlockCode(static_cast<equiphelper::EnhanceBlock>(reason))) + "=" + std::to_string(count);
    s += " ess31=" + std::to_string(bal.essence[0]) + " ess32=" + std::to_string(bal.essence[1]) +
         " uni=" + std::to_string(bal.uni);
    return s;
}

// runs once a watch-requested scan has landed. Rebuilds the plan from the freshly scanned items
// and balances in the Game domain and starts the auto run; if the trigger slipped or there is nothing
// to do it stands down without latching a failure. Every eval logs a deduplicated summary line.
void EvalWatchAfterScan(Context& c, native::Runtime& r, ULONGLONG now) {
    // the account that armed this eval must still be logged in, and the scan it asked for must
    // land within the (adjustable) timeout; otherwise clear the flag and stand down. These come first
    // so a scan that never lands cannot pin pendingWatchEval forever, and a mid-scan account switch
    // never auto-runs on the new account.
    if (cabbird::plugins::inventory::Owner(r) != c.watchOwner) { c.pendingWatchEval = false; LogWatchSkip(c, "account-changed"); return; }
    if (now > c.watchDeadline) { c.pendingWatchEval = false; LogWatchSkip(c, "scan-timeout"); return; }
    const auto view = c.view.load();
    if (!view || !view->ready || !view->balancesRead || view->generation == c.watchBeforeGen ||
        view->owner == 0 || cabbird::plugins::inventory::Owner(r) != view->owner)
        return;   // the fresh scan has not landed yet (or the account changed); try again next frame
    c.pendingWatchEval = false;
    const auto enh = EnhanceOf(c.settings);
    const auto items = AccessoryItems(*view);
    const bool over = AnyParticleOverTrigger(c, view->balances, enh);
    const auto plan = equiphelper::BuildCraftPlan(items, view->balances, enh, CraftOf(c.settings), c.costs);
    const auto enhancePlan = equiphelper::BuildEnhancePlan(items, view->balances, enh, c.costs);
    const bool enhanceWork = !c.settings.craftOnly && !enhancePlan.steps.empty();
    // log one deduplicated summary of this evaluation (what is over trigger, the two plans and the
    // key balances), whether or not a run follows.
    const auto summary = BuildEvalSummary(c, view->balances, enh, plan, enhancePlan);
    if (c.lastEvalSummary != summary) { c.lastEvalSummary = summary; Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "eval " + summary); }
    if (!over || (plan.steps.empty() && !enhanceWork)) {
        // threshold slipped after the scan, or nothing to craft/enhance. Log the reason once.
        if (over) {
            // Over trigger but nothing to do: cache this scan's accessory items plus the cheap
            // invalidation key (account, settings, accessory count) so the next watch can re-simulate
            // over the cached items with fresh balances and skip the whole rescan while nothing changed.
            c.watchCache = {};
            c.watchCache.valid = true;
            c.watchCache.owner = view->owner;
            c.watchCache.settings = c.settings;
            c.watchCache.items = items;
            // the count that produced `items`, taken from this very scan (not read live, which could
            // include an accessory that arrived mid-scan and is absent from the cached items).
            c.watchCache.accessoryCount = view->accessoryListed;
            c.watchCache.skips = 0;
        }
        LogWatchSkip(c, !over ? "trigger-cleared" : "no-work");
        return;
    }
    // the scan spanned several frames; recheck the transient gates right before committing, so a
    // battle entered or a queue grabbed meanwhile stands the run down (logged, not latched) instead of
    // the runner ending on kCraftQueueBusy/kProductUnavailable and auto-latching as a failure. The
    // product module / queue are only required when this run will actually place a craft order (
    // an enhance-only run that burns existing blanks needs neither).
    if (!equiphelper::game::TablesReady(r) ||
        !equiphelper::game::Manager(r, Kind::Accessory) || !equiphelper::game::Manager(r, Kind::Soul)) {
        LogWatchSkip(c, "world-not-ready"); return;
    }
    if (equiphelper::game::InBattle(r)) { LogWatchSkip(c, "in-battle"); return; }
    if (!plan.steps.empty()) {
        auto* module = equiphelper::game::ProductModule(r);
        if (!module || !equiphelper::game::QuickQueueIdle(r, module)) { LogWatchSkip(c, "home-busy"); return; }
    }
    static_cast<void>(now);
    c.autoRun = true;
    c.autoCancelRequested = false;   // a fresh auto run; no cancel is pending against it yet
    c.overflowFlow = true;
    c.chainOwner = view->owner;               // M1
    c.chainEnhance = !c.settings.craftOnly;
    c.chainSettings = enh;
    c.pendingEnhanceAfterScan = false;
    c.lastWatchSkip.clear();
    c.watchCache.valid = false;   // a run starts; the cached no-work reading no longer applies
    c.craftRunner.Begin(r, view->owner, plan.steps, &c.costs, enh, CraftOf(c.settings));
    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "overflow auto run start pieces=" +
        std::to_string(plan.steps.size()) + " chain=" + std::to_string(c.settings.craftOnly ? 0 : 1));
    PublishCraftOp(c);
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& input = *static_cast<TickInput*>(raw);
    auto& c = *input.context;
    input.entered = true;
    bool answered = false;   // the Run command was started or refused
    try {
        native::Runtime r(*api, &c.cache);
        if (!c.craftRunner.Active() && c.craftMute.Active() && inventory::Owner(r) != c.chainOwner)
            c.craftMute.Clear();
        if (const auto& command = input.command) {
            if (command->type == Command::Cancel) {
                c.craftMute.Clear();
                if (c.craftRunner.Active()) {
                    // A sent order may still finish server-side later; the runner does not resend or
                    // cancel it. Stopping craft also drops the chained enhance. The wrap-up (log, auto
                    // latch, Owe) runs in the unified TakeFinished() block below, so it is not repeated
                    // here (one settlement path for craft, cancel included).
                    c.craftRunner.Cancel(r);
                    c.chainEnhance = false; c.pendingEnhanceAfterScan = false; c.pendingWatchEval = false;
                    if (c.autoRun) c.autoCancelRequested = true;   // settle this as a hard failure, not transient
                } else if (c.pendingEnhanceAfterScan || c.pendingWatchEval || c.chainEnhance) {
                    // no runner is active, but a chained enhance (or a watch waiting for its scan) is
                    // pending in the gap after a craft finished. A cancel must stop that too; an auto
                    // flow latches as failed. (Checked before the other runners: those are inactive here.)
                    c.pendingEnhanceAfterScan = false; c.chainEnhance = false; c.pendingWatchEval = false;
                    // A manual cancel of an auto flow is a hard failure (latches at once).
                    if (c.autoRun) RegisterAutoOutcome(c, input.now, false, false, equiphelper::game::kCancelled);
                    c.overflowFlow = false;
                    PublishCraftOp(c);   // clear the window's busy state
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "cancel dropped pending chain");
                    Owe(c, input.now);
                } else if (c.upgradeRunner.Active()) {
                    // A sent upgrade may still be processed server-side; the runner keeps watching the
                    // bag for a protected-essence loss for one more timeout window (H2). Only finalize
                    // here when the cancel ended it at once (nothing was in flight).
                    const auto upgradeWait = static_cast<ULONGLONG>(c.settings.upgradeTimeout * 1000.0);
                    if (c.autoRun) c.autoCancelRequested = true;   // a cancel during the observe window must still latch hard
                    c.upgradeRunner.Cancel(r, input.now, upgradeWait);
                    // A cancel while still Picking ends the run at once (auto counts as failed); a
                    // cancel with a request in flight keeps observing, so settle later via TakeFinished().
                    if (c.upgradeRunner.TakeFinished()) SettleUpgrade(c, input.now, input.now + upgradeWait);
                    else PublishUpgradeOp(c);
                } else if (c.runner.Active()) {
                    // A smelt still on its way changes the bag later; read it once the reply would be due.
                    const bool pending = c.runner.Cancel(r);
                    PublishOp(c);
                    LogFinished(c);
                    Owe(c, input.now + (pending ? static_cast<ULONGLONG>(c.settings.replyTimeout * 1000.0) : 0));
                } else if (const auto op = c.op.load(); op && op->active) {
                    PublishOp(c);
                }
            } else if (command->type == Command::Scan) {
                if (!c.scan.active && !Busy(c)) { c.failures = 0; StartScan(c, r, input.now); }
            } else if (Busy(c)) {
                answered = true;   // the window already shows the run in progress
            } else if ((command->action == Action::Upgrade || command->action == Action::Craft) && c.enhanceFatal) {
                // A latched fatal essence loss refuses every later enhance run, and the one-key overflow
                // guard with it, until reload.
                PublishRefusal(c, *command, equiphelper::game::kFatalEssence);
                answered = true;
            } else {
                const auto view = c.view.load();
                // A craft (one-key) command carries craftSteps, not guids; it still does work when it
                // only chains an enhance pass (burning down existing blanks).
                const bool emptyWork = command->action == Action::Craft
                    ? (command->craftSteps.empty() && !command->chainEnhance)
                    : command->guids.empty();
                if (c.scan.active || c.rescan || !view || !view->ready || view->generation != command->generation ||
                    emptyWork) {
                    PublishRefusal(c, *command, 0);
                    answered = true;
                } else if (view->owner == 0 || cabbird::plugins::inventory::Owner(r) != view->owner) {
                    PublishRefusal(c, *command, equiphelper::game::kAccountChanged);
                    answered = true;
                    Owe(c, input.now);
                } else if (command->action == Action::Upgrade) {
                    if (!c.costs.Loaded()) { PublishRefusal(c, *command, equiphelper::game::kUnavailable); answered = true; }
                    else {
                        // Run exactly the settings and step count the preview was built with. A
                        // standalone enhance-tab run is not part of a craft flow, so it never re-arms
                        // the overflow auto latch.
                        c.autoRun = false;
                        c.overflowFlow = false;
                        c.watchCache.valid = false;   // a run starts; drop the idle cache
                        c.upgradeRunner.Begin(r, view->owner, command->guids, &c.costs, command->enhance, command->planSteps);
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "start upgrade target=" + std::to_string(command->enhance.target) +
                            " items=" + std::to_string(command->guids.size()) + " steps=" + std::to_string(command->planSteps));
                        PublishUpgradeOp(c);
                        answered = true;
                    }
                } else if (command->action == Action::Craft) {
                    if (!c.costs.Loaded() || !c.costs.CraftLoaded()) { PublishRefusal(c, *command, equiphelper::game::kUnavailable); answered = true; }
                    else {
                        // The one-key overflow guard: make the planned green pieces, then (unless
                        // craft-only) chain into an enhance pass once a fresh scan lands. A real manual
                        // run clears the auto-failed latch, on the same account it started on.
                        c.autoRun = false;
                        c.overflowFlow = true;                  // L3
                        c.chainOwner = view->owner;             // M1
                        c.chainEnhance = command->chainEnhance;
                        c.chainSettings = command->enhance;
                        c.pendingEnhanceAfterScan = false;
                        c.watchCache.valid = false;   // a run starts; drop the idle cache
                        c.craftRunner.Begin(r, view->owner, command->craftSteps, &c.costs, command->enhance, command->craftSet);
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "start craft pieces=" + std::to_string(command->craftSteps.size()) +
                            " chain=" + std::to_string(command->chainEnhance ? 1 : 0) +
                            " accessories=" + std::to_string(equiphelper::game::AccessoryCount(r, equiphelper::game::Manager(r, Kind::Accessory))));
                        PublishCraftOp(c);
                        answered = true;
                    }
                } else {
                    if (command->action == Action::SmeltPiggy) c.piggyParticle = command->particle;
                    c.watchCache.valid = false;   // a run starts; drop the idle cache
                    c.runner.Begin(r, view->owner, command->kind, command->action, command->guids, command->particle);
                    Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "start " + std::to_string(static_cast<int>(command->action)) +
                        " kind=" + std::to_string(static_cast<int>(command->kind)) + " items=" + std::to_string(command->guids.size()));
                    PublishOp(c);
                    answered = true;
                }
            }
        }
        if (input.autoScan && input.now >= c.retryAt && !c.scan.active && !Busy(c)) StartScan(c, r, input.now);
        if (c.scan.active) ScanStep(c, r, input.now);
        if (c.runner.Active()) {
            const auto kind = c.runner.GetKind();
            const auto action = c.runner.GetAction();
            equiphelper::game::Pace pace;
            pace.delay = equiphelper::game::SmeltLike(action) ? c.settings.smeltDelay : c.settings.lockDelay;
            // The piggy smelt sends one item at a time so each cap check sees the prior return.
            pace.batch = action == Action::SmeltPiggy ? 1 : static_cast<std::size_t>(c.settings.smeltBatch);
            pace.timeout = c.settings.replyTimeout;
            c.runner.Tick(r, input.now, pace, [&](native::Runtime& rt, native::Object* object) {
                return AllowedNow(c, rt, kind, action, object);
            });
            PublishOp(c);
            if (!c.runner.Active()) {
                LogFinished(c);
                Owe(c, input.now);
            }
        }
        if (c.craftRunner.Active()) {
            equiphelper::game::CraftPace pace;
            if (c.settings.craftMutePopup) {
                pace.beforeSend = [&] {
                    if (!c.craftMute.Begin(r))
                        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "Cannot hook UIManager.Open");
                };
            }
            pace.order = c.settings.craftOrderTimeout;
            pace.finish = c.settings.craftFinishTimeout;
            pace.delay = c.settings.craftDelay;
            // the Tick may rethrow; catch it locally and log once, so the TakeFinished() wrap-up
            // below still runs on the frame a throw (after Finish) ended the run.
            const int doneBefore = c.craftRunner.Done();
            try { c.craftRunner.Tick(r, input.now, pace); }
            catch (const std::exception& error) {
                if (c.lastError != error.what()) { c.lastError = error.what(); Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, c.lastError); }
            } catch (...) {}
            if (c.settings.craftMutePopup && (c.craftRunner.OrderPending() || c.craftRunner.Done() > doneBefore))
                c.craftMute.Extend();
            if (c.craftRunner.Active()) PublishCraftOp(c);   // progress while the run continues
        }
        // one unconditional settlement for craft, reached whether the run ended normally, by a
        // throw, or via Cancel (TakeFinished() consumes the finished flag so this fires exactly once).
        if (c.craftRunner.TakeFinished()) {
            if (c.craftRunner.Code() != 0) c.craftMute.Clear();
            PublishCraftOp(c);
            LogFinishedCraft(c);
            const bool ok = c.craftRunner.Code() == 0;
            // a real manual craft (made >=1 piece) re-arms auto now, whether or not a chain follows.
            // A manual run that made nothing relies on the chained enhance to re-arm (if it does a step).
            if (!c.autoRun && ok && c.craftRunner.Done() >= 1) { c.overflowAutoFailed = false; ResetOverflowRetry(c); }
            if (ok && c.chainEnhance) {
                // Crafting succeeded: rescan now so the new pieces are seen, then enhance (§4). The
                // flow continues, so overflowFlow stays set for the chained enhance's settlement.
                c.pendingEnhanceAfterScan = true;
                c.chainEnhance = false;
            } else {
                // Craft-only, a failure, or a cancel: no enhance pass; the flow ends here. An auto
                // failure latches until a real manual run.
                // an auto run that placed no order and ended because the queue was busy, the
                // product module was unreachable, or every recipe was locked/unaffordable is a transient
                // skip, not a failure -- do not latch; the next interval retries. An in-battle stop is a
                // skip too, with no Done()==0 condition: any pieces already made are normal completions.
                const auto code = c.craftRunner.Code();
                const bool transientSkip = c.autoRun &&
                    (code == equiphelper::game::kInBattle ||
                     (c.craftRunner.Done() == 0 &&
                      (code == equiphelper::game::kCraftQueueBusy || code == equiphelper::game::kProductUnavailable ||
                       code == equiphelper::game::kCraftAllSkipped)));
                if (c.autoRun) RegisterAutoOutcome(c, input.now, ok, transientSkip, code);
                c.chainEnhance = false;
                c.overflowFlow = false;
            }
            // A cancelled order may still deliver its piece later, so hold the rescan a finish window;
            // a normal finish rescans at once.
            const ULONGLONG oweAt = c.craftRunner.Code() == equiphelper::game::kCancelled
                ? input.now + static_cast<ULONGLONG>(c.settings.craftFinishTimeout * 1000.0)
                : input.now;
            Owe(c, oweAt);
        }
        if (c.upgradeRunner.Active()) {
            equiphelper::game::Pace pace;
            pace.delay = c.settings.upgradeDelay;
            pace.timeout = c.settings.upgradeTimeout;
            c.upgradeRunner.Tick(r, input.now, pace);
            if (c.upgradeRunner.Active()) PublishUpgradeOp(c);   // progress while the run continues
        }
        // one settlement for the enhance run, reached whether it ended normally or via a Picking
        // cancel above (TakeFinished() consumes the finished flag so this fires exactly once).
        if (c.upgradeRunner.TakeFinished()) SettleUpgrade(c, input.now, input.now);
        // A chained enhance (after a craft run) starts once a fresh scan has landed (§4).
        if (c.pendingEnhanceAfterScan && !c.scan.active && !c.rescan && !Busy(c)) {
            c.pendingEnhanceAfterScan = false;
            const auto res = StartChainEnhance(c, r);
            if (res != ChainResult::Started) {
                // Nothing to enhance ends the run (not a failure, so the craft-side success stands); an
                // abandon (account changed, cost asset gone, etc.) is a hard failure. Only an auto run
                // records an outcome here; a manual run does not clear the latch (the craft step already
                // cleared it if it made a piece).
                const bool failed = res == ChainResult::Abandoned;
                if (c.autoRun) RegisterAutoOutcome(c, input.now, !failed, false, failed ? equiphelper::game::kAccountChanged : 0);
                c.overflowFlow = false;
            }
        }
        // evaluate and start a watch-triggered run once its requested scan has landed.
        if (c.pendingWatchEval && !c.scan.active && !c.rescan && !Busy(c))
            EvalWatchAfterScan(c, r, input.now);
        if (input.autoWatch && !Busy(c) && !c.scan.active && !c.pendingEnhanceAfterScan && !c.pendingWatchEval) {
            c.overflowNextCheck = input.now + static_cast<ULONGLONG>(c.settings.overflowCheckInterval * 1000.0);   // advance only when the watch runs
            RunOverflowWatch(c, r, input.now);
        }
        c.lastError.clear();
        return Ok();
    } catch (const std::exception& error) {
        // Before the world is ready these classes are missing; retry quietly and log a new reason once.
        try {
            if (c.scan.active) { c.scan = {}; Publish(c, true); }
            c.retryAt = Backoff(c, input.now);
            if (c.lastError != error.what()) {
                c.lastError = error.what();
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, c.lastError);
            }
            // The runner ends itself once a step keeps failing past the reply timeout, or at once when a
            // request cannot be sent; a run whose end is not shown yet is published, logged and rescanned.
            const auto shown = c.op.load();
            if (c.upgradeRunner.TakeFinished()) {
                // the enhance Tick threw after ending the run: settle it once, keeping the backoff
                // retryAt set above (Owe reuses it). This also clears the auto / craft-flow flags. A
                // fresh Runtime is built here (the one in the try scope is gone); the no-reply probe it
                // may do is each-reading guarded, so an unreadable world simply logs all-zero probes.
                native::Runtime r(*api, &c.cache);
                SettleUpgrade(c, input.now, c.retryAt);
            } else if (c.upgradeRunner.Active() || (shown && shown->active && shown->action == Action::Upgrade)) {
                PublishUpgradeOp(c);
            } else if (c.runner.Active() || (shown && shown->active)) {
                PublishOp(c);
                if (!c.runner.Active()) { LogFinished(c); c.rescan = true; Publish(c); }
            } else if (!answered && input.command && input.command->type == Command::Run) {
                PublishRefusal(c, *input.command, equiphelper::game::kUnavailable);
            }
        } catch (...) {}
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    }
}

void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (auto settings = c.pendingSettings.exchange(nullptr)) {
            if (c.settings.craftMutePopup && !settings->craftMutePopup && !c.craftMute.Disable())
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "Cannot release UIManager.Open hook; muting disabled until teardown");
            c.settings = *settings;
            c.watchCache = {};   // a settings change invalidates the cached no-work reading
            if (!c.config.Queue(Json(c.settings))) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "settings could not be queued");
        }
        const auto now = GetTickCount64();
        if (now < c.heldUntil) return;
        auto command = c.command.exchange(nullptr);
        const auto seen = c.seenAt.load();
        // The window stamps seenAt on the Render thread, possibly just after `now` was read.
        const bool visible = seen != 0 && (now <= seen || now - seen < 1500);
        const auto view = c.view.load();
        const bool autoScan = !c.scan.active && now >= c.retryAt &&
            (c.rescan || (visible && (!view || !view->ready || Empty(*view))));
        // The background overflow guard is due on its own interval; it runs even while the window is
        // closed (it never reads the window). It is only scheduled here, gated inside Tick.
        const bool autoWatch = c.settings.overflowWatch && !Busy(c) && !c.scan.active &&
            !c.pendingEnhanceAfterScan && !c.pendingWatchEval && now >= c.overflowNextCheck;
        // overflowNextCheck is advanced inside Tick only when RunOverflowWatch actually runs, so a
        // frame that never enters the runtime, or one throttled/busy inside Tick, does not swallow an
        // interval.
        // A chained enhance or a pending watch eval owed after a craft must keep ticking even with the
        // window closed and idle.
        if (!command && !autoScan && !autoWatch && !c.pendingEnhanceAfterScan && !c.pendingWatchEval && !c.scan.active && !Busy(c) && !c.craftMute.Active()) return;
        if (!command && !c.scan.active && now < c.nextTick) return;
        c.nextTick = now + 150;
        TickInput input{&c, std::move(command), autoScan, autoWatch, now};
        static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &input));
        if (!input.entered && input.command) {
            // The runtime was not entered this frame: a refused run says so, a stop or refresh waits
            // for the next frame unless the window has sent a newer command meanwhile.
            if (input.command->type == Command::Run) {
                // A run already in progress keeps its progress on screen.
                if (!Busy(c)) PublishRefusal(c, *input.command, equiphelper::game::kUnavailable);
            } else {
                std::shared_ptr<const Command> empty;
                c.command.compare_exchange_strong(empty, input.command);
                c.heldUntil = now + 150;
            }
        }
    } catch (...) {}
}

// ---------------------------------------------------------------- Render domain

std::string Count(std::size_t value) { return std::to_string(value); }
std::string ParticleName(const sdk::Localizer& text, int id);   // defined with the enhance panels

std::string RarityName(const sdk::Localizer& text, Kind kind, int rarity) {
    if (kind == Kind::Soul) {
        switch (rarity) {
        case 2: return "R";
        case 3: return "SR";
        case 4: return "SSR";
        default: return "#" + std::to_string(rarity);
        }
    }
    switch (rarity) {
    case 0: return text.Text("rarity.0", "White");
    case 1: return text.Text("rarity.1", "Green");
    case 2: return text.Text("rarity.2", "Blue");
    case 3: return text.Text("rarity.3", "Purple");
    case 4: return text.Text("rarity.4", "Gold");
    default: return "#" + std::to_string(rarity);
    }
}
std::string SlotName(const sdk::Localizer& text, int slot) {
    switch (slot) {
    case 1: return text.Text("slot.1", "Weapon");
    case 2: return text.Text("slot.2", "Top");
    case 3: return text.Text("slot.3", "Bottom");
    case 4: return text.Text("slot.4", "Headwear");
    case 5: return text.Text("slot.5", "Bracelet");
    default: return "#" + std::to_string(slot);
    }
}
std::string QualityName(const sdk::Localizer& text, int quality) {
    switch (quality) {
    case 1: return text.Text("quality.1", "Normal");
    case 2: return text.Text("quality.2", "Uncommon");
    case 3: return text.Text("quality.3", "Rare");
    case 4: return text.Text("quality.4", "Epic");
    case 5: return text.Text("quality.5", "Legend");
    default: return "#" + std::to_string(quality);
    }
}
std::string BlockName(const sdk::Localizer& text, Kind kind, Block block) {
    switch (block) {
    case Block::Unknown: return text.Text("state.unknown", "Unknown item");
    case Block::Equipped: return text.Text("state.equipped", "Equipped");
    case Block::Locked: return text.Text("state.locked", "Locked");
    case Block::KeepRule: return text.Text("state.keep", "Kept by lock rule");
    case Block::Enhanced: return text.Text("state.enhanced", "Enhanced");
    case Block::Starred: return text.Text("state.starred", "Starred");
    case Block::Gold: return kind == Kind::Accessory ? text.Text("state.gold", "Gold") : "SSR";
    case Block::Legend: return text.Text("state.legend", "Legend quality");
    case Block::NoReward: return text.Text("state.no-reward", "Cannot be decomposed");
    default: return kind == Kind::Accessory ? text.Text("state.smelt", "Will smelt") : text.Text("state.decompose", "Will decompose");
    }
}

// A filter: a button that unfolds a paged list of switches with select-all and clear.
void DrawSection(Context& c, const CabbirdUiServiceV1* ui, const std::string& id, const std::string& title,
                 const std::vector<int>& values, const std::vector<std::string>& labels, std::vector<int>& chosen) {
    const bool open = c.openSection == id;
    const std::string head = title + (chosen.empty() ? "" : " (" + Count(chosen.size()) + ")") +
        (open ? "  [-]" : "  [+]") + "###sec-" + id;
    if (ui->button(ui->user, StringView(head), 0, 0)) c.openSection = open ? std::string{} : id;
    if (!open) return;
    constexpr int kPage = 8;
    if (ui->button(ui->user, StringView(c.text.Text("filter.all", "Select all") + "###all-" + id), 0, 0)) chosen = values;
    ui->same_line(ui->user, 0, 8 * c.layout.scale);
    if (ui->button(ui->user, StringView(c.text.Text("filter.none", "Clear") + "###none-" + id), 0, 0)) chosen.clear();
    const int pages = std::max(1, static_cast<int>((values.size() + kPage - 1) / kPage));
    int& page = c.sectionPage[id];
    page = std::clamp(page, 0, pages - 1);
    for (int index = page * kPage; index < (page + 1) * kPage && index < static_cast<int>(values.size()); ++index) {
        const auto value = values[static_cast<std::size_t>(index)];
        int checked = std::find(chosen.begin(), chosen.end(), value) != chosen.end() ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(labels[static_cast<std::size_t>(index)] + "###" + id + "-" + std::to_string(value)), &checked)) {
            if (checked) chosen.push_back(value);
            else chosen.erase(std::remove(chosen.begin(), chosen.end(), value), chosen.end());
        }
    }
    if (pages > 1) {
        if (ui->button(ui->user, StringView("<##-" + id), 0, 0) && page > 0) --page;
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        if (ui->button(ui->user, StringView(">##+" + id), 0, 0) && page < pages - 1) ++page;
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        ui->text(ui->user, StringView(std::to_string(page + 1) + "/" + std::to_string(pages)));
    }
}

std::vector<int>& RuleList(Rule& rule, char list) {
    switch (list) {
    case 'r': return rule.rarities;
    case 'p': return rule.slots;
    case 't': return rule.sets;
    case 'q': return rule.qualities;
    default: return rule.configs;
    }
}
// True when the rule has no condition, so it matches every known item.
bool MatchesAll(const Rule& rule, Kind kind) {
    if (!rule.rarities.empty() || !rule.configs.empty()) return false;
    return kind == Kind::Soul || (rule.slots.empty() && rule.sets.empty() && rule.qualities.empty() &&
        rule.scoreMin <= 0 && rule.scoreMax >= 999);
}

void Derive(Context& c, const Rows& rows, std::uint64_t generation, const std::string& locale, Kind kind, Derived& d) {
    d = {};
    d.generation = generation;
    d.locale = locale;
    const auto& list = rows[static_cast<std::size_t>(kind)];
    const auto noSet = c.text.Text("set.none", "No set");
    std::map<int, int> rarities, slots, sets, qualities, configs;
    std::map<int, std::string> setNames, configNames;
    for (const auto& row : list) {
        if (!row.item.known) continue;
        ++rarities[row.item.rarity];
        if (++configs[row.item.config] == 1) configNames[row.item.config] = row.name;
        if (kind == Kind::Accessory) {
            ++slots[row.item.slot]; ++qualities[row.item.quality];
            if (++sets[row.item.set] == 1) setNames[row.item.set] = row.item.set > 0 ? row.setName : noSet;
        }
    }
    const auto add = [&](char rule, std::string title, const std::map<int, int>& counts, auto&& label) {
        Section section{rule, std::move(title)};
        for (const auto& [value, count] : counts) {
            section.values.push_back(value);
            section.labels.push_back(label(value) + " (" + std::to_string(count) + ")");
        }
        d.sections.push_back(std::move(section));
    };
    add('r', c.text.Text("filter.rarity", "Rarity"), rarities, [&](int v) { return RarityName(c.text, kind, v); });
    if (kind == Kind::Accessory) {
        add('p', c.text.Text("filter.slot", "Slot"), slots, [&](int v) { return SlotName(c.text, v); });
        add('t', c.text.Text("filter.set", "Set"), sets, [&](int v) { return setNames[v]; });
        add('q', c.text.Text("filter.quality", "Quality"), qualities, [&](int v) { return QualityName(c.text, v); });
    }
    add('i', c.text.Text("filter.item", "Item"), configs, [&](int v) { return configNames[v]; });

    std::map<int, std::string> slotText, rarityText, qualityText;
    const auto once = [](std::map<int, std::string>& seen, int value, auto&& make) -> const std::string& {
        auto found = seen.find(value);
        if (found == seen.end()) found = seen.emplace(value, make(value)).first;
        return found->second;
    };
    d.cells.reserve(list.size());
    for (const auto& row : list) {
        if (kind == Kind::Accessory) {
            d.cells.push_back({once(slotText, row.item.slot, [&](int v) { return SlotName(c.text, v); }),
                once(rarityText, row.item.rarity, [&](int v) { return RarityName(c.text, kind, v); }),
                once(qualityText, row.item.quality, [&](int v) { return QualityName(c.text, v); })});
        } else {
            d.cells.push_back({std::string{}, once(rarityText, row.item.rarity, [&](int v) { return RarityName(c.text, kind, v); }), std::string{}});
        }
    }
    for (std::size_t block{}; block < d.blocks.size(); ++block) d.blocks[block] = BlockName(c.text, kind, static_cast<Block>(block));
    d.equipped = c.text.Text("state.equipped", "Equipped");
    d.locked = c.text.Text("state.locked", "Locked");
    d.equippedLocked = d.equipped + " / " + d.locked;
}

void Select(Context& c, const Rows& rows, std::uint64_t generation, Kind kind, int mode, const Rule& rule, Selection& s) {
    const auto k = static_cast<std::size_t>(kind);
    const auto slot = k * 2 + static_cast<std::size_t>(mode);
    const auto& keep = LockRule(c.draft, kind);
    const int category = kind == Kind::Accessory ? c.listCategory : 0;
    const std::uint64_t particleMask = kind == Kind::Accessory ? c.listParticleMask : 0;
    if (s.generation == generation && s.mode == mode && s.rule == rule && s.keep == keep && s.guards == c.draft.guards &&
        s.ticks == c.excludedVersion[slot] && s.category == category && s.particleMask == particleMask) return;
    s = {};
    s.generation = generation; s.mode = mode; s.rule = rule; s.keep = keep; s.guards = c.draft.guards;
    s.ticks = c.excludedVersion[slot]; s.category = category; s.particleMask = particleMask;
    const bool smeltMode = mode == 1;
    const auto& list = rows[k];
    const auto& excluded = c.excluded[slot];
    for (std::size_t index{}; index < list.size(); ++index) {
        const auto& item = list[index].item;
        if (!equiphelper::Matches(item, rule, kind)) continue;
        if (kind == Kind::Accessory && (category != 0 || particleMask != 0)) {
            // Category 1: blank white/green (rarity<=1, not enhanced). Category 2: piggy (enhanced).
            if (category == 1 && !(item.rarity <= 1 && item.level == 0)) continue;
            if (category == 2 && !(item.rarity <= 1 && item.level > 0)) continue;
            if (particleMask != 0) {
                const auto* cost = c.costs.Find(item.config);
                if (!cost || cost->particle < equiphelper::kParticleFirst || cost->particle > equiphelper::kParticleLast) continue;
                if (!(particleMask & (1ull << (cost->particle - equiphelper::kParticleFirst)))) continue;
            }
        }
        Candidate candidate{index, Block::None, !excluded.contains(item.guid)};
        if (smeltMode) candidate.block = equiphelper::SmeltBlock(item, kind, keep, c.draft.guards);
        s.list.push_back(candidate);
    }
    std::stable_sort(s.list.begin(), s.list.end(), [&](const Candidate& l, const Candidate& r) {
        const auto& a = list[l.index].item;
        const auto& b = list[r.index].item;
        if (smeltMode) {
            if ((l.block == Block::None) != (r.block == Block::None)) return l.block == Block::None;
            return std::tie(a.rarity, a.quality, a.score) < std::tie(b.rarity, b.quality, b.score);
        }
        return std::tie(a.rarity, a.quality, a.score) > std::tie(b.rarity, b.quality, b.score);
    });
    for (std::size_t n{}; n < s.list.size(); ++n) {
        const auto& candidate = s.list[n];
        if (!candidate.ticked) continue;
        const auto& item = list[candidate.index].item;
        // A smelt sends only rows the player can see and untick.
        if (smeltMode) { if (candidate.block == Block::None && n < kShownRows) s.smeltIds.push_back(item.guid); }
        else if (item.locked) s.unlockIds.push_back(item.guid);
        else s.lockIds.push_back(item.guid);
    }
}

void DrawFilters(Context& c, const CabbirdUiServiceV1* ui, const Derived& derived, Kind kind, Rule& rule) {
    const std::string prefix = (kind == Kind::Accessory ? "a" : "s") + std::to_string(c.mode[static_cast<std::size_t>(kind)]);
    for (const auto& section : derived.sections) {
        DrawSection(c, ui, prefix + section.rule, section.title, section.values, section.labels, RuleList(rule, section.rule));
        // An unfolded section ends with its own rows; the next button starts a new line below them.
        if (c.openSection != prefix + section.rule) ui->same_line(ui->user, 0, 8 * c.layout.scale);
    }
    ui->text(ui->user, StringView(""));
    if (kind == Kind::Accessory) {
        const auto minLabel = c.text.Text("filter.score-min", "Min score") + "###smin-" + prefix;
        const auto maxLabel = c.text.Text("filter.score-max", "Max score") + "###smax-" + prefix;
        const float width = c.layout.Input(120, 3);
        ui->set_next_item_width(ui->user, width);
        auto low = static_cast<std::uint32_t>(rule.scoreMin);
        if (ui->input_uint32(ui->user, StringView(minLabel), &low, 1, 10))
            rule.scoreMin = static_cast<int>(std::min<std::uint32_t>(low, static_cast<std::uint32_t>(rule.scoreMax)));
        if (2 * width + c.layout.TextWidth(ui, minLabel) + c.layout.TextWidth(ui, maxLabel) +
            32 * c.layout.scale <= c.layout.available) ui->same_line(ui->user, 0, 16 * c.layout.scale);
        ui->set_next_item_width(ui->user, width);
        auto high = static_cast<std::uint32_t>(rule.scoreMax);
        if (ui->input_uint32(ui->user, StringView(maxLabel), &high, 1, 10))
            rule.scoreMax = static_cast<int>(std::clamp<std::uint32_t>(high, static_cast<std::uint32_t>(rule.scoreMin), 999));
        // Category (all / blank white-green / piggy) and particle-type filters restrict the list.
        const auto cat = [&](const char* key, const char* fallback, int value) {
            if (ui->button_selected(ui->user, StringView(c.text.Text(key, fallback) + "###cat-" + std::to_string(value)), 0, 0, c.listCategory == value, 1)) {
                if (c.listCategory != value) { c.listCategory = value; c.armed = false; }
            }
        };
        ui->text(ui->user, StringView(c.text.Text("filter.category", "Category")));
        ui->same_line(ui->user, 0, 10 * c.layout.scale);
        cat("filter.cat-all", "All", 0); ui->same_line(ui->user, 0, 6 * c.layout.scale);
        cat("filter.cat-blank", "Blank white/green", 1); ui->same_line(ui->user, 0, 6 * c.layout.scale);
        cat("filter.cat-piggy", "Piggy (enhanced white/green)", 2);
        ui->text(ui->user, StringView(c.text.Text("filter.particle-type", "Particle type (none = all)")));
        for (int i = 0; i < equiphelper::kParticleCount; ++i) {
            int checked = (c.listParticleMask & (1ull << i)) ? 1 : 0;
            if (ui->checkbox(ui->user, StringView(ParticleName(c.text, 700 + i) + "###lpm-" + std::to_string(i)), &checked)) {
                if (checked) c.listParticleMask |= (1ull << i); else c.listParticleMask &= ~(1ull << i);
                c.armed = false;
            }
            if (i % 3 != 2 && i != equiphelper::kParticleCount - 1) ui->same_line(ui->user, 0, 12 * c.layout.scale);
        }
    }
}

void DrawSettings(Context& c, const CabbirdUiServiceV1* ui, Kind kind) {
    auto& s = c.draft;
    if (kind == Kind::Accessory) {
        const auto toggle = [&](const char* key, const char* fallback, int& value) {
            int checked = value;
            if (ui->checkbox(ui->user, StringView(c.text.Text(key, fallback)), &checked)) { value = checked ? 1 : 0; c.armed = false; }
        };
        toggle("guard.enhanced", "Protect enhanced", s.guards.enhanced);
        toggle("guard.starred", "Protect starred", s.guards.starred);
        toggle("guard.gold", "Protect gold rarity", s.guards.gold);
        toggle("guard.legend", "Protect legend quality", s.guards.legend);
    }
    const auto slider = [&](const char* key, const char* fallback, double& value, float low, float high) {
        auto current = static_cast<float>(value);
        if (ui->slider_float(ui->user, StringView(c.layout.Field(ui, c.text.Text(key, fallback), 180 * c.layout.scale)), &current, low, high))
            value = std::clamp(static_cast<double>(current), static_cast<double>(low), static_cast<double>(high));
    };
    slider("cfg.lock-delay", "Lock interval (s)", s.lockDelay, 0.2f, 10.f);
    slider("cfg.smelt-delay", "Smelt/decompose interval (s)", s.smeltDelay, 0.5f, 30.f);
    slider("cfg.timeout", "Reply timeout (s)", s.replyTimeout, 3.f, 60.f);
    auto batch = static_cast<std::uint32_t>(s.smeltBatch);
    if (ui->input_uint32(ui->user, StringView(c.layout.Field(ui, c.text.Text("cfg.batch", "Items per smelt/decompose request"), c.layout.Input())), &batch, 1, 10))
        s.smeltBatch = static_cast<int>(std::clamp<std::uint32_t>(batch, 1, 500));
}

// The run's progress shows on every tab, so a busy tab says why and can stop it; a finished or
// refused run shows on the tab that started it.
void DrawOp(Context& c, const CabbirdUiServiceV1* ui, const OpView* op, Kind kind) {
    if (!op) return;
    const bool here = op->kind == kind;
    if (!op->active && !(here && (op->total > 0 || op->changed))) return;
    auto name = ActionName(c.text, op->kind, op->action);
    if (!here) name = (op->kind == Kind::Accessory ? c.text.Text("tab.accessory", "Accessories") : c.text.Text("tab.soul", "Soul essences")) + " / " + name;
    const auto done = std::to_string(op->done), total = std::to_string(op->total), skipped = std::to_string(op->skipped);
    if (op->changed) {
        ui->text(ui->user, StringView(c.text.Text("error.changed", "The list changed; check it and try again")));
    } else if (op->active) {
        const std::string_view args[]{name, done, total, skipped};
        ui->text(ui->user, StringView(c.text.Format("op.progress", "{0}: {1}/{2} done, {3} skipped", args)));
        ui->same_line(ui->user, 0, 12 * c.layout.scale);
        if (ui->button(ui->user, StringView(c.text.Text("action.stop", "Stop") + "###stop"), 0, 0)) {
            auto command = std::make_shared<Command>();
            command->type = Command::Cancel;
            c.command.store(std::move(command));
        }
    } else if (op->code == 0) {
        const std::string_view args[]{name, done, skipped};
        ui->text(ui->user, StringView(c.text.Format("op.done", "{0} finished: {1} done, {2} skipped", args)));
    } else {
        const auto reason = CodeText(c.text, op->code);
        const std::string_view args[]{name, done, reason};
        ui->text(ui->user, StringView(c.text.Format("op.failed", "{0} stopped after {1} items: {2}", args)));
    }
}

void DrawKind(Context& c, const CabbirdUiServiceV1* ui, const View* view, const OpView* op, Kind kind, const std::string& locale) {
    const auto k = static_cast<std::size_t>(kind);
    // Refresh stays available while the list is only marked out of date; actions wait for the new list.
    const bool reading = (op && op->active) || (view && view->scanning);
    const bool busy = reading || (view && view->stale);
    int& mode = c.mode[k];
    if (ui->button_selected(ui->user, StringView(c.text.Text("mode.lock", "Lock rule") + "###mode-lock-" + std::to_string(k)), 0, 0, mode == 0, 1)) { mode = 0; c.armed = false; }
    ui->same_line(ui->user, 0, 8 * c.layout.scale);
    const auto smeltLabel = kind == Kind::Accessory ? c.text.Text("mode.smelt", "Smelt rule") : c.text.Text("mode.decompose", "Decompose rule");
    if (ui->button_selected(ui->user, StringView(smeltLabel + "###mode-smelt-" + std::to_string(k)), 0, 0, mode == 1, 1)) { mode = 1; c.armed = false; }
    ui->same_line(ui->user, 0, 16 * c.layout.scale);
    if (ui->button_enabled(ui->user, StringView(c.text.Text("action.refresh", "Refresh") + "###refresh-" + std::to_string(k)), 0, 0, !reading)) {
        auto command = std::make_shared<Command>();
        command->type = Command::Scan;
        c.command.store(std::move(command));
        c.armed = false;
    }
    ui->same_line(ui->user, 0, 8 * c.layout.scale);
    if (ui->button_selected(ui->user, StringView(c.text.Text("action.settings", "Settings") + "###settings-" + std::to_string(k)), 0, 0, c.showSettings, 1))
        c.showSettings = !c.showSettings;
    if (c.showSettings) { DrawSettings(c, ui, kind); ui->separator(ui->user); }

    DrawOp(c, ui, op, kind);
    if (!view || !view->ready || !view->rows) {
        ui->text(ui->user, StringView(view && view->unavailable
            ? c.text.Text("status.not-ready", "Item data is not available yet")
            : c.text.Text("status.scanning", "Reading the bag")));
        return;
    }
    if (view->scanning || view->stale) ui->text(ui->user, StringView(c.text.Text("status.scanning", "Reading the bag")));

    const auto& rows = *view->rows;
    auto& derived = c.derived[k];
    if (derived.generation != view->generation || derived.locale != locale) Derive(c, rows, view->generation, locale, kind, derived);
    const bool smeltMode = mode == 1;
    Rule& rule = smeltMode ? SmeltRule(c.draft, kind) : LockRule(c.draft, kind);
    const auto ruleBefore = rule;
    DrawFilters(c, ui, derived, kind, rule);
    if (!(rule == ruleBefore)) c.armed = false;
    auto& selection = c.selections[k];
    Select(c, rows, view->generation, kind, mode, rule, selection);
    const auto& list = selection.list;
    const auto slot = k * 2 + static_cast<std::size_t>(mode);
    auto& excluded = c.excluded[slot];
    const auto untick = [&](std::int32_t guid, bool ticked) {
        if (ticked) excluded.erase(guid); else excluded.insert(guid);
        ++c.excludedVersion[slot];
        c.armed = false;
    };

    {
        const auto matched = Count(list.size());
        const auto ticked = Count(smeltMode ? selection.smeltIds.size() : selection.lockIds.size() + selection.unlockIds.size());
        const std::string_view args[]{matched, ticked};
        ui->text(ui->user, StringView(c.text.Format("status.matched", "{0} matched, {1} ticked for this action", args)));
    }
    if (ui->button(ui->user, StringView(c.text.Text("list.tick-all", "Tick all") + "###tick-all-" + std::to_string(k)), 0, 0))
        for (const auto& candidate : list) untick(rows[k][candidate.index].item.guid, true);
    ui->same_line(ui->user, 0, 8 * c.layout.scale);
    if (ui->button(ui->user, StringView(c.text.Text("list.untick-all", "Untick all") + "###untick-all-" + std::to_string(k)), 0, 0))
        for (const auto& candidate : list) untick(rows[k][candidate.index].item.guid, false);
    ui->same_line(ui->user, 0, 16 * c.layout.scale);

    const auto run = [&](Action action, const std::vector<std::int32_t>& guids) {
        auto command = std::make_shared<Command>();
        command->type = Command::Run;
        command->kind = kind;
        command->action = action;
        command->guids = guids;
        command->generation = view->generation;
        c.command.store(std::move(command));
        c.armed = false;
    };
    // Unlock and smelt take two clicks: the first arms with the exact count, the second sends.
    // Any change of the list, the rules, the guards or the ticks disarms.
    if (c.armed) {
        const auto& ids = c.armedAction == Action::Unlock ? selection.unlockIds : selection.smeltIds;
        if (busy || c.armedGeneration != view->generation || c.armedIds != ids || ids.empty() ||
            (c.armedAction == Action::Smelt) != smeltMode) c.armed = false;
    }
    const auto twoClicks = [&](Action action, const std::vector<std::int32_t>& ids, const std::string& arm, const std::string& confirm) {
        if (c.armed && c.armedAction == action) {
            if (ui->button_enabled(ui->user, StringView(confirm + "###fire-" + std::to_string(k)), 0, 0, !busy)) run(action, ids);
            ui->same_line(ui->user, 0, 8 * c.layout.scale);
            if (ui->button(ui->user, StringView(c.text.Text("action.cancel", "Cancel") + "###cancel-" + std::to_string(k)), 0, 0)) c.armed = false;
            return true;
        }
        if (ui->button_enabled(ui->user, StringView(arm + "###arm-" + std::to_string(k)), 0, 0, !busy && !ids.empty())) {
            c.armed = true; c.armedAction = action; c.armedGeneration = view->generation; c.armedIds = ids;
        }
        return false;
    };
    if (!smeltMode) {
        const auto lockCount = Count(selection.lockIds.size()), unlockCount = Count(selection.unlockIds.size());
        const std::string_view lockArgs[]{lockCount};
        const std::string_view unlockArgs[]{unlockCount};
        if (ui->button_enabled(ui->user, StringView(c.text.Format("action.lock", "Lock {0}", lockArgs) + "###lock-" + std::to_string(k)), 0, 0, !busy && !selection.lockIds.empty()))
            run(Action::Lock, selection.lockIds);
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        twoClicks(Action::Unlock, selection.unlockIds, c.text.Format("action.unlock", "Unlock {0}", unlockArgs),
            c.text.Format("action.confirm-unlock", "Confirm: unlock {0} items", unlockArgs));
    } else {
        const auto count = Count(selection.smeltIds.size());
        const std::string_view args[]{count};
        const bool armed = kind == Kind::Accessory
            ? twoClicks(Action::Smelt, selection.smeltIds, c.text.Format("action.smelt", "Smelt {0}", args),
                c.text.Format("action.confirm-smelt", "Confirm: smelt {0} items", args))
            : twoClicks(Action::Smelt, selection.smeltIds, c.text.Format("action.decompose", "Decompose {0}", args),
                c.text.Format("action.confirm-decompose", "Confirm: decompose {0} items", args));
        if (armed && kind == Kind::Accessory) {
            std::string off;
            const auto add = [&](int guard, Block block) { if (!guard) off += (off.empty() ? "" : ", ") + derived.blocks[static_cast<std::size_t>(block)]; };
            add(c.draft.guards.enhanced, Block::Enhanced);
            add(c.draft.guards.starred, Block::Starred);
            add(c.draft.guards.gold, Block::Gold);
            add(c.draft.guards.legend, Block::Legend);
            if (!off.empty()) {
                const std::string_view offArgs[]{off};
                ui->text(ui->user, StringView(c.text.Format("status.guards-off", "Protection off: {0}", offArgs)));
            }
        }
        if (MatchesAll(LockRule(c.draft, kind), kind))
            ui->text(ui->user, StringView(c.text.Text("status.keep-all", "The lock rule has no condition and keeps every item; narrow it first")));
    }

    if (list.size() > kShownRows) {
        const auto shown = Count(kShownRows), total = Count(list.size());
        const std::string_view args[]{shown, total};
        ui->text(ui->user, StringView(smeltMode
            ? c.text.Format("status.shown-smelt", "Showing the first {0} of {1}; only the rows shown are sent", args)
            : c.text.Format("status.shown-lock", "Showing the first {0} of {1}; lock and unlock still cover every match", args)));
    }
    static_cast<void>(ui->begin_child(ui->user, StringView("equip-list-" + std::to_string(k)), 0, 0, 0));
    struct EndChild final { const CabbirdUiServiceV1* ui; ~EndChild() { ui->end_child(ui->user); } } endChild{ui};
    const int columns = kind == Kind::Accessory ? 11 : 6;
    if (!ui->begin_table(ui->user, StringView("equip-table-" + std::to_string(k)), columns, CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0, 0)) return;
    struct EndTable final { const CabbirdUiServiceV1* ui; ~EndTable() { ui->end_table(ui->user); } } endTable{ui};
    const auto cell = [&](const std::string& value) { ui->table_next_column(ui->user); ui->text(ui->user, StringView(value)); };
    ui->table_next_row(ui->user);
    cell({});
    cell(c.text.Text("col.name", "Name"));
    if (kind == Kind::Accessory) { cell(c.text.Text("col.slot", "Slot")); cell(c.text.Text("col.set", "Set")); }
    cell(c.text.Text("col.rarity", "Rarity"));
    if (kind == Kind::Accessory) { cell(c.text.Text("col.quality", "Quality")); cell(c.text.Text("col.score", "Score")); }
    cell(c.text.Text("col.star", "Star"));
    cell(c.text.Text("col.level", "Lv"));
    if (kind == Kind::Accessory) cell(c.text.Text("col.particle", "Particle"));
    cell(c.text.Text("col.state", "State"));
    const std::string none = "-";
    for (std::size_t n{}; n < list.size() && n < kShownRows; ++n) {
        const auto& candidate = list[n];
        const auto& row = rows[k][candidate.index];
        const auto& item = row.item;
        const auto& text = derived.cells[candidate.index];
        ui->table_next_row(ui->user);
        ui->table_next_column(ui->user);
        int checked = candidate.ticked ? 1 : 0;
        if (ui->checkbox_square(ui->user, StringView("##tick-" + std::to_string(item.guid)), &checked)) untick(item.guid, checked != 0);
        cell(row.name);
        if (kind == Kind::Accessory) {
            cell(text[0]);
            cell(item.set > 0 ? row.setName : none);
        }
        cell(text[1]);
        if (kind == Kind::Accessory) { cell(text[2]); cell(std::to_string(item.score)); }
        cell(std::to_string(item.star));
        cell(std::to_string(item.level));
        if (kind == Kind::Accessory) {
            const auto* cost = c.costs.Find(item.config);
            cell(cost && cost->particle >= equiphelper::kParticleFirst && cost->particle <= equiphelper::kParticleLast
                ? ParticleName(c.text, cost->particle) : none);
        }
        if (smeltMode) cell(derived.blocks[static_cast<std::size_t>(candidate.block)]);
        else if (item.equipped) cell(item.locked ? derived.equippedLocked : derived.equipped);
        else cell(item.locked ? derived.locked : none);
    }
}

// ---------------------------------------------------------------- Enhance / piggy panels (M1/M2/M4)

std::string ParticleName(const sdk::Localizer& text, int id) {
    return text.Text("particle." + std::to_string(id), "Particle " + std::to_string(id));
}
std::string MaterialName(const sdk::Localizer& text, int id) {
    switch (id) {
    case 1600031: return text.Text("item.1600031", "White essence");
    case 1600032: return text.Text("item.1600032", "Green essence");
    case 313001: return text.Text("item.313001", "Rough leather");
    case 353000: return text.Text("item.353000", "Wind copper ingot");
    case 313013: return text.Text("item.313013", "Moon linen");
    case 302011: return text.Text("item.302011", "Star essence solution");
    case 302012: return text.Text("item.302012", "Fine down");
    case 302013: return text.Text("item.302013", "Colorful feather");
    case 302014: return text.Text("item.302014", "Glowing scale");
    case 302015: return text.Text("item.302015", "Shifting shell");
    case 302025: return text.Text("item.302025", "Cipher wheel");
    case 302026: return text.Text("item.302026", "Elemental condensate");
    default: return std::to_string(id);
    }
}

struct CostLine {
    Context& c;
    const CabbirdUiServiceV1* ui;
    std::string line;
    bool hasEntry{};

    void Add(const std::string& name, long long count) {
        const auto amount = std::to_string(count);
        const std::string_view args[]{name, amount};
        const auto entry = c.text.Format("cost.amount", "{0} x{1}", args);
        if (hasEntry && c.layout.TextWidth(ui, line + " " + entry) > c.layout.available) {
            Show();
            line = entry;
        } else line += " " + entry;
        hasEntry = true;
    }
    void Show() const { ui->text(ui->user, StringView(line)); }
};

void DrawMaterials(Context& c, const CabbirdUiServiceV1* ui, const std::map<int, long long>& materials) {
    if (materials.empty()) return;
    CostLine line{c, ui, c.text.Text("m2.cost-material", "Material") + ":"};
    for (const auto& [id, count] : materials) line.Add(MaterialName(c.text, id), count);
    line.Show();
}

std::string EnhanceBlockName(const sdk::Localizer& text, equiphelper::EnhanceBlock block) {
    using B = equiphelper::EnhanceBlock;
    switch (block) {
    case B::EssenceForbidden: return text.Text("m2.block.forbidden", "would spend a protected essence");
    case B::EssenceReserve: return text.Text("m2.block.essence", "essence reserve reached");
    case B::ParticleFloor: return text.Text("m2.block.particle", "particle floor reached");
    case B::Material: return text.Text("m2.block.material", "not enough material");
    case B::UniReserve: return text.Text("m2.block.uni", "uni reserve reached");
    case B::MaxLevel: return text.Text("m2.block.max", "no cost row");
    default: return text.Text("m2.block.none", "ok");
    }
}
// M1: the nine particle currencies as current / cap, with a marker at >= 90% of the cap.
void DrawParticleBar(Context& c, const CabbirdUiServiceV1* ui, const View* view) {
    ui->text(ui->user, StringView(c.text.Text("m1.particles", "Element particles (current / cap)")));
    if (!view || !view->balancesRead) {
        ui->text(ui->user, StringView(c.text.Text("m1.no-balance", "balances not read yet; scan the bag")));
        ui->separator(ui->user);
        return;
    }
    const auto& b = view->balances;
    std::array<std::string, equiphelper::kParticleCount> entries;
    float widest{};
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        const long long cur = b.particle[static_cast<std::size_t>(i)], cap = b.particleCap[static_cast<std::size_t>(i)];
        const std::string capText = cap > 0 ? std::to_string(cap) : "?";
        std::string warn;
        if (cap > 0 && cur * 10 >= cap * 9) warn = "  " + c.text.Text("m1.near-cap", "[near cap]");
        auto& entry = entries[static_cast<std::size_t>(i)];
        entry = ParticleName(c.text, equiphelper::kParticleFirst + i) + ": " + std::to_string(cur) + " / " + capText + warn;
        widest = std::max(widest, c.layout.TextWidth(ui, entry));
    }
    const int columns = c.layout.Columns(widest, 18);
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        ui->text(ui->user, StringView(entries[static_cast<std::size_t>(i)]));
        if ((i + 1) % columns != 0 && i != equiphelper::kParticleCount - 1) ui->same_line(ui->user, 0, 18 * c.layout.scale);
    }
    ui->separator(ui->user);
}

// Clamped unsigned input helper shared by the enhance settings.
void IntField(Context& c, const CabbirdUiServiceV1* ui, const std::string& label, int& value, int hi) {
    auto v = static_cast<std::uint32_t>(value);
    if (ui->input_uint32(ui->user, StringView(c.layout.Field(ui, label, c.layout.Input())), &v, 1, 100)) {
        value = static_cast<int>(std::min<std::uint32_t>(v, static_cast<std::uint32_t>(hi)));
        c.armed = false;
    }
}
void SliderField(Context& c, const CabbirdUiServiceV1* ui, const std::string& label, double& value, float lo, float hi) {
    auto current = static_cast<float>(value);
    if (ui->slider_float(ui->user, StringView(c.layout.Field(ui, label, 180 * c.layout.scale)), &current, lo, hi)) {
        value = std::clamp(static_cast<double>(current), static_cast<double>(lo), static_cast<double>(hi));
        c.armed = false;
    }
}

// Two-click confirm shared by the enhance and piggy panels. Returns true when the second click
// fired; stores the command through the atomic. guids must be the exact ordered item list.
void TwoClickRun(Context& c, const CabbirdUiServiceV1* ui, Action action, const std::vector<std::int32_t>& guids,
                 int particle, const equiphelper::EnhanceSettings& enhance, int planSteps,
                 std::uint64_t generation, bool canStart, const std::string& arm, const std::string& confirm,
                 const std::string& tag) {
    // For an enhance run the armed plan also disarms when the enhance settings change, so the run
    // can only fire with the very settings the preview was built from (M3).
    if (c.armed && c.armedAction == action &&
        (c.armedGeneration != generation || c.armedIds != guids || !canStart ||
         (action == Action::Upgrade && !(c.armedEnhance == enhance)))) c.armed = false;
    if (c.armed && c.armedAction == action) {
        if (ui->button_enabled(ui->user, StringView(confirm + "###" + tag + "-fire"), 0, 0, canStart)) {
            auto command = std::make_shared<Command>();
            command->type = Command::Run;
            command->kind = Kind::Accessory;
            command->action = action;
            command->guids = guids;
            command->generation = generation;
            command->particle = particle;
            command->enhance = enhance;
            command->planSteps = planSteps;
            c.command.store(std::move(command));
            c.armed = false;
        }
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        if (ui->button(ui->user, StringView(c.text.Text("action.cancel", "Cancel") + "###" + tag + "-cancel"), 0, 0)) c.armed = false;
    } else if (ui->button_enabled(ui->user, StringView(arm + "###" + tag + "-arm"), 0, 0, canStart)) {
        c.armed = true; c.armedAction = action; c.armedGeneration = generation; c.armedIds = guids;
        c.armedEnhance = enhance;
    }
}

// M2: green bulk enhance. Target level, particle selection, reserves/floors, preview and start.
void DrawEnhance(Context& c, const CabbirdUiServiceV1* ui, const View* view, const OpView* op, const FatalLatch* fatal) {
    if (!c.costs.Loaded()) {
        ui->text(ui->user, StringView(c.text.Text("m2.disabled", "Enhance is disabled: the cost asset could not be loaded") +
            (c.costsError.empty() ? std::string{} : " (" + c.costsError + ")")));
        return;
    }
    const bool busy = (op && op->active) || (view && (view->scanning || view->stale));
    if (fatal) {
        // L4: {2} is the item guid, matching the "item {2}" wording in both locales.
        const auto ess = std::to_string(fatal->essence), amt = std::to_string(fatal->amount), id = std::to_string(fatal->guid);
        const std::string_view args[]{ess, amt, id};
        ui->text(ui->user, StringView(c.text.Format("m2.fatal",
            "!! FATAL: essence {0} dropped by {1} on item {2}; enhance is locked until the plugin reloads", args)));
        ui->separator(ui->user);
    }
    DrawOp(c, ui, op, Kind::Accessory);

    auto& s = c.draft;
    if (busy) {
        ui->text(ui->user, StringView(c.text.Text("m2.running", "A run is in progress; settings are locked")));
    } else {
        ui->text(ui->user, StringView(c.text.Text("m2.target", "Target level")));
        ui->same_line(ui->user, 0, 12 * c.layout.scale);
        if (ui->button_selected(ui->user, StringView("+3###enh-lv3"), 0, 0, s.enhanceTarget == 3, 1)) { s.enhanceTarget = 3; c.armed = false; }
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        if (ui->button_selected(ui->user, StringView(c.text.Text("m2.target-max", "+5 (max)") + "###enh-lv5"), 0, 0, s.enhanceTarget == 5, 1)) { s.enhanceTarget = 5; c.armed = false; }
        if (s.enhanceTarget == 5)
            ui->text(ui->user, StringView(c.text.Text("m2.max-hint", "+5 also spends green essence")));

        ui->text(ui->user, StringView(c.text.Text("m2.particles", "Particles to enhance")));
        for (int i = 0; i < equiphelper::kParticleCount; ++i) {
            if (i <= 6) {
                int checked = s.enhanceParticles[static_cast<std::size_t>(i)] ? 1 : 0;
                if (ui->checkbox(ui->user, StringView(ParticleName(c.text, 700 + i) + "###enh-p" + std::to_string(i)), &checked)) {
                    s.enhanceParticles[static_cast<std::size_t>(i)] = checked != 0; c.armed = false;
                }
            } else {
                s.enhanceParticles[static_cast<std::size_t>(i)] = false;   // 707/708 are gold-only
                ui->text(ui->user, StringView(ParticleName(c.text, 700 + i) + " (" + c.text.Text("m2.gold-only", "gold only") + ")"));
            }
            if (i % 3 != 2 && i != equiphelper::kParticleCount - 1) ui->same_line(ui->user, 0, 14 * c.layout.scale);
        }

        IntField(c, ui, c.text.Text("m2.white-reserve", "White essence reserve"), s.whiteReserve, 1000000000);
        if (s.enhanceTarget == 5) IntField(c, ui, c.text.Text("m2.green-reserve", "Green essence reserve"), s.greenReserve, 1000000000);
        IntField(c, ui, c.text.Text("m2.uni-reserve", "Uni reserve"), s.uniReserve, 1000000000);
        ui->text(ui->user, StringView(c.text.Text("m2.floors", "Particle floors (keep at least)")));
        float longest{};
        for (int i = 0; i <= 6; ++i)
            longest = std::max(longest, c.layout.TextWidth(ui, ParticleName(c.text, 700 + i)));
        const int columns = c.layout.Columns(c.layout.Input() + longest + 8 * c.layout.scale, 10);
        for (int i = 0; i <= 6; ++i) {   // 700..706; only green-usable particles
            IntField(c, ui, ParticleName(c.text, 700 + i) + "###enh-floor-" + std::to_string(i), s.particleFloor[static_cast<std::size_t>(i)], 1000000);
            if ((i + 1) % columns != 0 && i != 6) ui->same_line(ui->user, 0, 10 * c.layout.scale);
        }
        SliderField(c, ui, c.text.Text("m2.delay", "Enhance interval (s)"), s.upgradeDelay, 0.3f, 10.f);
        SliderField(c, ui, c.text.Text("m2.timeout", "Enhance reply timeout (s)"), s.upgradeTimeout, 2.f, 60.f);
    }
    ui->separator(ui->user);

    if (!view || !view->ready || !view->rows || !view->balancesRead) {
        ui->text(ui->user, StringView(c.text.Text("m2.need-scan", "Scan the bag first (particle balances required)")));
        return;
    }
    // M5: rebuild the plan only when the scan or the enhance settings change.
    const auto es = EnhanceOf(s);
    auto& cache = c.enhanceCache;
    if (!cache.valid || cache.generation != view->generation || !(cache.settings == es)) {
        const auto items = AccessoryItems(*view);
        cache.plan = equiphelper::BuildEnhancePlan(items, view->balances, es, c.costs);
        cache.guids.clear();
        std::set<std::int32_t> seen;
        for (const auto& st : cache.plan.steps) if (seen.insert(st.guid).second) cache.guids.push_back(st.guid);
        cache.settings = es; cache.generation = view->generation; cache.valid = true;
    }
    const auto& plan = cache.plan;
    const auto& guids = cache.guids;
    {
        const auto itemCount = Count(static_cast<std::size_t>(plan.itemCount));
        const auto steps = Count(plan.steps.size());
        const std::string_view args[]{itemCount, steps};
        ui->text(ui->user, StringView(c.text.Format("m2.preview", "Plan: {0} items, {1} steps", args)));
    }
    // Essence and uni totals.
    {
        CostLine line{c, ui, c.text.Text("m2.cost-essence", "Essence") + ":"};
        line.Add(MaterialName(c.text, 1600031), plan.essenceTotal[0]);
        line.Add(MaterialName(c.text, 1600032), plan.essenceTotal[1]);
        line.Show();
    }
    {
        CostLine line{c, ui, c.text.Text("m2.cost-particle", "Particles") + ":"};
        for (int i = 0; i < equiphelper::kParticleCount; ++i) {
            const auto count = plan.particleTotal[static_cast<std::size_t>(i)];
            if (count > 0) line.Add(ParticleName(c.text, 700 + i), count);
        }
        line.Add(c.text.Text("m2.cost-uni", "Uni"), plan.uniTotal);
        line.Show();
    }
    DrawMaterials(c, ui, plan.materialTotal);
    if (!plan.blocked.empty()) {
        const auto n = Count(plan.blocked.size());
        const std::string_view args[]{n};
        ui->text(ui->user, StringView(c.text.Format("m2.blocked", "{0} items blocked:", args)));
        std::map<int, int> byReason;
        for (const auto& b : plan.blocked) ++byReason[static_cast<int>(b.reason)];
        for (const auto& [reason, count] : byReason)
            ui->text(ui->user, StringView("  " + EnhanceBlockName(c.text, static_cast<equiphelper::EnhanceBlock>(reason)) +
                " x" + std::to_string(count)));
    }

    // M1: the Render thread relies only on the atomically published fatal pointer, never the Game
    // domain's own c.enhanceFatal flag.
    const bool canStart = !busy && !guids.empty() && fatal == nullptr;
    TwoClickRun(c, ui, Action::Upgrade, guids, 0, es, static_cast<int>(plan.steps.size()), view->generation, canStart,
        c.text.Text("m2.start", "Start enhancing"), c.text.Text("m2.confirm", "Confirm: start enhancing"), "enh");
}

// M4: piggy-bank smelt. Reclaims stored particles from enhanced white/green accessories before the
// particle hits its cap.
void DrawPiggy(Context& c, const CabbirdUiServiceV1* ui, const View* view, const OpView* op) {
    if (!c.costs.Loaded()) {
        // L9: show why the asset could not be used, as the enhance panel does.
        ui->text(ui->user, StringView(c.text.Text("m4.disabled", "Piggy smelt is disabled: the cost asset could not be loaded") +
            (c.costsError.empty() ? std::string{} : " (" + c.costsError + ")")));
        return;
    }
    const bool busy = (op && op->active) || (view && (view->scanning || view->stale));
    DrawOp(c, ui, op, Kind::Accessory);
    ui->text(ui->user, StringView(c.text.Text("m4.particle", "Particle to refill")));
    for (int i = 0; i < equiphelper::kParticleCount; ++i) {
        if (ui->button_selected(ui->user, StringView(ParticleName(c.text, 700 + i) + "###pig-p" + std::to_string(i)), 0, 0, c.piggyChoice == i, 1)) {
            if (c.piggyChoice != i) { c.piggyChoice = i; c.armed = false; }
        }
        if (i % 3 != 2 && i != equiphelper::kParticleCount - 1) ui->same_line(ui->user, 0, 8);
    }
    ui->separator(ui->user);
    if (!view || !view->ready || !view->rows || !view->balancesRead) {
        ui->text(ui->user, StringView(c.text.Text("m4.need-scan", "Scan the bag first (particle balances required)")));
        return;
    }
    const int pid = 700 + c.piggyChoice;
    const auto idx = static_cast<std::size_t>(c.piggyChoice);
    const long long cur = view->balances.particle[idx], cap = view->balances.particleCap[idx];
    if (cap <= 0) {
        ui->text(ui->user, StringView(c.text.Text("m4.no-cap", "This particle's cap is unknown; smelt refused")));
        return;
    }
    // M4/M5: the piggy plan excludes lock-rule and guard-protected items (enhanced exempt) and is
    // rebuilt only when the scan, the chosen particle, the lock rule or the guards change.
    const auto& keep = LockRule(c.draft, Kind::Accessory);
    auto& cache = c.piggyCache;
    if (!cache.valid || cache.generation != view->generation || cache.choice != c.piggyChoice ||
        !(cache.keep == keep) || !(cache.guards == c.draft.guards)) {
        const auto items = AccessoryItems(*view);
        cache.plan = equiphelper::BuildPiggyPlan(items, pid, cur, cap, c.costs, keep, c.draft.guards);
        cache.guids.clear();
        cache.guids.reserve(cache.plan.selected.size());
        for (const auto& e : cache.plan.selected) cache.guids.push_back(e.guid);
        cache.generation = view->generation; cache.choice = c.piggyChoice;
        cache.keep = keep; cache.guards = c.draft.guards; cache.valid = true;
    }
    const auto& plan = cache.plan;
    const auto& guids = cache.guids;
    {
        const auto sel = Count(plan.selected.size()), over = Count(plan.overflow.size());
        const std::string_view args[]{sel, over};
        ui->text(ui->user, StringView(c.text.Format("m4.preview", "Will smelt {0}; {1} would overflow", args)));
    }
    {
        const auto ret = std::to_string(plan.retTotal), after = std::to_string(plan.resultBalance), capText = std::to_string(cap);
        const std::string_view args[]{ret, after, capText};
        ui->text(ui->user, StringView(c.text.Format("m4.return", "Returns {0} particles -> {1} / {2}", args)));
    }
    const bool canStart = !busy && !guids.empty();
    TwoClickRun(c, ui, Action::SmeltPiggy, guids, pid, equiphelper::EnhanceSettings{}, static_cast<int>(guids.size()),
        view->generation, canStart,
        c.text.Text("m4.start", "Start smelting"), c.text.Text("m4.confirm", "Confirm: smelt (irreversible)"), "pig");
}

std::string CraftBlockName(const sdk::Localizer& text, equiphelper::CraftBlock block) {
    using B = equiphelper::CraftBlock;
    switch (block) {
    case B::NoSurplus: return text.Text("m6.block.no-surplus", "no surplus above the floor");
    case B::NoRecipe: return text.Text("m6.block.no-recipe", "no green recipe stores this particle");
    case B::AbsorbedByBlanks: return text.Text("m6.block.absorbed", "existing white and green items already absorb it");
    case B::MaxCount: return text.Text("m6.block.max", "per-run craft cap reached");
    case B::Material: return text.Text("m6.block.material", "material reserve reached");
    case B::Essence: return text.Text("m6.block.essence", "essence reserve reached");
    default: return text.Text("m6.block.none", "ok");
    }
}

// T26 §4/§5: one-key overflow guard. Makes green pieces (reusing the enhance tab's target, particle
// selection, floors and essence reserves) then, unless craft-only, enhances everything. Also hosts
// the craft-specific settings and the background-watch settings. Two-click confirm; the fatal latch
// disables the whole flow.
void DrawOverflow(Context& c, const CabbirdUiServiceV1* ui, const View* view, const OpView* op, const FatalLatch* fatal) {
    if (!c.costs.CraftLoaded()) {
        ui->text(ui->user, StringView(c.text.Text("m6.disabled", "Make-green is disabled: the craft table could not be loaded") +
            (c.costs.CraftError().empty() ? std::string{} : " (" + c.costs.CraftError() + ")")));
        return;
    }
    const bool busy = (op && op->active) || (view && (view->scanning || view->stale));
    if (fatal) {
        ui->text(ui->user, StringView(c.text.Text("m6.fatal", "!! Enhance is fatally locked; the overflow guard is disabled until the plugin reloads")));
        ui->separator(ui->user);
    }
    DrawOp(c, ui, op, Kind::Accessory);

    auto& s = c.draft;
    ui->text(ui->user, StringView(c.text.Text("m6.reuse", "Target level, particles, floors and essence reserves come from the Green enhance tab")));
    if (busy) {
        ui->text(ui->user, StringView(c.text.Text("m2.running", "A run is in progress; settings are locked")));
    } else {
        int mute = s.craftMutePopup ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("m6.mute-popup", "Mute craft reward popups")), &mute)) {
            s.craftMutePopup = mute != 0;
            c.armed = false;
        }
        int only = s.craftOnly ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("m6.craft-only", "Make green only (do not enhance afterwards)")), &only)) { s.craftOnly = only != 0; c.armed = false; }
        IntField(c, ui, c.text.Text("m6.max-count", "Max pieces per run"), s.craftMaxCount, 500);
        if (s.craftMaxCount < 1) s.craftMaxCount = 1;   // Valid() requires >= 1; input_uint32's low bound is 1 but clamp defensively
        IntField(c, ui, c.text.Text("m6.shard-reserve", "Keep rough leather"), s.craftShardReserve, 1000000000);
        IntField(c, ui, c.text.Text("m6.fiber-reserve", "Keep wind copper ingots"), s.craftFiberReserve, 1000000000);
        IntField(c, ui, c.text.Text("m6.type1-reserve", "Keep moon linen"), s.craftType1Reserve, 1000000000);
        SliderField(c, ui, c.text.Text("m6.order-timeout", "Order confirm timeout (s)"), s.craftOrderTimeout, 2.f, 30.f);
        SliderField(c, ui, c.text.Text("m6.finish-timeout", "Finish wait timeout (s)"), s.craftFinishTimeout, 10.f, 600.f);
        SliderField(c, ui, c.text.Text("m6.delay", "Interval between pieces (s)"), s.craftDelay, 0.3f, 10.f);
        ui->separator(ui->user);
        int watch = s.overflowWatch ? 1 : 0;
        if (ui->checkbox(ui->user, StringView(c.text.Text("m6.watch", "Background auto overflow guard")), &watch)) { s.overflowWatch = watch != 0; c.armed = false; }
        if (s.overflowWatch) {
            SliderField(c, ui, c.text.Text("m6.interval", "Check interval (s)"), s.overflowCheckInterval, 10.f, 3600.f);
            IntField(c, ui, c.text.Text("m6.trigger", "Trigger at % of cap"), s.overflowTriggerPercent, 100);
            if (s.overflowTriggerPercent < 50) s.overflowTriggerPercent = 50;
            SliderField(c, ui, c.text.Text("m6.scan-timeout", "Scan wait timeout (s)"), s.overflowScanTimeout, 10.f, 600.f);
            SliderField(c, ui, c.text.Text("m6.retry-delay", "Retry delay after a transient failure (s)"), s.overflowRetryDelay, 30.f, 3600.f);
            ui->text(ui->user, StringView(c.text.Text("m6.watch-note", "Auto runs with no confirmation; it waits while busy, in battle or after a failed auto run")));
            if (c.overflowAutoFailed.load()) ui->text(ui->user, StringView(c.text.Text("m6.auto-failed", "The last auto run failed; run once manually to re-arm auto")));
            else if (c.overflowRetryWaiting.load()) ui->text(ui->user, StringView(c.text.Text("m6.retry-wait", "The last auto run hit a transient failure; it retries automatically, waiting a little longer each time, and never pauses permanently")));
        }
    }
    ui->separator(ui->user);

    if (!view || !view->ready || !view->rows || !view->balancesRead) {
        ui->text(ui->user, StringView(c.text.Text("m2.need-scan", "Scan the bag first (particle balances required)")));
        return;
    }
    const auto es = EnhanceOf(s);
    const auto cs = CraftOf(s);
    auto& cache = c.craftCache;
    if (!cache.valid || cache.generation != view->generation || !(cache.enhance == es) || !(cache.craft == cs)) {
        const auto items = AccessoryItems(*view);
        cache.plan = equiphelper::BuildCraftPlan(items, view->balances, es, cs, c.costs);
        cache.pieces.clear();
        for (const auto& step : cache.plan.steps) ++cache.pieces[{step.particle, step.accessory}];
        // whether the chained enhance pass would do anything (used to gate the Run button).
        cache.hasEnhanceWork = !equiphelper::BuildEnhancePlan(items, view->balances, es, c.costs).steps.empty();
        cache.enhance = es; cache.craft = cs; cache.generation = view->generation; cache.valid = true;
    }
    const auto& plan = cache.plan;
    {
        const auto pieces = Count(static_cast<std::size_t>(plan.pieceCount));
        const auto target = std::to_string(s.enhanceTarget);
        const std::string_view args[]{pieces, target};
        ui->text(ui->user, StringView(c.text.Format("m6.preview", "Plan (target +{1}): make {0} green pieces", args)));
    }
    if (!plan.steps.empty()) {
        for (const auto& [key, count] : cache.pieces) {
            const auto [particle, accessory] = key;
            const auto* name = c.names.Find(Names::Accessory, accessory);
            const auto item = name ? *name : std::to_string(accessory);
            const auto element = ParticleName(c.text, particle);
            const auto quantity = std::to_string(count);
            const std::string_view args[]{item, element, quantity};
            ui->text(ui->user, StringView(c.text.Format("m6.piece", "{0} ({1}) x{2}", args)));
        }
    }
    DrawMaterials(c, ui, plan.materialTotal);
    if (plan.essenceTotal[0] > 0 || plan.essenceTotal[1] > 0) {
        CostLine line{c, ui, c.text.Text("m6.cost-essence", "Essence to enhance the new pieces") + ":"};
        line.Add(MaterialName(c.text, 1600031), plan.essenceTotal[0]);
        line.Add(MaterialName(c.text, 1600032), plan.essenceTotal[1]);
        line.Show();
    }
    for (const auto& b : plan.blocked) {
        const auto pid = ParticleName(c.text, b.particle);
        const auto reason = CraftBlockName(c.text, b.reason);
        if (b.reason == equiphelper::CraftBlock::NoSurplus || b.reason == equiphelper::CraftBlock::AbsorbedByBlanks) continue;
        const std::string_view args[]{pid, reason};
        ui->text(ui->user, StringView(c.text.Format("m6.blocked", "{0}: {1}", args)));
    }

    // "run" needs real work — pieces to craft, or (when chaining) an enhance plan that is non-empty.
    // A non-craft-only run with neither is an empty run, so it stays disabled and cannot clear the latch.
    const bool hasWork = !plan.steps.empty() || (!s.craftOnly && cache.hasEnhanceWork);
    const bool canStart = !busy && fatal == nullptr && hasWork;
    // Two-click confirm dedicated to craft: disarm on any change of the plan, the craft settings, the
    // enhance snapshot or the chain choice, so the run fires only with exactly the previewed plan.
    const bool chain = !s.craftOnly;
    if (c.armed && c.armedAction == Action::Craft) {
        if (!canStart || c.armedGeneration != view->generation || c.armedCraftSteps != plan.steps ||
            c.armedCraftChain != chain || !(c.armedCraftSet == cs) || !(c.armedEnhance == es)) c.armed = false;
    }
    if (c.armed && c.armedAction == Action::Craft) {
        if (ui->button_enabled(ui->user, StringView(c.text.Text("m6.confirm", "Confirm: run overflow guard") + "###ovf-fire"), 0, 0, canStart)) {
            auto command = std::make_shared<Command>();
            command->type = Command::Run;
            command->kind = Kind::Accessory;
            command->action = Action::Craft;
            command->generation = view->generation;
            command->craftSteps = plan.steps;
            command->enhance = es;
            command->craftSet = cs;
            command->chainEnhance = chain;
            command->planSteps = static_cast<int>(plan.steps.size());
            c.command.store(std::move(command));
            c.armed = false;
        }
        ui->same_line(ui->user, 0, 8 * c.layout.scale);
        if (ui->button(ui->user, StringView(c.text.Text("action.cancel", "Cancel") + "###ovf-cancel"), 0, 0)) c.armed = false;
    } else {
        const auto label = chain ? c.text.Text("m6.start", "Run overflow guard (make + enhance)")
                                 : c.text.Text("m6.start-only", "Make green only");
        if (ui->button_enabled(ui->user, StringView(label + "###ovf-arm"), 0, 0, canStart)) {
            c.armed = true; c.armedAction = Action::Craft; c.armedGeneration = view->generation;
            c.armedCraftSteps = plan.steps; c.armedCraftChain = chain; c.armedCraftSet = cs; c.armedEnhance = es;
        }
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1* ui) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!ui || ui->struct_size < kRequiredUiSize || !c.window.id) return;
        // A first click is forgotten once the window was out of sight: closed or the overlay hidden
        // (on_draw is not called then), or folded (no frame).
        const auto now = GetTickCount64();
        if (c.lastDrawAt == 0 || now - c.lastDrawAt > 500) c.armed = false;
        c.lastDrawAt = now;
        const automation::WindowFrame frame(c.windows, c.window);
        if (!frame) { c.armed = false; return; }
        c.layout.Measure(ui);
        c.seenAt.store(now);
        const auto view = c.view.load();
        if (view && view->ready && view->owner != c.ticksOwner) {
            // Unticked guids belong to one account; another account starts with every row ticked.
            c.excluded = {};
            for (auto& version : c.excludedVersion) ++version;
            c.ticksOwner = view->owner;
            c.armed = false;
        }
        const auto op = c.op.load();
        const auto fatal = c.fatal.load();
        const auto locale = c.text.Locale();
        const auto before = c.draft;
        // M1 particle overview, always on top of the window.
        DrawParticleBar(c, ui, view.get());
        if (ui->begin_tab_bar(ui->user, StringView("equip-helper.tabs"), 0)) {
            struct EndBar final { const CabbirdUiServiceV1* ui; ~EndBar() { ui->end_tab_bar(ui->user); } } bar{ui};
            const auto tab = [&](const std::string& label, const char* id, Kind kind) {
                if (!ui->begin_tab_item(ui->user, StringView(label + "###" + id), nullptr, 0, 1)) return;
                struct EndItem final { const CabbirdUiServiceV1* ui; ~EndItem() { ui->end_tab_item(ui->user); } } item{ui};
                if (c.tab != static_cast<int>(kind)) { c.tab = static_cast<int>(kind); c.armed = false; }
                DrawKind(c, ui, view.get(), op.get(), kind, locale);
            };
            const auto panel = [&](const std::string& label, const char* id, int index, auto&& body) {
                if (!ui->begin_tab_item(ui->user, StringView(label + "###" + id), nullptr, 0, 1)) return;
                struct EndItem final { const CabbirdUiServiceV1* ui; ~EndItem() { ui->end_tab_item(ui->user); } } item{ui};
                if (c.tab != index) { c.tab = index; c.armed = false; }
                body();
            };
            tab(c.text.Text("tab.accessory", "Accessories"), "equip-helper.accessory", Kind::Accessory);
            tab(c.text.Text("tab.soul", "Soul essences"), "equip-helper.soul", Kind::Soul);
            panel(c.text.Text("tab.enhance", "Green enhance"), "equip-helper.enhance", 2,
                  [&] { DrawEnhance(c, ui, view.get(), op.get(), fatal.get()); });
            panel(c.text.Text("tab.piggy", "Piggy smelt"), "equip-helper.piggy", 3,
                  [&] { DrawPiggy(c, ui, view.get(), op.get()); });
            panel(c.text.Text("tab.overflow", "Overflow guard"), "equip-helper.overflow", 4,
                  [&] { DrawOverflow(c, ui, view.get(), op.get(), fatal.get()); });
        }
        // Settings are handed to the Game domain, which persists them; the window does no I/O.
        if (!(c.draft == before)) c.pendingSettings.store(std::make_shared<const Settings>(c.draft));
    } catch (...) {}
}

// ---------------------------------------------------------------- Lifecycle

CabbirdStatusV1 CABBIRD_CALL CleanupRuntime(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        native::Runtime r(*api, &c.cache);
        c.runner.Reset(r);
        c.upgradeRunner.Reset(r);
        c.craftRunner.Reset(r);
        c.scan = {};
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
// Release notification hooks even when no reply handles need the game runtime.
CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        const auto hookStatus = c.craftMute.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        c.scan = {};
        if (!c.runner.HasHandles() && !c.upgradeRunner.HasHandles() && !c.craftRunner.HasHandles()) {
            c.runner.Clear(); c.upgradeRunner.Clear(); c.craftRunner.Clear(); return hookStatus;
        }
        const auto status = c.il2cpp->with_runtime_v2(c.il2cpp->user, CleanupRuntime, &c);
        if (Succeeded(status)) return hookStatus;
        const bool released = c.runner.ReleaseHandles(c.il2cpp) & c.upgradeRunner.ReleaseHandles(c.il2cpp) &
            c.craftRunner.ReleaseHandles(c.il2cpp);
        return released ? hookStatus : status;
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}
CabbirdStatusV1 RegisterCleanup(Context& c) {
    if (c.cleanup.id) return Ok();
    return c.lifecycle->register_stop_cleanup(c.lifecycle->user, Cleanup, &c, &c.cleanup);
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>();
        c->text = sdk::Localizer(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        const auto* ui = sdk::Host(host).Query<CabbirdUiServiceV1>(CABBIRD_UI_SERVICE_V1_ID).get();
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto extended = sdk::Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = extended && extended->struct_size >= sizeof(*extended.get()) ? extended.get() : nullptr;
        const auto* hook = sdk::Host(host).Query<CabbirdUnityMethodHookServiceV1>(CABBIRD_UNITY_METHOD_HOOK_SERVICE_V1_ID).get();
        c->craftMute.service = hook && hook->struct_size >= sizeof(*hook) ? hook : nullptr;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->plugin_directory ||
            !ui || ui->struct_size < kRequiredUiSize || !ui->button || !ui->button_enabled || !ui->button_selected || !ui->checkbox || !ui->checkbox_square ||
            !ui->slider_float || !ui->input_uint32 || !ui->text || !ui->same_line || !ui->separator || !ui->set_next_item_width ||
            !ui->begin_child || !ui->end_child || !ui->begin_table || !ui->table_next_row || !ui->table_next_column || !ui->end_table ||
            !ui->begin_tab_bar || !ui->end_tab_bar || !ui->begin_tab_item || !ui->end_tab_item ||
            !c->windows || !c->windows->register_window || !c->windows->release_window || !c->windows->begin || !c->windows->end ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->il2cpp->release_handles ||
            !c->lifecycle || !c->lifecycle->register_stop_cleanup || !c->lifecycle->unregister_stop_cleanup)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        const auto bound = c->config.Bind(host, kSettingsId, Schema());
        if (!Succeeded(bound)) return bound;
        if (const auto saved = c->config.Read()) {
            bool restored{};
            try {
                const auto settings = saved->get<Settings>();
                if (Valid(settings)) { c->settings = settings; restored = true; }
            } catch (...) {}
            if (!restored) Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "saved settings are invalid; defaults retained");
        }
        c->draft = c->settings;
        // M7: particles 707/708 are gold-only and never enhance green gear; force them off at load so
        // a stale or hand-edited config cannot enable them (the window also forces this each frame).
        c->settings.enhanceParticles[7] = c->settings.enhanceParticles[8] = false;
        c->draft.enhanceParticles[7] = c->draft.enhanceParticles[8] = false;
        std::size_t size{};
        auto status = c->core->plugin_directory(c->core->user, nullptr, &size);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return status;
        std::string directory(size, '\0');
        status = c->core->plugin_directory(c->core->user, directory.data(), &size);
        if (!Succeeded(status)) return status;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        const std::filesystem::path assets = std::filesystem::path(std::u8string_view(
            reinterpret_cast<const char8_t*>(directory.data()), directory.size())) / "assets";
        if (!c->names.Load(assets / "equip-names.json", c->text.Locale()))
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "assets/equip-names.json could not be read; the client's own names are shown");
        // The offline cost asset drives the enhance preview and the piggy plan. Without it those
        // features stay disabled (the window says why); the particle overview still works.
        if (!c->costs.Load(assets / "equip-costs.json")) {
            c->costsError = c->costs.Error();
            Log(*c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "assets/equip-costs.json could not be used: " + c->costsError);
        }
        const auto cleanup = RegisterCleanup(*c);
        if (!Succeeded(cleanup)) return cleanup;
        *output = c.release();
        return Ok();
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        // Registered in Load; registered again should a host ever start a stopped plugin.
        const auto cleanup = RegisterCleanup(c);
        if (!Succeeded(cleanup)) return cleanup;
        CabbirdWindowSpecV1 spec{sizeof(spec)};
        spec.id = StringView("equip-helper-main");
        const auto title = c.text.Text("window.title", "Equip Helper");
        spec.title = StringView(title);
        spec.initial_width = 1040; spec.initial_height = 640;
        spec.minimum_width = 640; spec.minimum_height = 320;
        return c.windows->register_window(c.windows->user, &spec, &c.window);
    } catch (...) { return Status(CABBIRD_STATUS_V1_FAILED); }
}

// Every step runs even when an earlier one fails; the first failure is returned.
CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    CabbirdStatusV1 result = c.craftMute.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
    const auto keep = [&](const CabbirdStatusV1& status) {
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND && Succeeded(result)) result = status;
    };
    try {
        if (const auto pending = c.pendingSettings.exchange(nullptr)) {
            c.settings = *pending;
            static_cast<void>(c.config.Queue(Json(c.settings)));
        }
        if (!c.config.Stop()) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "settings could not be saved");
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    try {
        if (c.window.id) keep(c.windows->release_window(c.windows->user, c.window));
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    c.window = {};
    try {
        if (c.cleanup.id) keep(c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup));
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    c.cleanup = {};
    if (!c.runner.ReleaseHandles(c.il2cpp)) keep(Status(CABBIRD_STATUS_V1_FAILED));
    if (!c.upgradeRunner.ReleaseHandles(c.il2cpp)) keep(Status(CABBIRD_STATUS_V1_FAILED));
    if (!c.craftRunner.ReleaseHandles(c.il2cpp)) keep(Status(CABBIRD_STATUS_V1_FAILED));
    try {
        c.command.store(nullptr);
        c.view.store(nullptr);
        c.op.store(nullptr);
        c.pendingSettings.store(nullptr);
        c.seenAt.store(0);
        // M2: the fatal latch (c.fatal and c.enhanceFatal) is deliberately not cleared here; it is the
        // enhance safety gate and must survive a disable/enable, releasing only when the plugin is
        // reloaded (a fresh Context). Every other piece of state below is reset as before.
        c.piggyParticle = 0;
        // T26: the overflow-guard orchestration state resets, but overflowAutoFailed is deliberately
        // kept (like the fatal latch) so a disable/enable does not silently re-arm auto after a failure.
        c.chainEnhance = false;
        c.pendingEnhanceAfterScan = false;
        c.pendingWatchEval = false;
        c.overflowFlow = false;
        c.chainOwner = 0;
        c.watchBeforeGen = 0;
        c.watchOwner = 0;
        c.watchDeadline = 0;
        c.lastWatchSkip.clear();
        c.lastEvalSummary.clear();
        c.watchCache = {};
        // the transient-retry timer and counter reset on Stop; overflowAutoFailed is deliberately
        // kept (like the fatal latch), so a disable/enable does not silently re-arm auto after a failure.
        c.overflowRetryAt = 0;
        c.overflowTransientFails = 0;
        c.overflowRetryWaiting.store(false);
        c.autoCancelRequested = false;
        c.autoRun = false;
        c.overflowNextCheck = 0;
        c.craftCache = {};
        c.armedCraftChain = false;
        c.armedCraftSteps.clear();
        c.armedCraftSet = {};
        c.scan = {};
        c.tables.Clear();
        c.cache = native::Cache{};
        c.nextTick = c.retryAt = c.heldUntil = 0;
        c.failures = 0;
        c.rescan = false;
        c.lastError.clear();
        c.armed = false;
        c.armedIds.clear();
        c.ticksOwner = 0;
        c.lastDrawAt = 0;
        c.excluded = {};
        c.excludedVersion = {};
        c.derived = {};
        c.selections = {};
        c.enhanceCache = {};
        c.piggyCache = {};
        c.openSection.clear();
        c.sectionPage.clear();
    } catch (...) { keep(Status(CABBIRD_STATUS_V1_FAILED)); }
    return result;
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try { delete static_cast<Context*>(raw); } catch (...) {}
}
} // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* d) {
    if (!d || d->struct_size < sizeof(*d) || d->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    d->id = StringView(kId);
    d->name = StringView("Equip Helper");
    d->author = StringView("Sakuya");
    d->version = StringView("0.3.2");
    d->struct_size = sizeof(*d);
    d->api_minor = CABBIRD_PLUGIN_API_V1_MINOR;
    d->on_load = Load;
    d->on_start = Start;
    d->on_stop = Stop;
    d->on_unload = Unload;
    d->on_update = Update;
    d->on_draw = Draw;
    return Ok();
}

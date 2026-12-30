// Capture Notify: standalone read-only multi-platform push companion for RouteCapture.
//  - watches logs/cabbird-runtime.jsonl for RouteCapture notes (special sightings, capture failures)
//  - read-only polls L_CatalogStore.petCatalog obtainCount for special capture successes
//  - optionally filters pushes by RouteCapture's live kill/catch target list
//  - sends notifications from a background worker via SMTP Mail or WinHTTP webhooks
// Never hooks game functions, writes game memory, or sends game packets.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <windows.h>

#include "smtp.hpp"
#include "http_push.hpp"

#include "cabbird/plugin_support/native_capture.hpp"
#include "cabbird/plugin_support/spatial.hpp"
#include "cabbird/plugin_support/xlua_values.hpp"
#include "cabbird/sdk/localization.hpp"
#include "cabbird/sdk/services/core.h"
#include "cabbird/sdk/services/game_lifecycle.h"
#include "cabbird/sdk/services/plugin_state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

// Manual-mapper safe Win32 TLS replacement for MinGW libstdc++ Itanium EH globals.
#if defined(__MINGW32__) || defined(__MINGW64__)
extern "C" {
static LONG g_captureNotifyEhIndex = -1;
static void* CaptureNotifyEhGlobalsForCurrentThread() noexcept {
    LONG index = g_captureNotifyEhIndex;
    if (index < 0) {
        const DWORD created = TlsAlloc();
        if (created == TLS_OUT_OF_INDEXES) return nullptr;
        const LONG previous = InterlockedCompareExchange(&g_captureNotifyEhIndex, static_cast<LONG>(created), -1);
        if (previous < 0) {
            index = static_cast<LONG>(created);
        } else {
            TlsFree(created);
            index = previous;
        }
    }
    void* slot = TlsGetValue(static_cast<DWORD>(index));
    if (!slot) {
        slot = HeapAlloc(GetProcessHeap(), HEAP_ZERO_MEMORY, 64);
        if (slot) TlsSetValue(static_cast<DWORD>(index), slot);
    }
    return slot;
}
void* __cxa_get_globals() noexcept { return CaptureNotifyEhGlobalsForCurrentThread(); }
void* __cxa_get_globals_fast() noexcept { return CaptureNotifyEhGlobalsForCurrentThread(); }
}
#endif

namespace {
using namespace cabbird::sdk;
using namespace cabbird::plugins;
using Clock = std::chrono::steady_clock;

// ---------------------------------------------------------------------------
// Settings
// ---------------------------------------------------------------------------
struct Settings {
    int enabled{};
    int notifySpecial{1};
    int notifyCapture{1};
    int notifyStall{1};
    int notifyFail{};
    int filterByRouteList{};

    // 1. SMTP Mail
    int smtpEnabled{};
    std::string smtpHost{"smtp.qq.com"};
    std::uint32_t smtpPort{465};
    std::string sender;
    std::string authCode;
    std::string recipient;

    // 2. ServerChan
    int serverChanEnabled{};
    std::string serverChanKey;

    // 3. PushPlus
    int pushPlusEnabled{};
    std::string pushPlusToken;
    std::string pushPlusTopic;

    // 4. Bark (iOS)
    int barkEnabled{};
    std::string barkUrl;
    std::string barkGroup{"CaptureNotify"};
    std::string barkSound;

    // 5. WeCom
    int weComEnabled{};
    std::string weComWebhook;

    // 6. DingTalk
    int dingTalkEnabled{};
    std::string dingTalkWebhook;

    // 7. Feishu
    int feishuEnabled{};
    std::string feishuWebhook;

    // 8. Discord
    int discordEnabled{};
    std::string discordWebhook;

    // 9. Telegram
    int telegramEnabled{};
    std::string telegramApi{"https://api.telegram.org"};
    std::string telegramToken;
    std::string telegramChatId;

    // 10. Custom Webhook
    int customEnabled{};
    std::string customWebhook;

    bool operator==(const Settings&) const = default;
};

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
    Settings,
    enabled, notifySpecial, notifyCapture, notifyStall, notifyFail, filterByRouteList,
    smtpEnabled, smtpHost, smtpPort, sender, authCode, recipient,
    serverChanEnabled, serverChanKey,
    pushPlusEnabled, pushPlusToken, pushPlusTopic,
    barkEnabled, barkUrl, barkGroup, barkSound,
    weComEnabled, weComWebhook,
    dingTalkEnabled, dingTalkWebhook,
    feishuEnabled, feishuWebhook,
    discordEnabled, discordWebhook,
    telegramEnabled, telegramApi, telegramToken, telegramChatId,
    customEnabled, customWebhook)

Json Schema() {
    const Json shortText{{"type", "string"}, {"maxLength", 255}};
    const Json longText{{"type", "string"}, {"maxLength", 511}};
    const Json portSchema{{"type", "integer"}, {"minimum", 1}, {"maximum", 65535}};
    return ObjectSchema({
        {"enabled", ToggleSchema()},
        {"notifySpecial", ToggleSchema()},
        {"notifyCapture", ToggleSchema()},
        {"notifyStall", ToggleSchema()},
        {"notifyFail", ToggleSchema()},
        {"filterByRouteList", ToggleSchema()},
        {"smtpEnabled", ToggleSchema()},
        {"smtpHost", shortText},
        {"smtpPort", portSchema},
        {"sender", shortText},
        {"authCode", shortText},
        {"recipient", shortText},
        {"serverChanEnabled", ToggleSchema()},
        {"serverChanKey", longText},
        {"pushPlusEnabled", ToggleSchema()},
        {"pushPlusToken", shortText},
        {"pushPlusTopic", shortText},
        {"barkEnabled", ToggleSchema()},
        {"barkUrl", longText},
        {"barkGroup", shortText},
        {"barkSound", shortText},
        {"weComEnabled", ToggleSchema()},
        {"weComWebhook", longText},
        {"dingTalkEnabled", ToggleSchema()},
        {"dingTalkWebhook", longText},
        {"feishuEnabled", ToggleSchema()},
        {"feishuWebhook", longText},
        {"discordEnabled", ToggleSchema()},
        {"discordWebhook", longText},
        {"telegramEnabled", ToggleSchema()},
        {"telegramApi", longText},
        {"telegramToken", shortText},
        {"telegramChatId", shortText},
        {"customEnabled", ToggleSchema()},
        {"customWebhook", longText},
    });
}

bool Valid(const Settings& s) {
    return Toggle(s.enabled) && Toggle(s.notifySpecial) && Toggle(s.notifyCapture) && Toggle(s.notifyStall) &&
           Toggle(s.notifyFail) && Toggle(s.filterByRouteList) &&
           Toggle(s.smtpEnabled) && Toggle(s.serverChanEnabled) && Toggle(s.pushPlusEnabled) &&
           Toggle(s.barkEnabled) && Toggle(s.weComEnabled) && Toggle(s.dingTalkEnabled) &&
           Toggle(s.feishuEnabled) && Toggle(s.discordEnabled) && Toggle(s.telegramEnabled) &&
           Toggle(s.customEnabled) &&
           s.smtpPort >= 1 && s.smtpPort <= 65535 &&
           s.smtpHost.size() <= 255 && s.sender.size() <= 255 && s.authCode.size() <= 255 &&
           s.recipient.size() <= 255 && s.serverChanKey.size() <= 511 &&
           s.pushPlusToken.size() <= 255 && s.pushPlusTopic.size() <= 255 &&
           s.barkUrl.size() <= 511 && s.barkGroup.size() <= 255 && s.barkSound.size() <= 255 &&
           s.weComWebhook.size() <= 511 && s.dingTalkWebhook.size() <= 511 &&
           s.feishuWebhook.size() <= 511 && s.discordWebhook.size() <= 511 &&
           s.telegramApi.size() <= 511 && s.telegramToken.size() <= 255 && s.telegramChatId.size() <= 255 &&
           s.customWebhook.size() <= 511;
}

struct Outgoing {
    std::string text;
    bool test{};
    std::string targetChannel;
    std::optional<Settings> settingsSnapshot;
};

struct HistoryEntry {
    std::string stamp;
    bool ok{};
    std::string summary;
};

struct PetInfo {
    std::string name;
    Clock::time_point nameSeen{};
};

struct SpecialSighting {
    std::uint32_t petId{};
    int type{};
    Clock::time_point seen{};
    bool consumed{};
};

struct SpeciesMeta {
    std::uint32_t petId{};
    int familyId{};
    std::string zhName;
    std::string jaName;
};

struct RouteFilterState {
    bool configFound{};
    std::set<std::uint32_t> allowedPetIds;
    std::set<std::string> allowedNames;
    std::vector<std::string> displayNames;
};

struct Context {
    explicit Context(const CabbirdHostApiV1* host) : text(host) {}
    Localizer text;
    ConfigStore config;
    const CabbirdCoreServiceV1* core{};
    const CabbirdUiServiceV1* ui{};
    const CabbirdWindowServiceV1* windows{};
    const CabbirdIl2CppServiceV2* il2cpp{};
    const CabbirdGameLifecycleServiceV1* lifecycle{};
    const CabbirdPluginStateServiceV1* state{};
    CabbirdGenerationHandleV1 window{}, cleanup{};
    std::atomic_bool running{};
    std::atomic_bool logFound{};
    std::mutex lock;
    Settings settings;
    std::string lastSuccess, lastError, monitorError;
    std::deque<HistoryEntry> history;
    RouteFilterState routeFilter;

    // Paths
    std::filesystem::path logPath, statePath;
    std::filesystem::path routeConfigPath, routeConfigFallbackPath, routeSpeciesTsvPath;

    // Species lookup table loaded once from RouteCapture/assets/data/kibo_points.tsv
    std::unordered_map<std::uint32_t, SpeciesMeta> speciesById;
    std::unordered_map<std::string, std::vector<std::uint32_t>> speciesByName;
    std::unordered_map<int, std::vector<std::uint32_t>> speciesByFamily;
    Clock::time_point nextRouteSync{};
    std::filesystem::file_time_type lastRouteMtime{};
    bool hasRouteMtime{};

    // Log monitor (Update thread only)
    std::uint64_t logOffset{};
    long long logSeq{-1};
    std::string logSession;
    std::string logPartial;
    bool logBaseline{};
    Clock::time_point nextLogPoll{};

    // Stall watchdog (Update / Game thread only): arms only after RouteCapture emits live run logs
    static constexpr auto kStallTimeout = std::chrono::minutes(30);
    bool stallArmed{};
    bool stallAlertSent{};
    Clock::time_point lastKillActivity{};

    // Runtime scan
    native::Cache cache;
    std::map<std::uint32_t, PetInfo> pets;
    std::map<std::pair<std::uint32_t, std::uint64_t>, SpecialSighting> specials;
    std::unordered_map<std::uint32_t, int> dex;
    bool dexBaseline{};
    std::size_t entityCursor{};
    int pollTick{};
    Clock::time_point nextMonitor{};
    std::vector<Outgoing> fresh;

    // Sender thread
    static constexpr std::size_t kMaxQueueSize = 64;
    std::mutex queueLock;
    std::condition_variable queueCv;
    std::deque<Outgoing> queue;
    std::atomic_bool stopWorker{false};
    capture_notify::smtp::CancelToken smtpCancel;
    capture_notify::http::CancelToken httpCancel;
    std::thread worker;

    // UI thread state (Draw only)
    bool drawInit{};
    Settings drawSettings;
    std::array<bool, 10> expanded{true, false, false, false, false, false, false, false, false, false};
    std::array<char, 256> bufSmtpHost{}, bufSender{}, bufAuth{}, bufRecipient{};
    std::array<char, 512> bufServerChanKey{};
    std::array<char, 256> bufPushPlusToken{}, bufPushPlusTopic{};
    std::array<char, 512> bufBarkUrl{};
    std::array<char, 256> bufBarkGroup{}, bufBarkSound{};
    std::array<char, 512> bufWeCom{}, bufDingTalk{}, bufFeishu{}, bufDiscord{};
    std::array<char, 512> bufTgApi{};
    std::array<char, 256> bufTgToken{}, bufTgChatId{};
    std::array<char, 512> bufCustom{};
};

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
std::string Trim(std::string value) {
    auto notSpace = [](unsigned char ch) { return !std::isspace(ch); };
    value.erase(value.begin(), std::find_if(value.begin(), value.end(), notSpace));
    value.erase(std::find_if(value.rbegin(), value.rend(), notSpace).base(), value.end());
    return value;
}

std::string SpecialLabel(const Context& c, int type) {
    switch (type) {
        case 1: return c.text.Text("rarity.color", "Color ");
        case 2: return c.text.Text("rarity.flash", "Flash ");
        case 3: return c.text.Text("rarity.flash_color", "Flash Color ");
        case 4: return c.text.Text("rarity.star", "Star ");
        case 5: return c.text.Text("rarity.flash_star", "Flash Star ");
        default: return {};
    }
}

std::string ClockText() {
    const std::time_t now = std::time(nullptr);
    std::tm tmVal{};
    char buf[16]{};
    if (localtime_s(&tmVal, &now) == 0) {
        std::snprintf(buf, sizeof buf, "%02d:%02d:%02d", tmVal.tm_hour, tmVal.tm_min, tmVal.tm_sec);
    }
    return buf;
}

void Log(Context& c, std::uint32_t level, const std::string& message) {
    try {
        if (c.core && c.core->log) c.core->log(c.core->user, level, StringView(message));
    } catch (...) {}
}

bool ExtractMarked(const std::string& message, const std::string& marker, std::string& name, std::string& detail) {
    const auto pos = message.find(marker);
    if (pos == std::string::npos) return false;
    std::string rest = message.substr(pos + marker.size());
    while (!rest.empty() && (rest.back() == '\r' || rest.back() == '\n' || rest.back() == ' ')) rest.pop_back();
    const std::string openFull = "\xEF\xBC\x88";
    const std::string closeFull = "\xEF\xBC\x89";
    auto open = rest.rfind(openFull);
    auto close = rest.rfind(closeFull);
    if (open != std::string::npos && close != std::string::npos && close > open) {
        name = Trim(rest.substr(0, open));
        detail = Trim(rest.substr(open + openFull.size(), close - open - openFull.size()));
    } else {
        open = rest.rfind('(');
        close = rest.rfind(')');
        if (open != std::string::npos && close != std::string::npos && close > open) {
            name = Trim(rest.substr(0, open));
            detail = Trim(rest.substr(open + 1, close - open - 1));
        } else {
            name = Trim(rest);
            detail.clear();
        }
    }
    return !name.empty();
}

void EnqueueFresh(Context& c, std::string text) {
    c.fresh.push_back(Outgoing{std::move(text), false, {}, std::nullopt});
}

std::string ChannelName(const Context& c, std::string_view ch) {
    if (ch == "smtp") return c.text.Text("channel.smtp.short", "SMTP Mail");
    if (ch == "serverchan") return c.text.Text("channel.serverchan.short", "ServerChan");
    if (ch == "pushplus") return c.text.Text("channel.pushplus.short", "PushPlus");
    if (ch == "bark") return c.text.Text("channel.bark.short", "Bark");
    if (ch == "wecom") return c.text.Text("channel.wecom.short", "WeCom");
    if (ch == "dingtalk") return c.text.Text("channel.dingtalk.short", "DingTalk");
    if (ch == "feishu") return c.text.Text("channel.feishu.short", "Feishu");
    if (ch == "discord") return c.text.Text("channel.discord.short", "Discord");
    if (ch == "telegram") return c.text.Text("channel.telegram.short", "Telegram");
    if (ch == "custom") return c.text.Text("channel.custom.short", "Custom Webhook");
    return std::string(ch);
}

std::vector<std::string> EnabledChannelNames(const Context& c, const Settings& s) {
    std::vector<std::string> names;
    if (s.smtpEnabled) names.push_back(ChannelName(c, "smtp"));
    if (s.serverChanEnabled) names.push_back(ChannelName(c, "serverchan"));
    if (s.pushPlusEnabled) names.push_back(ChannelName(c, "pushplus"));
    if (s.barkEnabled) names.push_back(ChannelName(c, "bark"));
    if (s.weComEnabled) names.push_back(ChannelName(c, "wecom"));
    if (s.dingTalkEnabled) names.push_back(ChannelName(c, "dingtalk"));
    if (s.feishuEnabled) names.push_back(ChannelName(c, "feishu"));
    if (s.discordEnabled) names.push_back(ChannelName(c, "discord"));
    if (s.telegramEnabled) names.push_back(ChannelName(c, "telegram"));
    if (s.customEnabled) names.push_back(ChannelName(c, "custom"));
    return names;
}

std::string JoinNames(const std::vector<std::string>& items, std::string_view sep) {
    std::string out;
    for (std::size_t i = 0; i < items.size(); ++i) {
        if (i > 0) out += sep;
        out += items[i];
    }
    return out;
}

void LoadSpeciesTable(Context& c) {
    c.speciesById.clear();
    c.speciesByName.clear();
    c.speciesByFamily.clear();
    std::error_code ec;
    if (c.routeSpeciesTsvPath.empty() || !std::filesystem::exists(c.routeSpeciesTsvPath, ec)) return;
    std::ifstream in(c.routeSpeciesTsvPath, std::ios::binary);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::vector<std::string> cols;
        std::size_t start = 0;
        while (start <= line.size()) {
            const auto tab = line.find('\t', start);
            if (tab == std::string::npos) {
                cols.push_back(line.substr(start));
                break;
            }
            cols.push_back(line.substr(start, tab - start));
            start = tab + 1;
        }
        // Columns: scene, kind, x, y, z, spawnerId, petId, elements, zhName, jaName, familyId
        if (cols.size() < 11) continue;
        try {
            const auto petId = static_cast<std::uint32_t>(std::stoul(cols[6]));
            const int familyId = std::stoi(cols[10]);
            if (petId == 0 || c.speciesById.contains(petId)) continue;
            SpeciesMeta meta{petId, familyId, Trim(cols[8]), Trim(cols[9])};
            if (!meta.zhName.empty()) c.speciesByName[meta.zhName].push_back(petId);
            if (!meta.jaName.empty()) c.speciesByName[meta.jaName].push_back(petId);
            if (familyId > 0) c.speciesByFamily[familyId].push_back(petId);
            c.speciesById.emplace(petId, std::move(meta));
        } catch (...) {}
    }
}

void SyncRouteFilter(Context& c, bool force = false) {
    std::error_code ec;
    std::filesystem::path cfgPath;
    if (!c.routeConfigPath.empty() && std::filesystem::exists(c.routeConfigPath, ec)) {
        cfgPath = c.routeConfigPath;
    } else if (!c.routeConfigFallbackPath.empty() && std::filesystem::exists(c.routeConfigFallbackPath, ec)) {
        cfgPath = c.routeConfigFallbackPath;
    } else {
        std::scoped_lock guard(c.lock);
        c.routeFilter = {};
        c.hasRouteMtime = false;
        return;
    }

    const auto mtime = std::filesystem::last_write_time(cfgPath, ec);
    if (!force && !ec && c.hasRouteMtime && mtime == c.lastRouteMtime) return;

    try {
        std::ifstream in(cfgPath, std::ios::binary);
        if (!in) return;
        const Json root = Json::parse(in);
        const Json& data = (root.is_object() && root.contains("data") && root["data"].is_object()) ? root["data"] : root;

        RouteFilterState next;
        next.configFound = true;
        std::set<std::string> seenDisplay;

        auto addPetId = [&](std::uint32_t pid) {
            if (pid == 0) return;
            next.allowedPetIds.insert(pid);
            if (auto it = c.speciesById.find(pid); it != c.speciesById.end()) {
                if (!it->second.zhName.empty()) {
                    next.allowedNames.insert(it->second.zhName);
                    if (seenDisplay.insert(it->second.zhName).second) next.displayNames.push_back(it->second.zhName);
                }
                if (!it->second.jaName.empty()) {
                    next.allowedNames.insert(it->second.jaName);
                    if (it->second.zhName.empty() && seenDisplay.insert(it->second.jaName).second) {
                        next.displayNames.push_back(it->second.jaName);
                    }
                }
            }
        };

        auto addName = [&](const std::string& raw) {
            const std::string name = Trim(raw);
            if (name.empty()) return;
            next.allowedNames.insert(name);
            if (auto it = c.speciesByName.find(name); it != c.speciesByName.end()) {
                for (std::uint32_t pid : it->second) addPetId(pid);
            } else if (seenDisplay.insert(name).second) {
                next.displayNames.push_back(name);
            }
        };

        bool hasExplicitList = false;
        for (const char* key : {"targets", "killTargets"}) {
            if (data.contains(key) && data[key].is_array()) {
                for (const auto& item : data[key]) {
                    if (item.is_string()) {
                        const std::string val = Trim(item.get<std::string>());
                        if (!val.empty()) {
                            hasExplicitList = true;
                            addName(val);
                        }
                    }
                }
            }
        }

        if (!hasExplicitList) {
            if (data.contains("routeFamilies") && data["routeFamilies"].is_array()) {
                for (const auto& fid : data["routeFamilies"]) {
                    if (fid.is_number_integer()) {
                        if (auto it = c.speciesByFamily.find(fid.get<int>()); it != c.speciesByFamily.end()) {
                            for (std::uint32_t pid : it->second) addPetId(pid);
                        }
                    }
                }
            }
            if (data.contains("routeFamily") && data["routeFamily"].is_number_integer()) {
                const int fid = data["routeFamily"].get<int>();
                if (fid > 0) {
                    if (auto it = c.speciesByFamily.find(fid); it != c.speciesByFamily.end()) {
                        for (std::uint32_t pid : it->second) addPetId(pid);
                    }
                }
            }
        }

        if (!ec) {
            c.lastRouteMtime = mtime;
            c.hasRouteMtime = true;
        }
        {
            std::scoped_lock guard(c.lock);
            c.routeFilter = std::move(next);
        }
    } catch (...) {}
}

bool MatchesRouteList(Context& c, std::uint32_t petId, const std::string& name) {
    std::scoped_lock guard(c.lock);
    const auto& rf = c.routeFilter;
    if (petId > 0 && rf.allowedPetIds.contains(petId)) return true;
    const std::string trimmed = Trim(name);
    if (!trimmed.empty() && rf.allowedNames.contains(trimmed)) return true;
    return false;
}

// ---------------------------------------------------------------------------
// Runtime log monitor: logs/cabbird-runtime.jsonl
// ---------------------------------------------------------------------------
void ResetStallWatchdog(Context& c, Clock::time_point now) {
    c.stallArmed = true;
    c.stallAlertSent = false;
    c.lastKillActivity = now;
}

bool IsRouteCaptureTimestampedLog(const std::string& message) {
    static constexpr std::string_view kPrefix = "RouteCapture: ";
    if (message.size() < kPrefix.size() + 9 || message.compare(0, kPrefix.size(), kPrefix) != 0) {
        return false;
    }
    const auto d = [&](std::size_t off) {
        const unsigned char ch = static_cast<unsigned char>(message[kPrefix.size() + off]);
        return ch >= '0' && ch <= '9';
    };
    return d(0) && d(1) && message[kPrefix.size() + 2] == ':' &&
           d(3) && d(4) && message[kPrefix.size() + 5] == ':' &&
           d(6) && d(7) && message[kPrefix.size() + 8] == ' ';
}

bool IsRouteCaptureStopLog(const std::string& message) {
    // "已停止" (matches both zh-CN and zh-TW, including 已自动停止 / 捕捉已停止) + English fallback.
    static constexpr const char* kStoppedZh = "\xE5\xB7\xB2\xE5\x81\x9C\xE6\xAD\xA2";
    return message.find(kStoppedZh) != std::string::npos ||
           message.find("stopped") != std::string::npos;
}

void HandleLogLine(Context& c, const Json& entry, const Settings& s) {
    if (!s.enabled || !entry.is_object()) return;
    const auto pidIt = entry.find("plugin_id");
    if (pidIt == entry.end() || !pidIt->is_string() ||
        pidIt->get_ref<const std::string&>() != "sakuya.route-capture") {
        return;
    }
    const auto messageIt = entry.find("message");
    if (messageIt == entry.end() || !messageIt->is_string()) return;
    const std::string& message = messageIt->get_ref<const std::string&>();
    if (IsRouteCaptureTimestampedLog(message)) {
        if (IsRouteCaptureStopLog(message)) {
            c.stallArmed = false;
            c.stallAlertSent = false;
        } else if (!c.stallArmed) {
            ResetStallWatchdog(c, Clock::now());
        }
    }
    // Runtime log markers emitted by RouteCapture (UTF-8 escapes for zh-CN / zh-TW + English fallback).
    static constexpr const char* kKilledZhCn = "\xE5\xB7\xB2\xE5\x87\xBB\xE6\x9D\x80\xEF\xBC\x9A";
    static constexpr const char* kKilledZhTw = "\xE5\xB7\xB2\xE6\x93\x8A\xE6\xAE\xBA\xEF\xBC\x9A";
    static constexpr const char* kSpecialZhCn = "\xE8\xAE\xB0\xE5\xBD\x95\xE7\x89\xB9\xE6\xAE\x8A\xE4\xB8\xAA\xE4\xBD\x93\xEF\xBC\x9A";
    static constexpr const char* kSpecialZhTw = "\xE8\xA8\x98\xE9\x8C\x84\xE7\x89\xB9\xE6\xAE\x8A\xE5\x80\x8B\xE9\xAB\x94\xEF\xBC\x9A";
    static constexpr const char* kFailZhCn = "\xE6\x8D\x95\xE6\x8D\x89\xE5\xA4\xB1\xE8\xB4\xA5\xEF\xBC\x9A";
    static constexpr const char* kFailZhTw = "\xE6\x8D\x95\xE6\x8D\x89\xE5\xA4\xB1\xE6\x95\x97\xEF\xBC\x9A";
    if (message.find(kKilledZhCn) != std::string::npos ||
        message.find(kKilledZhTw) != std::string::npos ||
        message.find("Killed:") != std::string::npos) {
        ResetStallWatchdog(c, Clock::now());
        return;
    }
    std::string name, detail;
    if (ExtractMarked(message, kSpecialZhCn, name, detail) ||
        ExtractMarked(message, kSpecialZhTw, name, detail) ||
        ExtractMarked(message, "Recorded special:", name, detail)) {
        if (s.notifySpecial) {
            if (s.filterByRouteList && !MatchesRouteList(c, 0, name)) return;
            std::string_view args[]{detail, name};
            EnqueueFresh(c, c.text.Format("push.found", "Found {0}{1}", args));
        }
        return;
    }
    if (ExtractMarked(message, kFailZhCn, name, detail) ||
        ExtractMarked(message, kFailZhTw, name, detail) ||
        ExtractMarked(message, "Capture failed:", name, detail)) {
        if (s.notifyFail) {
            if (s.filterByRouteList && !MatchesRouteList(c, 0, name)) return;
            if (detail.empty()) {
                std::string_view args[]{name};
                EnqueueFresh(c, c.text.Format("push.failed", "Capture failed {0}", args));
            } else {
                std::string_view args[]{name, detail};
                EnqueueFresh(c, c.text.Format("push.failed_detail", "Capture failed {0} ({1})", args));
            }
        }
    }
}

void SaveLogState(const Context& c) {
    if (c.statePath.empty()) return;
    try {
        const Json state{{"offset", c.logOffset}, {"seq", c.logSeq}, {"session", c.logSession}};
        std::ofstream out(c.statePath, std::ios::binary | std::ios::trunc);
        if (out) out << state.dump();
    } catch (...) {}
}

void LoadLogState(Context& c) {
    if (c.statePath.empty()) return;
    try {
        std::ifstream in(c.statePath, std::ios::binary);
        if (!in) return;
        const Json state = Json::parse(in);
        if (!state.is_object()) return;
        c.logOffset = state.value("offset", std::uint64_t{0});
        c.logSeq = state.value("seq", -1LL);
        c.logSession = state.value("session", std::string{});
        c.logBaseline = true;
    } catch (...) {
        c.logBaseline = false;
    }
}

void PollLog(Context& c, const Settings& s) {
    try {
        std::error_code ec;
        const auto size = std::filesystem::file_size(c.logPath, ec);
        if (ec) {
            c.logFound.store(false, std::memory_order_relaxed);
            return;
        }
        c.logFound.store(true, std::memory_order_relaxed);
        if (size < c.logOffset) {
            c.logOffset = size;
            c.logSeq = -1;
            c.logSession.clear();
            c.logPartial.clear();
        }
        if (!c.logBaseline) {
            c.logBaseline = true;
            c.logOffset = size;
            c.logSession.clear();
            c.logPartial.clear();
            SaveLogState(c);
            return;
        }
        if (size <= c.logOffset) return;
        const auto remaining = size - c.logOffset;
        const std::size_t toRead = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, 4u << 20));
        std::ifstream in(c.logPath, std::ios::binary);
        if (!in) return;
        in.seekg(static_cast<std::streamoff>(c.logOffset));
        std::string chunk(toRead, '\0');
        in.read(chunk.data(), static_cast<std::streamsize>(toRead));
        chunk.resize(static_cast<std::size_t>(in.gcount()));
        if (chunk.empty()) return;
        c.logOffset += chunk.size();
        std::string data = std::move(c.logPartial);
        c.logPartial.clear();
        data.append(chunk);
        std::size_t start = 0;
        while (start < data.size()) {
            const auto end = data.find('\n', start);
            if (end == std::string::npos) break;
            std::string line = data.substr(start, end - start);
            start = end + 1;
            if (!line.empty() && line.back() == '\r') line.pop_back();
            if (line.empty()) continue;
            try {
                const auto entry = Json::parse(line);
                std::string session;
                if (entry.contains("session_id") && entry["session_id"].is_string())
                    session = entry["session_id"].get<std::string>();
                long long seq = -1;
                if (entry.contains("sequence") && entry["sequence"].is_number())
                    seq = entry["sequence"].get<long long>();
                if (!session.empty()) {
                    if (session != c.logSession) {
                        c.logSession = session;
                        c.logSeq = -1;
                    }
                } else if (seq >= 0 && seq < c.logSeq) {
                    c.logSeq = -1;
                }
                if (seq >= 0) {
                    if (seq <= c.logSeq) continue;
                    c.logSeq = seq;
                }
                HandleLogLine(c, entry, s);
            } catch (...) {}
        }
        if (start < data.size()) {
            std::string tail = data.substr(start);
            if (tail.size() > 65536) tail.clear();
            c.logPartial = std::move(tail);
        }
    } catch (...) {}
}

// ---------------------------------------------------------------------------
// Read-only game monitor (bestiary counts + nearby monster names / special types)
// ---------------------------------------------------------------------------
void ScanEntities(native::Runtime& r, Context& c, Clock::time_point now) {
    try {
        auto* list = r.Invoke(r.Method(native::kCaptureEntities, "GetAllMonsters",
            "System.Collections.Generic.List<Lens.Gameplay.Modules.BigWorld.EntityHandle>", {}, true));
        if (!list) return;
        auto* cls = r.Api().v1.il2cpp_object_get_class(list);
        const int count = r.Value<int>(r.Invoke(r.Method(cls, "get_Count", "System.Int32"), list));
        if (count <= 0) return;
        const std::size_t total = static_cast<std::size_t>(count);
        if (c.entityCursor >= total) c.entityCursor = 0;
        const std::size_t batch = std::min<std::size_t>(total, 180);
        for (std::size_t step = 0; step < batch; ++step) {
            int index = static_cast<int>((c.entityCursor + step) % total);
            try {
                auto* handle = r.Invoke(r.Method(cls, "get_Item", native::kCaptureHandle, {"System.Int32"}), list,
                    {&index});
                if (!handle) continue;
                const auto creature = native::ReadCaptureCreature(r, handle);
                if (!creature || creature->petId <= 0) continue;
                auto& info = c.pets[static_cast<std::uint32_t>(creature->petId)];
                if (!creature->name.empty()) {
                    info.name = creature->name;
                    info.nameSeen = now;
                }
                if (creature->specialType > 0 && creature->uuid != 0) {
                    const auto key = std::make_pair(static_cast<std::uint32_t>(creature->petId), creature->uuid);
                    auto& sighting = c.specials[key];
                    sighting.petId = static_cast<std::uint32_t>(creature->petId);
                    if (!sighting.consumed) sighting.type = creature->specialType;
                    sighting.seen = now;
                }
            } catch (...) {}
        }
        c.entityCursor = (c.entityCursor + batch) % total;
        if (c.pets.size() > 3000) {
            const auto cutoff = std::chrono::seconds(900);
            for (auto it = c.pets.begin(); it != c.pets.end();) {
                if (now - it->second.nameSeen > cutoff) it = c.pets.erase(it);
                else ++it;
            }
        }
        if (c.specials.size() > 3000) {
            const auto cutoff = std::chrono::seconds(900);
            for (auto it = c.specials.begin(); it != c.specials.end();) {
                if (now - it->second.seen > cutoff) it = c.specials.erase(it);
                else ++it;
            }
        }
    } catch (...) {}
}

void ReadDex(native::Runtime& r, Context& c, const Settings& s, Clock::time_point now) {
    xlua::Values v(r);
    auto* store = v.GetGlobal("L_CatalogStore");
    if (!store) throw std::runtime_error("L_CatalogStore is unavailable");
    auto* data = v.Get(store, "data");
    if (!data) data = v.Get(store, "m_data");
    if (!data && v.IsFunction(v.Get(store, "getData"))) {
        auto values = v.CallMethod(store, "getData");
        if (!values.empty()) data = values.front();
    }
    if (!data) throw std::runtime_error("L_CatalogStore data is unavailable");
    auto* map = v.Get(data, "petCatalog");
    if (!map) throw std::runtime_error("petCatalog is unavailable");

    std::unordered_map<std::uint32_t, int> next;
    for (auto* key : v.Keys(map)) {
        try {
            std::uint64_t pet = 0;
            try {
                pet = v.Integer(key);
            } catch (...) {
                const auto text = v.Text(key, "");
                if (text.empty()) continue;
                pet = std::stoull(text);
            }
            if (pet == 0 || pet > 0x7fffffffULL) continue;
            auto* entry = v.Get(map, key);
            if (!entry) continue;
            if (v.IsTable(entry)) {
                auto* count = v.Get(entry, "obtainCount");
                if (!count) count = v.Get(entry, "obtain_count");
                if (!count) continue;
                entry = count;
            }
            const auto count = v.Integer(entry);
            if (count <= 0x7fffffffULL) next[static_cast<std::uint32_t>(pet)] = static_cast<int>(count);
        } catch (...) {}
    }
    if (next.empty()) throw std::runtime_error("petCatalog is empty");

    if (!c.dexBaseline) {
        c.dex = std::move(next);
        c.dexBaseline = true;
        return;
    }
    for (const auto& [pet, count] : next) {
        const auto found = c.dex.find(pet);
        const int previous = found == c.dex.end() ? 0 : found->second;
        if (count <= previous) continue;
        if (c.stallArmed) ResetStallWatchdog(c, now);
        if (!s.enabled || !s.notifyCapture) continue;
        std::string name = "#" + std::to_string(pet);
        std::string kind;
        auto pit = c.pets.find(pet);
        if (pit != c.pets.end() && !pit->second.name.empty() && now - pit->second.nameSeen < std::chrono::seconds(900))
            name = pit->second.name;
        SpecialSighting* chosen = nullptr;
        for (auto& [key, sighting] : c.specials) {
            if (sighting.petId != pet || sighting.consumed) continue;
            if (now - sighting.seen > std::chrono::seconds(120)) continue;
            if (!chosen || sighting.seen > chosen->seen) chosen = &sighting;
        }
        if (chosen) {
            kind = SpecialLabel(c, chosen->type);
            if (kind.empty()) {
                const auto idText = std::to_string(chosen->type);
                std::string_view args[]{idText};
                kind = c.text.Format("rarity.unknown", "Special({0}) ", args);
            }
            chosen->consumed = true;
        }
        if (kind.empty()) continue;
        if (s.filterByRouteList && !MatchesRouteList(c, pet, name)) continue;
        std::string_view args[]{kind, name};
        EnqueueFresh(c, c.text.Format("push.caught", "Caught {0}{1}", args));
    }
    c.dex.swap(next);
}

CabbirdStatusV1 CABBIRD_CALL Tick(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!api || api->struct_size < sizeof(*api) || api->api_version != 2)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
        Settings s;
        { std::scoped_lock guard(c.lock); s = c.settings; }
        const auto now = Clock::now();
        native::Runtime r(*api, &c.cache);
        ++c.pollTick;
        ScanEntities(r, c, now);
        if (!c.dexBaseline || (c.pollTick % 2) == 0) ReadDex(r, c, s, now);
        {
            std::scoped_lock guard(c.lock);
            c.monitorError.clear();
        }
        return Ok();
    } catch (const std::exception& error) {
        {
            std::scoped_lock guard(c.lock);
            c.monitorError = error.what();
        }
        return Status(CABBIRD_STATUS_V1_UNAVAILABLE);
    } catch (...) {
        {
            std::scoped_lock guard(c.lock);
            c.monitorError = c.text.Text("error.dex_read", "Failed to read bestiary");
        }
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

// ---------------------------------------------------------------------------
// Multi-platform background sender thread
// ---------------------------------------------------------------------------
void RecordHistory(Context& c, const std::string& stamp, bool ok, const std::string& summary,
                   const std::string& errorText) {
    std::scoped_lock guard(c.lock);
    if (ok) {
        c.lastSuccess = stamp + " " + summary;
        if (errorText.empty()) c.lastError.clear();
        else c.lastError = errorText;
    } else {
        c.lastError = errorText;
    }
    c.history.push_front(HistoryEntry{stamp, ok, ok ? summary : errorText});
    while (c.history.size() > 8) c.history.pop_back();
}

bool SendOneChannel(Context& c, const Settings& s, const std::string& ch, const std::string& title,
                    const std::string& body, std::string& labelOut, std::string& error) {
    labelOut = ChannelName(c, ch);
    if (ch == "smtp") {
        const std::string sender = Trim(s.sender);
        const std::string auth = Trim(s.authCode);
        const std::string recipient = Trim(s.recipient);
        if (sender.empty() || auth.empty()) {
            error = c.text.Text("error.smtp_missing", "Sender or authorization code is empty");
            return false;
        }
        capture_notify::smtp::Mail mail;
        mail.host = Trim(s.smtpHost).empty() ? "smtp.qq.com" : Trim(s.smtpHost);
        mail.port = static_cast<std::uint16_t>(s.smtpPort >= 1 && s.smtpPort <= 65535 ? s.smtpPort : 465);
        mail.user = sender;
        mail.password = auth;
        mail.from = sender;
        mail.to = recipient.empty() ? sender : recipient;
        mail.subject = title;
        mail.body = body;
        return capture_notify::smtp::SendMail(mail, error, &c.smtpCancel);
    }
    if (ch == "serverchan") {
        const std::string key = Trim(s.serverChanKey);
        if (key.empty()) {
            error = c.text.Text("error.key_missing", "SendKey is empty");
            return false;
        }
        return capture_notify::http::SendServerChan(key, title, body, error, &c.httpCancel);
    }
    if (ch == "pushplus") {
        const std::string token = Trim(s.pushPlusToken);
        if (token.empty()) {
            error = c.text.Text("error.token_missing", "Token is empty");
            return false;
        }
        return capture_notify::http::SendPushPlus(token, Trim(s.pushPlusTopic), title, body, error,
            "https://www.pushplus.plus/send", &c.httpCancel);
    }
    if (ch == "bark") {
        const std::string url = Trim(s.barkUrl);
        if (url.empty()) {
            error = c.text.Text("error.bark_missing", "Bark URL or device key is empty");
            return false;
        }
        return capture_notify::http::SendBark(url, Trim(s.barkGroup), Trim(s.barkSound), title, body, error, &c.httpCancel);
    }
    if (ch == "wecom") {
        const std::string url = Trim(s.weComWebhook);
        if (url.empty()) {
            error = c.text.Text("error.webhook_missing", "Webhook URL is empty");
            return false;
        }
        return capture_notify::http::SendWeCom(url, title, body, error, &c.httpCancel);
    }
    if (ch == "dingtalk") {
        const std::string url = Trim(s.dingTalkWebhook);
        if (url.empty()) {
            error = c.text.Text("error.webhook_missing", "Webhook URL is empty");
            return false;
        }
        return capture_notify::http::SendDingTalk(url, title, body, error, &c.httpCancel);
    }
    if (ch == "feishu") {
        const std::string url = Trim(s.feishuWebhook);
        if (url.empty()) {
            error = c.text.Text("error.webhook_missing", "Webhook URL is empty");
            return false;
        }
        return capture_notify::http::SendFeishu(url, title, body, error, &c.httpCancel);
    }
    if (ch == "discord") {
        const std::string url = Trim(s.discordWebhook);
        if (url.empty()) {
            error = c.text.Text("error.webhook_missing", "Webhook URL is empty");
            return false;
        }
        return capture_notify::http::SendDiscord(url, title, body, error, &c.httpCancel);
    }
    if (ch == "telegram") {
        const std::string token = Trim(s.telegramToken);
        const std::string chat = Trim(s.telegramChatId);
        if (token.empty() || chat.empty()) {
            error = c.text.Text("error.tg_missing", "Bot token or Chat ID is empty");
            return false;
        }
        return capture_notify::http::SendTelegram(Trim(s.telegramApi), token, chat, title, body, error, &c.httpCancel);
    }
    if (ch == "custom") {
        const std::string url = Trim(s.customWebhook);
        if (url.empty()) {
            error = c.text.Text("error.webhook_missing", "Webhook URL is empty");
            return false;
        }
        return capture_notify::http::SendCustomWebhook(url, title, body, error, &c.httpCancel);
    }
    error = "Unknown channel";
    return false;
}

void EnqueueOne(Context& c, Outgoing item) {
    std::size_t dropped = 0;
    {
        std::scoped_lock guard(c.queueLock);
        while (c.queue.size() >= Context::kMaxQueueSize) {
            c.queue.pop_front();
            ++dropped;
        }
        c.queue.push_back(std::move(item));
    }
    if (dropped > 0) {
        Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
            "CaptureNotify: send queue full, dropped " + std::to_string(dropped) + " oldest message(s)");
    }
    c.queueCv.notify_one();
}

void WorkerLoop(Context* ctx) {
    auto& c = *ctx;
    while (true) {
        std::deque<Outgoing> batch;
        {
            std::unique_lock lock(c.queueLock);
            c.queueCv.wait(lock, [&c] { return c.stopWorker.load(std::memory_order_acquire) || !c.queue.empty(); });
            if (c.stopWorker.load(std::memory_order_acquire) && c.queue.empty()) return;
            const bool immediate = !c.queue.empty() && c.queue.front().test;
            if (!immediate) {
                c.queueCv.wait_for(lock, std::chrono::milliseconds(800),
                                   [&c] { return c.stopWorker.load(std::memory_order_acquire); });
            }
            batch.swap(c.queue);
        }
        if (c.stopWorker.load(std::memory_order_acquire)) return;
        if (batch.empty()) continue;

        Settings s;
        { std::scoped_lock guard(c.lock); s = c.settings; }

        std::vector<Outgoing> singleTests;
        std::vector<std::string> broadcastLines;
        std::optional<Settings> broadcastTestSettings;
        bool broadcastHasTest = false;
        for (auto& item : batch) {
            if (!item.targetChannel.empty()) {
                singleTests.push_back(std::move(item));
            } else {
                if (item.test) {
                    broadcastHasTest = true;
                    if (item.settingsSnapshot) broadcastTestSettings = std::move(item.settingsSnapshot);
                }
                broadcastLines.push_back(std::move(item.text));
            }
        }

        const std::string stamp = ClockText();
        const std::string sep = c.text.Text("common.sep", ", ");

        for (const auto& testItem : singleTests) {
            if (c.stopWorker.load(std::memory_order_acquire)) return;
            const Settings& testSettings = testItem.settingsSnapshot ? *testItem.settingsSnapshot : s;
            std::string label, err;
            const std::string title = c.text.Text("push.test_title", "Capture Notify Test");
            const std::string body = "[" + stamp + "] " + testItem.text;
            if (SendOneChannel(c, testSettings, testItem.targetChannel, title, body, label, err)) {
                std::string_view args[]{label};
                const auto msg = c.text.Format("status.test_ok", "Test sent: {0}", args);
                RecordHistory(c, stamp, true, msg, {});
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "CaptureNotify: " + msg);
            } else if (!c.stopWorker.load(std::memory_order_acquire)) {
                std::string_view args[]{label, err};
                const auto msg = c.text.Format("status.test_fail", "Test failed ({0}): {1}", args);
                RecordHistory(c, stamp, false, {}, msg);
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "CaptureNotify: " + msg);
            }
        }

        if (broadcastLines.empty()) continue;
        const Settings& broadcastSettings = broadcastTestSettings ? *broadcastTestSettings : s;
        if (!broadcastSettings.enabled && !broadcastHasTest) continue;

        std::vector<std::string> channels;
        if (broadcastSettings.smtpEnabled) channels.push_back("smtp");
        if (broadcastSettings.serverChanEnabled) channels.push_back("serverchan");
        if (broadcastSettings.pushPlusEnabled) channels.push_back("pushplus");
        if (broadcastSettings.barkEnabled) channels.push_back("bark");
        if (broadcastSettings.weComEnabled) channels.push_back("wecom");
        if (broadcastSettings.dingTalkEnabled) channels.push_back("dingtalk");
        if (broadcastSettings.feishuEnabled) channels.push_back("feishu");
        if (broadcastSettings.discordEnabled) channels.push_back("discord");
        if (broadcastSettings.telegramEnabled) channels.push_back("telegram");
        if (broadcastSettings.customEnabled) channels.push_back("custom");

        if (channels.empty()) {
            const auto msg = c.text.Text("error.no_channel", "No push channel is enabled");
            RecordHistory(c, stamp, false, {}, msg);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "CaptureNotify: " + msg);
            continue;
        }

        std::string body;
        for (const auto& line : broadcastLines) body += "[" + stamp + "] " + line + "\n";
        std::string title;
        if (broadcastHasTest && broadcastLines.size() == 1) {
            title = c.text.Text("push.test_title", "Capture Notify Test");
        } else if (broadcastLines.size() == 1) {
            title = broadcastLines.front();
        } else {
            const auto countText = std::to_string(broadcastLines.size());
            std::string_view args[]{broadcastLines.back(), countText};
            title = c.text.Format("push.multi_title", "{0} ({1} items)", args);
        }

        std::vector<std::string> okChannels;
        std::vector<std::string> failDetails;
        for (const auto& ch : channels) {
            if (c.stopWorker.load(std::memory_order_acquire)) return;
            std::string label, err;
            if (SendOneChannel(c, broadcastSettings, ch, title, body, label, err)) {
                okChannels.push_back(label);
            } else {
                if (c.stopWorker.load(std::memory_order_acquire)) return;
                failDetails.push_back(label + "(" + err + ")");
            }
        }

        if (!okChannels.empty()) {
            const auto lineCount = std::to_string(broadcastLines.size());
            const auto okList = JoinNames(okChannels, sep);
            const auto okCount = std::to_string(okChannels.size());
            const auto totalCount = std::to_string(channels.size());
            std::string_view args[]{lineCount, okList, okCount, totalCount};
            const auto summary = c.text.Format("status.sent_summary", "Sent {0} -> {1} ({2}/{3})", args);
            std::string partialErr;
            if (!failDetails.empty()) {
                const auto fails = JoinNames(failDetails, "; ");
                std::string_view fargs[]{fails};
                partialErr = c.text.Format("status.partial_fail", "Partial failure: {0}", fargs);
            }
            RecordHistory(c, stamp, true, summary, partialErr);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_INFO, "CaptureNotify: " + summary);
            if (!partialErr.empty()) Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "CaptureNotify: " + partialErr);
        } else {
            const auto fails = JoinNames(failDetails, "; ");
            std::string_view fargs[]{fails};
            const auto allErr = c.text.Format("status.all_fail", "All channels failed: {0}", fargs);
            RecordHistory(c, stamp, false, {}, allErr);
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, "CaptureNotify: " + allErr);
        }
    }
}

void StopWorker(Context& c) {
    {
        std::scoped_lock guard(c.queueLock);
        c.stopWorker.store(true, std::memory_order_release);
    }
    c.smtpCancel.Cancel();
    c.httpCancel.Cancel();
    c.queueCv.notify_all();
    if (c.worker.joinable()) c.worker.join();
    {
        std::scoped_lock guard(c.queueLock);
        c.stopWorker.store(false, std::memory_order_release);
        c.queue.clear();
    }
    c.smtpCancel.Reset();
    c.httpCancel.Reset();
}

// ---------------------------------------------------------------------------
// UI Helpers
// ---------------------------------------------------------------------------
#define CABBIRD_HAS_UI(uiPtr, field) \
    ((uiPtr) != nullptr && \
     (uiPtr)->struct_size >= offsetof(CabbirdUiServiceV1, field) + sizeof((uiPtr)->field) && \
     (uiPtr)->field != nullptr)

void TextWrapped(const CabbirdUiServiceV1* ui, std::string_view text) {
    if (CABBIRD_HAS_UI(ui, text_wrapped)) {
        ui->text_wrapped(ui->user, StringView(text));
    } else {
        ui->text(ui->user, StringView(text));
    }
}

void NextFullWidth(const CabbirdUiServiceV1* ui) {
    if (CABBIRD_HAS_UI(ui, set_next_item_width)) {
        ui->set_next_item_width(ui->user, -1.0f);
    }
}

void Indent(const CabbirdUiServiceV1* ui, float x) {
    if (CABBIRD_HAS_UI(ui, set_cursor_pos_x)) {
        ui->set_cursor_pos_x(ui->user, x);
    }
}

void SameLine(const CabbirdUiServiceV1* ui, float spacing = 8.0f) {
    if (CABBIRD_HAS_UI(ui, same_line)) {
        ui->same_line(ui->user, 0.0f, spacing);
    }
}

void LinkIfSupported(const CabbirdUiServiceV1* ui, std::string_view label, std::string_view url) {
    if (CABBIRD_HAS_UI(ui, text_link)) {
        ui->text_link(ui->user, StringView(label), StringView(url));
    }
}

bool HasUiTable(const CabbirdUiServiceV1* ui) noexcept {
    return CABBIRD_HAS_UI(ui, begin_table) && CABBIRD_HAS_UI(ui, table_next_row) &&
           CABBIRD_HAS_UI(ui, table_next_column) && CABBIRD_HAS_UI(ui, end_table);
}

bool ChannelHeader(const Context& c, const char* id, const std::string& title, bool enabled, bool open) {
    const auto badge = enabled ? c.text.Text("channel.state.on", "[ON]") : c.text.Text("channel.state.off", "[OFF]");
    std::string label = badge + " " + title + (open ? "   -###ch-" : "   +###ch-") + id;
    if (CABBIRD_HAS_UI(c.ui, button_selected)) {
        if (c.ui->button_selected(c.ui->user, StringView(label), -1.0f, 0.0f, enabled ? 1 : 0, 1)) open = !open;
    } else {
        if (c.ui->button(c.ui->user, StringView(label), -1.0f, 0.0f)) open = !open;
    }
    return open;
}

template <std::size_t N>
void FillBuffer(std::array<char, N>& buf, const std::string& val) {
    buf.fill('\0');
    std::memcpy(buf.data(), val.c_str(), std::min(val.size(), N - 1));
}

template <std::size_t N>
void LabeledInput(const CabbirdUiServiceV1* ui, const std::string& caption, const char* id,
                  std::array<char, N>& buf, std::string& out, uint32_t flags = CABBIRD_UI_TEXT_INPUT_V1_NONE) {
    Indent(ui, 18.0f);
    ui->text(ui->user, StringView(caption));
    Indent(ui, 18.0f);
    NextFullWidth(ui);
    if (ui->input_text(ui->user, StringView(id), buf.data(), buf.size(), flags)) {
        out = buf.data();
    }
}

void SyncSettingsNow(Context& c, const Settings& s) {
    if (!Valid(s)) return;
    std::scoped_lock guard(c.lock);
    if (!(c.settings == s)) {
        c.settings = s;
        if (!c.config.Queue(Json(c.settings))) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_ERROR, c.text.Text("log.save_failed", "CaptureNotify: failed to save settings"));
        }
    }
}

void QueueSingleTest(Context& c, const Settings& s, const char* channelId) {
    SyncSettingsNow(c, s);
    const auto name = ChannelName(c, channelId);
    std::string_view args[]{name};
    const auto body = c.text.Format("push.test_single_body", "Test notification from Capture Notify ({0})", args);
    EnqueueOne(c, Outgoing{body, true, channelId, s});
}

// ---------------------------------------------------------------------------
// Host callbacks
// ---------------------------------------------------------------------------
void CABBIRD_CALL Update(void* raw, double) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        if (!c.running.load()) return;
        const auto now = Clock::now();
        Settings s;
        { std::scoped_lock guard(c.lock); s = c.settings; }
        if (now >= c.nextRouteSync) {
            c.nextRouteSync = now + std::chrono::milliseconds(2000);
            SyncRouteFilter(c);
        }
        if (now >= c.nextLogPoll) {
            c.nextLogPoll = now + std::chrono::milliseconds(500);
            const auto oldOffset = c.logOffset;
            const auto oldSeq = c.logSeq;
            const auto oldSession = c.logSession;
            PollLog(c, s);
            if (c.logOffset != oldOffset || c.logSeq != oldSeq || c.logSession != oldSession) SaveLogState(c);
        }
        if (s.enabled && c.il2cpp && now >= c.nextMonitor) {
            c.nextMonitor = now + std::chrono::milliseconds(1500);
            try {
                static_cast<void>(c.il2cpp->with_runtime_v2(c.il2cpp->user, Tick, &c));
            } catch (...) {}
        }
        if (!s.enabled) c.dexBaseline = false;
        if (s.enabled && s.notifyStall) {
            if (c.stallArmed && !c.stallAlertSent && (now - c.lastKillActivity >= Context::kStallTimeout)) {
                c.stallAlertSent = true;
                EnqueueFresh(c, c.text.Text("push.stall", "Auto-capture may be stalled; please check your game"));
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    c.text.Text("log.stall_triggered",
                        "CaptureNotify: no kills for 30 minutes while RouteCapture is active; stall alert sent"));
            }
        } else {
            c.stallArmed = false;
            c.stallAlertSent = false;
        }
        if (!c.fresh.empty()) {
            std::size_t dropped = 0;
            {
                std::scoped_lock guard(c.queueLock);
                for (auto& item : c.fresh) {
                    while (c.queue.size() >= Context::kMaxQueueSize) {
                        c.queue.pop_front();
                        ++dropped;
                    }
                    c.queue.push_back(std::move(item));
                }
            }
            c.fresh.clear();
            if (dropped > 0) {
                Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING,
                    "CaptureNotify: send queue full, dropped " + std::to_string(dropped) + " oldest message(s)");
            }
            c.queueCv.notify_one();
        }
    } catch (...) {}
}

void DrawOverviewTab(Context& c, Settings& s, const std::vector<std::string>& enabledNames,
                     const std::string& lastSuccess, const std::string& lastError,
                     const std::string& monitorError, const std::deque<HistoryEntry>& history,
                     const RouteFilterState& routeFilter) {
    const auto* ui = c.ui;
    const auto sep = c.text.Text("common.sep", ", ");

    // 1. Master switch first, then recommended route-list rarity filter
    int enabled = s.enabled;
    const auto enabledLabel = c.text.Text("settings.enabled", "Enable Capture Notify") + "###cn-enabled";
    if (ui->checkbox(ui->user, StringView(enabledLabel), &enabled)) s.enabled = enabled;

    int vf = s.filterByRouteList;
    const auto filterLabel = c.text.Text("settings.filter_route", "Filter rare by Route Capture target/kill list (Recommended)") + "###cn-filter-route";
    if (ui->checkbox(ui->user, StringView(filterLabel), &vf)) s.filterByRouteList = vf;
    if (s.filterByRouteList) {
        Indent(ui, 18.0f);
        if (!routeFilter.configFound) {
            TextWrapped(ui, c.text.Text("filter.no_config", "Route Capture config not found"));
        } else if (routeFilter.displayNames.empty()) {
            TextWrapped(ui, c.text.Text("filter.empty", "Synced list is empty (0 species); select targets in Route Capture"));
        } else {
            const auto cnt = std::to_string(routeFilter.displayNames.size());
            const auto names = JoinNames(routeFilter.displayNames, sep);
            std::string_view args[]{cnt, names};
            TextWrapped(ui, c.text.Format("filter.synced", "Synced targets ({0}): {1}", args));
        }
    }

    ui->separator(ui->user);

    // 2. Concise status summary table
    if (HasUiTable(ui) && ui->begin_table(ui->user, StringView("##cn-summary"), 2,
            CABBIRD_UI_TABLE_V1_SIZING_STRETCH_PROP, 0.0f, 0.0f)) {
        auto row = [&](const std::string& k, const std::string& v) {
            ui->table_next_row(ui->user);
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView(k));
            ui->table_next_column(ui->user);
            ui->text(ui->user, StringView(v));
        };
        std::string chSummary;
        if (enabledNames.empty()) {
            chSummary = c.text.Text("status.channels_none", "0 (configure in Channels tab)");
        } else {
            const auto cnt = std::to_string(enabledNames.size());
            const auto names = JoinNames(enabledNames, sep);
            std::string_view args[]{cnt, names};
            chSummary = c.text.Format("status.channels_some", "{0}: {1}", args);
        }
        row(c.text.Text("status.channels", "Active channels"), chSummary);
        if (!c.logFound.load(std::memory_order_relaxed)) {
            row(c.text.Text("status.log", "Runtime log"), c.text.Text("status.log_missing", "Log file not found"));
        }
        if (s.enabled && !monitorError.empty()) {
            row(c.text.Text("status.monitor", "Bestiary monitor"), monitorError);
        }
        ui->end_table(ui->user);
    }

    ui->separator(ui->user);
    const auto evHeader = c.text.Text("settings.events", "Push events");
    ui->text(ui->user, StringView(evHeader));
    int v1 = s.notifySpecial;
    const auto evSpecial = c.text.Text("settings.notify_special", "Special sighted (Color / Flash / Star)") + "###cn-ev-special";
    if (ui->checkbox(ui->user, StringView(evSpecial), &v1)) s.notifySpecial = v1;
    int v2 = s.notifyCapture;
    const auto evCapture = c.text.Text("settings.notify_capture", "Special captured (ordinary captures ignored)") + "###cn-ev-capture";
    if (ui->checkbox(ui->user, StringView(evCapture), &v2)) s.notifyCapture = v2;
    int vStall = s.notifyStall;
    const auto evStall = c.text.Text("settings.notify_stall", "Stall alert (recommended)") + "###cn-ev-stall";
    if (ui->checkbox(ui->user, StringView(evStall), &vStall)) s.notifyStall = vStall;
    int v3 = s.notifyFail;
    const auto evFail = c.text.Text("settings.notify_fail", "Capture failed") + "###cn-ev-fail";
    if (ui->checkbox(ui->user, StringView(evFail), &v3)) s.notifyFail = v3;

    ui->separator(ui->user);
    const auto testAllLabel = c.text.Text("button.test_all", "Test all enabled channels") + "###cn-test-all";
    if (ui->button_enabled(ui->user, StringView(testAllLabel), -1.0f, 0.0f, enabledNames.empty() ? 0 : 1)) {
        SyncSettingsNow(c, s);
        const auto testBody = c.text.Text("push.test_all_body", "Test notification from Capture Notify");
        EnqueueOne(c, Outgoing{testBody, true, {}, s});
    }

    if (!lastSuccess.empty() || !lastError.empty()) {
        ui->separator(ui->user);
        if (!lastSuccess.empty()) {
            std::string_view args[]{lastSuccess};
            TextWrapped(ui, c.text.Format("status.last_ok", "Last sent: {0}", args));
        }
        if (!lastError.empty()) {
            std::string_view args[]{lastError};
            TextWrapped(ui, c.text.Format("status.last_err", "Last error: {0}", args));
        }
    }

    if (!history.empty()) {
        ui->separator(ui->user);
        const auto histHeader = c.text.Text("status.history_recent", "Recent pushes");
        ui->text(ui->user, StringView(histHeader));
        const auto okTag = c.text.Text("history.ok", "[OK]");
        const auto failTag = c.text.Text("history.fail", "[FAIL]");
        std::size_t shown = 0;
        for (const auto& item : history) {
            if (shown++ >= 5) break;
            TextWrapped(ui, "[" + item.stamp + "] " + (item.ok ? okTag : failTag) + " " + item.summary);
        }
    }
}

void DrawChannelsTab(Context& c, Settings& s, const std::vector<std::string>& enabledNames) {
    const auto* ui = c.ui;
    const auto sep = c.text.Text("common.sep", ", ");
    if (enabledNames.empty()) {
        TextWrapped(ui, c.text.Text("channels.none_hint", "Enable one or more channels below"));
    } else {
        const auto names = JoinNames(enabledNames, sep);
        std::string_view args[]{names};
        TextWrapped(ui, c.text.Format("channels.active_list", "Enabled: {0}", args));
    }
    ui->separator(ui->user);

    // 1. SMTP Mail
    c.expanded[0] = ChannelHeader(c, "smtp", c.text.Text("channel.smtp.title", "SMTP Mail (QQ / 163 / Gmail)"), s.smtpEnabled != 0, c.expanded[0]);
    if (c.expanded[0]) {
        Indent(ui, 18.0f);
        int en = s.smtpEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-smtp-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.smtpEnabled = en;
        Indent(ui, 18.0f);
        const auto preQq = c.text.Text("preset.qq", "QQ Mail") + "###pre-qq";
        if (ui->button(ui->user, StringView(preQq), 0.0f, 0.0f)) {
            s.smtpHost = "smtp.qq.com"; s.smtpPort = 465; FillBuffer(c.bufSmtpHost, s.smtpHost);
        }
        SameLine(ui);
        const auto pre163 = c.text.Text("preset.163", "163 Mail") + "###pre-163";
        if (ui->button(ui->user, StringView(pre163), 0.0f, 0.0f)) {
            s.smtpHost = "smtp.163.com"; s.smtpPort = 465; FillBuffer(c.bufSmtpHost, s.smtpHost);
        }
        SameLine(ui);
        const auto preGmail = c.text.Text("preset.gmail", "Gmail") + "###pre-gmail";
        if (ui->button(ui->user, StringView(preGmail), 0.0f, 0.0f)) {
            s.smtpHost = "smtp.gmail.com"; s.smtpPort = 465; FillBuffer(c.bufSmtpHost, s.smtpHost);
        }
        LabeledInput(ui, c.text.Text("field.smtp_host", "SMTP host (default smtp.qq.com)"), "###in-smtp-host", c.bufSmtpHost, s.smtpHost);
        Indent(ui, 18.0f);
        const auto portLbl = c.text.Text("field.smtp_port", "SSL port (default 465)");
        ui->text(ui->user, StringView(portLbl));
        Indent(ui, 18.0f);
        NextFullWidth(ui);
        std::uint32_t port = s.smtpPort;
        if (CABBIRD_HAS_UI(ui, input_uint32) && ui->input_uint32(ui->user, StringView("###in-smtp-port"), &port, 1, 10)) {
            if (port >= 1 && port <= 65535) s.smtpPort = port;
        }
        LabeledInput(ui, c.text.Text("field.smtp_sender", "Sender email"), "###in-smtp-sender", c.bufSender, s.sender);
        LabeledInput(ui, c.text.Text("field.smtp_auth", "SMTP authorization code"), "###in-smtp-auth", c.bufAuth, s.authCode, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        LabeledInput(ui, c.text.Text("field.smtp_recipient", "Recipient email (blank = self)"), "###in-smtp-rcpt", c.bufRecipient, s.recipient);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-smtp";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "smtp");
    }

    // 2. ServerChan
    c.expanded[1] = ChannelHeader(c, "sc", c.text.Text("channel.serverchan.title", "ServerChan (WeChat)"), s.serverChanEnabled != 0, c.expanded[1]);
    if (c.expanded[1]) {
        Indent(ui, 18.0f);
        int en = s.serverChanEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-sc-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.serverChanEnabled = en;
        Indent(ui, 18.0f);
        LinkIfSupported(ui, c.text.Text("link.serverchan", "Get SendKey on ServerChan"), "https://sct.ftqq.com/");
        LabeledInput(ui, c.text.Text("field.serverchan_key", "SendKey (SCT / sctp) or full URL"), "###in-sc-key", c.bufServerChanKey, s.serverChanKey, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-sc";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "serverchan");
    }

    // 3. PushPlus
    c.expanded[2] = ChannelHeader(c, "pp", c.text.Text("channel.pushplus.title", "PushPlus (WeChat)"), s.pushPlusEnabled != 0, c.expanded[2]);
    if (c.expanded[2]) {
        Indent(ui, 18.0f);
        int en = s.pushPlusEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-pp-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.pushPlusEnabled = en;
        Indent(ui, 18.0f);
        LinkIfSupported(ui, c.text.Text("link.pushplus", "Get Token on PushPlus"), "https://www.pushplus.plus/");
        LabeledInput(ui, c.text.Text("field.pushplus_token", "Token"), "###in-pp-token", c.bufPushPlusToken, s.pushPlusToken, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        LabeledInput(ui, c.text.Text("field.pushplus_topic", "Topic (optional, blank for personal)"), "###in-pp-topic", c.bufPushPlusTopic, s.pushPlusTopic);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-pp";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "pushplus");
    }

    // 4. Bark
    c.expanded[3] = ChannelHeader(c, "bark", c.text.Text("channel.bark.title", "Bark (iOS)"), s.barkEnabled != 0, c.expanded[3]);
    if (c.expanded[3]) {
        Indent(ui, 18.0f);
        int en = s.barkEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-bark-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.barkEnabled = en;
        LabeledInput(ui, c.text.Text("field.bark_url", "Device Key or full Bark URL"), "###in-bark-url", c.bufBarkUrl, s.barkUrl, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        LabeledInput(ui, c.text.Text("field.bark_group", "Group (optional)"), "###in-bark-group", c.bufBarkGroup, s.barkGroup);
        LabeledInput(ui, c.text.Text("field.bark_sound", "Sound (optional, e.g. minuet)"), "###in-bark-sound", c.bufBarkSound, s.barkSound);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-bark";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "bark");
    }

    // 5. WeCom
    c.expanded[4] = ChannelHeader(c, "wecom", c.text.Text("channel.wecom.title", "WeCom Bot Webhook"), s.weComEnabled != 0, c.expanded[4]);
    if (c.expanded[4]) {
        Indent(ui, 18.0f);
        int en = s.weComEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-wecom-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.weComEnabled = en;
        LabeledInput(ui, c.text.Text("field.webhook_url", "Webhook URL"), "###in-wecom-url", c.bufWeCom, s.weComWebhook, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-wecom";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "wecom");
    }

    // 6. DingTalk
    c.expanded[5] = ChannelHeader(c, "ding", c.text.Text("channel.dingtalk.title", "DingTalk Bot Webhook"), s.dingTalkEnabled != 0, c.expanded[5]);
    if (c.expanded[5]) {
        Indent(ui, 18.0f);
        int en = s.dingTalkEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-ding-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.dingTalkEnabled = en;
        Indent(ui, 18.0f);
        TextWrapped(ui, c.text.Text("hint.keyword", "If keyword security is enabled, add keywords matching found/caught/test titles"));
        LabeledInput(ui, c.text.Text("field.webhook_url", "Webhook URL"), "###in-ding-url", c.bufDingTalk, s.dingTalkWebhook, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-ding";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "dingtalk");
    }

    // 7. Feishu
    c.expanded[6] = ChannelHeader(c, "feishu", c.text.Text("channel.feishu.title", "Feishu Bot Webhook"), s.feishuEnabled != 0, c.expanded[6]);
    if (c.expanded[6]) {
        Indent(ui, 18.0f);
        int en = s.feishuEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-feishu-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.feishuEnabled = en;
        Indent(ui, 18.0f);
        TextWrapped(ui, c.text.Text("hint.keyword", "If keyword security is enabled, add keywords matching found/caught/test titles"));
        LabeledInput(ui, c.text.Text("field.webhook_url", "Webhook URL"), "###in-feishu-url", c.bufFeishu, s.feishuWebhook, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-feishu";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "feishu");
    }

    // 8. Discord
    c.expanded[7] = ChannelHeader(c, "discord", c.text.Text("channel.discord.title", "Discord Webhook"), s.discordEnabled != 0, c.expanded[7]);
    if (c.expanded[7]) {
        Indent(ui, 18.0f);
        int en = s.discordEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-dc-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.discordEnabled = en;
        LabeledInput(ui, c.text.Text("field.webhook_url", "Webhook URL"), "###in-dc-url", c.bufDiscord, s.discordWebhook, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-dc";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "discord");
    }

    // 9. Telegram
    c.expanded[8] = ChannelHeader(c, "tg", c.text.Text("channel.telegram.title", "Telegram Bot"), s.telegramEnabled != 0, c.expanded[8]);
    if (c.expanded[8]) {
        Indent(ui, 18.0f);
        int en = s.telegramEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-tg-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.telegramEnabled = en;
        LabeledInput(ui, c.text.Text("field.tg_api", "API base URL (default https://api.telegram.org)"), "###in-tg-api", c.bufTgApi, s.telegramApi);
        LabeledInput(ui, c.text.Text("field.tg_token", "Bot Token"), "###in-tg-token", c.bufTgToken, s.telegramToken, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        LabeledInput(ui, c.text.Text("field.tg_chat", "Chat ID"), "###in-tg-chat", c.bufTgChatId, s.telegramChatId);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-tg";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "telegram");
    }

    // 10. Custom Webhook
    c.expanded[9] = ChannelHeader(c, "custom", c.text.Text("channel.custom.title", "Custom Webhook (NapCat / OneBot / JSON)"), s.customEnabled != 0, c.expanded[9]);
    if (c.expanded[9]) {
        Indent(ui, 18.0f);
        int en = s.customEnabled;
        const auto enLbl = c.text.Text("channel.enable", "Enable") + "###ch-custom-en";
        if (ui->checkbox(ui->user, StringView(enLbl), &en)) s.customEnabled = en;
        LabeledInput(ui, c.text.Text("field.webhook_url", "Webhook URL"), "###in-custom-url", c.bufCustom, s.customWebhook, CABBIRD_UI_TEXT_INPUT_V1_PASSWORD);
        Indent(ui, 18.0f);
        const auto testLbl = c.text.Text("button.test_channel", "Test this channel") + "###test-custom";
        if (ui->button(ui->user, StringView(testLbl), 180.0f, 0.0f)) QueueSingleTest(c, s, "custom");
    }
}

void DrawHistoryTab(Context& c, const std::string& lastSuccess, const std::string& lastError,
                    const std::deque<HistoryEntry>& history) {
    const auto* ui = c.ui;
    const auto u8log = c.logPath.u8string();
    const std::string logPathUtf8(reinterpret_cast<const char*>(u8log.data()), u8log.size());
    std::string_view logArgs[]{logPathUtf8};
    TextWrapped(ui, c.text.Format("status.log_path", "Log file: {0}", logArgs));
    if (!lastSuccess.empty()) {
        std::string_view args[]{lastSuccess};
        TextWrapped(ui, c.text.Format("status.last_ok", "Last sent: {0}", args));
    }
    if (!lastError.empty()) {
        std::string_view args[]{lastError};
        TextWrapped(ui, c.text.Format("status.last_err", "Last error: {0}", args));
    }

    ui->separator(ui->user);
    const auto histHeader = c.text.Text("status.history_all", "Push history");
    ui->text(ui->user, StringView(histHeader));
    if (history.empty()) {
        const auto none = c.text.Text("status.none", "None");
        ui->text(ui->user, StringView(none));
    } else {
        const auto okTag = c.text.Text("history.ok", "[OK]");
        const auto failTag = c.text.Text("history.fail", "[FAIL]");
        for (const auto& item : history) {
            TextWrapped(ui, "[" + item.stamp + "] " + (item.ok ? okTag : failTag) + " " + item.summary);
        }
    }
}

void CABBIRD_CALL Draw(void* raw, const CabbirdUiServiceV1*) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        std::int32_t visible{};
        if (!Succeeded(c.windows->begin(c.windows->user, c.window, 0, &visible))) return;
        struct End {
            Context& c;
            ~End() { static_cast<void>(c.windows->end(c.windows->user, c.window)); }
        } end{c};
        if (!visible) return;

        if (!c.drawInit) {
            {
                std::scoped_lock guard(c.lock);
                c.drawSettings = c.settings;
            }
            FillBuffer(c.bufSmtpHost, c.drawSettings.smtpHost);
            FillBuffer(c.bufSender, c.drawSettings.sender);
            FillBuffer(c.bufAuth, c.drawSettings.authCode);
            FillBuffer(c.bufRecipient, c.drawSettings.recipient);
            FillBuffer(c.bufServerChanKey, c.drawSettings.serverChanKey);
            FillBuffer(c.bufPushPlusToken, c.drawSettings.pushPlusToken);
            FillBuffer(c.bufPushPlusTopic, c.drawSettings.pushPlusTopic);
            FillBuffer(c.bufBarkUrl, c.drawSettings.barkUrl);
            FillBuffer(c.bufBarkGroup, c.drawSettings.barkGroup);
            FillBuffer(c.bufBarkSound, c.drawSettings.barkSound);
            FillBuffer(c.bufWeCom, c.drawSettings.weComWebhook);
            FillBuffer(c.bufDingTalk, c.drawSettings.dingTalkWebhook);
            FillBuffer(c.bufFeishu, c.drawSettings.feishuWebhook);
            FillBuffer(c.bufDiscord, c.drawSettings.discordWebhook);
            FillBuffer(c.bufTgApi, c.drawSettings.telegramApi);
            FillBuffer(c.bufTgToken, c.drawSettings.telegramToken);
            FillBuffer(c.bufTgChatId, c.drawSettings.telegramChatId);
            FillBuffer(c.bufCustom, c.drawSettings.customWebhook);
            c.drawInit = true;
        }

        Settings& s = c.drawSettings;
        std::string lastSuccess, lastError, monitorError;
        std::deque<HistoryEntry> history;
        RouteFilterState routeFilter;
        {
            std::scoped_lock guard(c.lock);
            lastSuccess = c.lastSuccess;
            lastError = c.lastError;
            monitorError = c.monitorError;
            history = c.history;
            routeFilter = c.routeFilter;
        }
        const auto enabledNames = EnabledChannelNames(c, s);

        const bool hasTabs = CABBIRD_HAS_UI(c.ui, begin_tab_bar) && CABBIRD_HAS_UI(c.ui, begin_tab_item) &&
                             CABBIRD_HAS_UI(c.ui, end_tab_item) && CABBIRD_HAS_UI(c.ui, end_tab_bar);

        if (hasTabs && c.ui->begin_tab_bar(c.ui->user, StringView("##cn-tabs"), CABBIRD_UI_TAB_BAR_V1_NONE)) {
            const auto tabOverview = c.text.Text("tab.overview", "Overview") + "###tab-overview";
            if (c.ui->begin_tab_item(c.ui->user, StringView(tabOverview), nullptr, CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawOverviewTab(c, s, enabledNames, lastSuccess, lastError, monitorError, history, routeFilter);
                c.ui->end_tab_item(c.ui->user);
            }
            const auto tabChannels = c.text.Text("tab.channels", "Channels") + "###tab-channels";
            if (c.ui->begin_tab_item(c.ui->user, StringView(tabChannels), nullptr, CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawChannelsTab(c, s, enabledNames);
                c.ui->end_tab_item(c.ui->user);
            }
            const auto tabHistory = c.text.Text("tab.history", "History") + "###tab-history";
            if (c.ui->begin_tab_item(c.ui->user, StringView(tabHistory), nullptr, CABBIRD_UI_TAB_ITEM_V1_NONE, 1)) {
                DrawHistoryTab(c, lastSuccess, lastError, history);
                c.ui->end_tab_item(c.ui->user);
            }
            c.ui->end_tab_bar(c.ui->user);
        } else {
            DrawOverviewTab(c, s, enabledNames, lastSuccess, lastError, monitorError, history, routeFilter);
            c.ui->separator(c.ui->user);
            DrawChannelsTab(c, s, enabledNames);
        }

        SyncSettingsNow(c, s);
    } catch (...) {}
}

CabbirdStatusV1 CABBIRD_CALL Cleanup(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        c.running.store(false);
        StopWorker(c);
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Load(const CabbirdHostApiV1* host, void** output) noexcept {
    if (!host || !output) return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    *output = nullptr;
    try {
        auto c = std::make_unique<Context>(host);
        c->core = Query<CabbirdCoreServiceV1>(host, CABBIRD_CORE_SERVICE_V1_ID);
        c->ui = Query<CabbirdUiServiceV1>(host, CABBIRD_UI_SERVICE_V1_ID);
        c->windows = Query<CabbirdWindowServiceV1>(host, CABBIRD_WINDOW_SERVICE_V1_ID);
        const auto il2cpp = Host(host).Query<CabbirdIl2CppServiceV2>(CABBIRD_IL2CPP_SERVICE_V2_ID, 2);
        c->il2cpp = il2cpp && il2cpp->struct_size >= sizeof(CabbirdIl2CppServiceV2) ? il2cpp.get() : nullptr;
        c->lifecycle = Query<CabbirdGameLifecycleServiceV1>(host, CABBIRD_GAME_LIFECYCLE_SERVICE_V1_ID);
        c->state = Query<CabbirdPluginStateServiceV1>(host, CABBIRD_PLUGIN_STATE_SERVICE_V1_ID);
        if (!c->core || !c->core->log || !c->core->plugin_directory || !UiAvailable(c->ui) ||
            !CABBIRD_HAS_UI(c->ui, text) || !CABBIRD_HAS_UI(c->ui, button) || !CABBIRD_HAS_UI(c->ui, checkbox) ||
            !CABBIRD_HAS_UI(c->ui, separator) || !CABBIRD_HAS_UI(c->ui, input_text) ||
            !CABBIRD_HAS_UI(c->ui, button_enabled) || !c->windows ||
            !c->windows->register_window || !c->windows->release_window || !c->windows->begin || !c->windows->end ||
            !c->il2cpp || !c->il2cpp->with_runtime_v2 || !c->lifecycle || !c->lifecycle->register_stop_cleanup ||
            !c->lifecycle->unregister_stop_cleanup || !c->state || !c->state->directory)
            return Status(CABBIRD_STATUS_V1_UNAVAILABLE);

        std::size_t size{};
        auto status = c->core->plugin_directory(c->core->user, nullptr, &size);
        if (!Succeeded(status) && status.code != CABBIRD_STATUS_V1_BUFFER_TOO_SMALL) return status;
        std::string directory(size, '\0');
        status = c->core->plugin_directory(c->core->user, directory.data(), &size);
        if (!Succeeded(status)) return status;
        while (!directory.empty() && directory.back() == '\0') directory.pop_back();
        const auto pluginDir = std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(directory.data()), directory.size()));
        const auto rootDir = pluginDir.parent_path().parent_path();
        c->logPath = rootDir / "logs" / "cabbird-runtime.jsonl";
        c->routeConfigPath = rootDir / "config" / "plugins" / "sakuya.route-capture" / "config-route-capture-settings.json";
        c->routeConfigFallbackPath = rootDir / "config" / "plugins" / "azur.route-capture" / "config-route-capture-settings.json";
        c->routeSpeciesTsvPath = pluginDir.parent_path() / "RouteCapture" / "assets" / "data" / "kibo_points.tsv";
        LoadSpeciesTable(*c);
        SyncRouteFilter(*c, true);

        std::array<char, 4096> stateDir{};
        std::size_t stateSize = stateDir.size();
        if (Succeeded(c->state->directory(c->state->user, stateDir.data(), &stateSize)) && stateSize > 1 &&
            stateSize <= stateDir.size() && stateDir[stateSize - 1] == '\0') {
            c->statePath = std::filesystem::path(std::u8string_view(reinterpret_cast<const char8_t*>(stateDir.data()))) / "notify-state.json";
            std::error_code ec;
            std::filesystem::create_directories(c->statePath.parent_path(), ec);
        }

        status = c->config.Bind(host, "capture-notify-settings", Schema());
        if (!Succeeded(status)) return status;
        try {
            if (auto saved = c->config.Read()) {
                auto loaded = saved->get<Settings>();
                if (!saved->contains("smtpEnabled") && !loaded.sender.empty() && !loaded.authCode.empty()) {
                    loaded.smtpEnabled = 1;
                }
                if (loaded.smtpHost.empty()) loaded.smtpHost = "smtp.qq.com";
                if (loaded.smtpPort < 1 || loaded.smtpPort > 65535) loaded.smtpPort = 465;
                if (loaded.telegramApi.empty()) loaded.telegramApi = "https://api.telegram.org";
                if (Valid(loaded)) c->settings = std::move(loaded);
            }
        } catch (...) {}
        LoadLogState(*c);
        status = c->lifecycle->register_stop_cleanup(c->lifecycle->user, Cleanup, c.get(), &c->cleanup);
        if (!Succeeded(status)) return status;
        *output = c.release();
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Start(void* raw) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        const auto title = c.text.Text("window.title", "Capture Notify");
        CabbirdWindowSpecV1 spec{};
        spec.struct_size = sizeof(spec);
        spec.id = StringView("capture-notify");
        spec.title = StringView(title);
        spec.initial_width = 460;
        spec.initial_height = 540;
        spec.minimum_width = 300;
        spec.minimum_height = 260;
        spec.maximum_width = 8192;
        spec.maximum_height = 8192;
        spec.default_open = 1;
        const auto status = c.windows->register_window(c.windows->user, &spec, &c.window);
        if (!Succeeded(status)) return status;
        c.running.store(true);
        c.smtpCancel.Reset();
        c.httpCancel.Reset();
        {
            std::scoped_lock guard(c.queueLock);
            c.stopWorker.store(false, std::memory_order_release);
        }
        try {
            c.worker = std::thread(WorkerLoop, &c);
        } catch (...) {
            Log(c, CABBIRD_CORE_LOG_LEVEL_V1_WARNING, c.text.Text("log.worker_failed", "CaptureNotify: failed to start sender thread"));
        }
        return Ok();
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

CabbirdStatusV1 CABBIRD_CALL Stop(void* raw, std::uint32_t) noexcept {
    auto& c = *static_cast<Context*>(raw);
    try {
        c.running.store(false);
        StopWorker(c);
        auto result = c.config.Stop() ? Ok() : Status(CABBIRD_STATUS_V1_FAILED);
        if (c.window.id) {
            const auto status = c.windows->release_window(c.windows->user, c.window);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.window = {};
            else result = status;
        }
        if (c.cleanup.id) {
            const auto status = c.lifecycle->unregister_stop_cleanup(c.lifecycle->user, c.cleanup);
            if (Succeeded(status) || status.code == CABBIRD_STATUS_V1_NOT_FOUND) c.cleanup = {};
            else result = status;
        }
        return result;
    } catch (...) {
        return Status(CABBIRD_STATUS_V1_FAILED);
    }
}

void CABBIRD_CALL Unload(void* raw) noexcept {
    try {
        auto& c = *static_cast<Context*>(raw);
        StopWorker(c);
        delete &c;
    } catch (...) {}
}
}  // namespace

CABBIRD_SDK_EXPORT CabbirdStatusV1 CABBIRD_CALL CabbirdPluginEntryV1(CabbirdPluginDescriptorV1* descriptor) {
    if (!descriptor || descriptor->struct_size < sizeof(*descriptor) ||
        descriptor->api_major != CABBIRD_PLUGIN_API_V1_MAJOR)
        return Status(CABBIRD_STATUS_V1_INVALID_ARGUMENT);
    // Author UTF-8 bytes match manifest.json ("银花").
    *descriptor = {sizeof(*descriptor), CABBIRD_PLUGIN_API_V1_MAJOR, CABBIRD_PLUGIN_API_V1_MINOR,
        StringView("yinhua.capture-notify"), StringView("Capture Notify"),
        StringView("\xE9\x93\xB6\xE8\x8A\xB1"), StringView("1.0.0"),
        Load, Start, Stop, Unload, Update, Draw};
    return Ok();
}

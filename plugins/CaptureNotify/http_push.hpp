// Multi-platform HTTP/HTTPS push client built on Windows WinHTTP.
// Windows system DLLs only (winhttp.dll); no external TLS/HTTP library.
#pragma once
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <winhttp.h>

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

namespace capture_notify::http {

using Json = nlohmann::json;

// Cooperative cancellation for blocking WinHTTP calls during plugin Stop/Unload.
// Every tracked handle is closed exactly once (either by Cancel() or by RAII scope exit).
struct CancelToken final {
    std::atomic_bool cancelled{false};
    std::mutex lock;
    HINTERNET session{};
    HINTERNET connect{};
    HINTERNET request{};

    void Reset() noexcept {
        std::scoped_lock guard(lock);
        cancelled.store(false, std::memory_order_release);
        session = nullptr;
        connect = nullptr;
        request = nullptr;
    }

    bool IsCancelled() const noexcept { return cancelled.load(std::memory_order_acquire); }

    bool Attach(HINTERNET& slot, HINTERNET handle) noexcept {
        if (!handle) return false;
        bool reject = false;
        {
            std::scoped_lock guard(lock);
            if (cancelled.load(std::memory_order_acquire)) {
                reject = true;
            } else {
                slot = handle;
            }
        }
        if (reject) {
            WinHttpCloseHandle(handle);
            return false;
        }
        return true;
    }

    void CloseSlot(HINTERNET& slot) noexcept {
        HINTERNET handle = nullptr;
        {
            std::scoped_lock guard(lock);
            handle = slot;
            slot = nullptr;
        }
        if (handle) WinHttpCloseHandle(handle);
    }

    void Cancel() noexcept {
        HINTERNET r = nullptr;
        HINTERNET c = nullptr;
        HINTERNET s = nullptr;
        {
            std::scoped_lock guard(lock);
            cancelled.store(true, std::memory_order_release);
            r = request;
            request = nullptr;
            c = connect;
            connect = nullptr;
            s = session;
            session = nullptr;
        }
        if (r) WinHttpCloseHandle(r);
        if (c) WinHttpCloseHandle(c);
        if (s) WinHttpCloseHandle(s);
    }
};

inline std::wstring Utf8ToWide(std::string_view text) {
    if (text.empty()) return {};
    const int needed = MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (needed <= 0) return {};
    std::wstring out(static_cast<std::size_t>(needed), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), needed);
    return out;
}

inline bool IsLoopbackHost(const std::wstring& host) {
    std::wstring lower = host;
    std::transform(lower.begin(), lower.end(), lower.begin(), [](wchar_t ch) {
        return (ch >= L'A' && ch <= L'Z') ? static_cast<wchar_t>(ch - L'A' + L'a') : ch;
    });
    return lower == L"localhost" || lower == L"127.0.0.1" || lower == L"::1" || lower == L"[::1]";
}

struct Response {
    int status{};
    std::string body;
};

struct Handle {
    HINTERNET h{};
    CancelToken* token{};
    HINTERNET* slot{};
    Handle() = default;
    Handle(HINTERNET v, CancelToken* t, HINTERNET* s) : h(v), token(t), slot(s) {
        if (token && slot) {
            if (!token->Attach(*slot, v)) {
                h = nullptr;
                token = nullptr;
                slot = nullptr;
            }
        }
    }
    ~Handle() { Reset(); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    void Reset() noexcept {
        if (token && slot) {
            token->CloseSlot(*slot);
            token = nullptr;
            slot = nullptr;
            h = nullptr;
        } else if (h) {
            WinHttpCloseHandle(h);
            h = nullptr;
        }
    }
    explicit operator bool() const noexcept { return h != nullptr; }
};

inline bool PostJson(const std::string& url, const std::string& jsonBody, Response& out, std::string& error,
                     CancelToken* cancel = nullptr) {
    out = {};
    if (cancel && cancel->IsCancelled()) {
        error = "HTTP request cancelled";
        return false;
    }
    const std::wstring wurl = Utf8ToWide(url);
    if (wurl.empty()) {
        error = "URL is empty or invalid UTF-8";
        return false;
    }

    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.dwSchemeLength = static_cast<DWORD>(-1);
    parts.dwHostNameLength = static_cast<DWORD>(-1);
    parts.dwUrlPathLength = static_cast<DWORD>(-1);
    parts.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wurl.c_str(), static_cast<DWORD>(wurl.size()), 0, &parts)) {
        error = "Malformed URL";
        return false;
    }
    if (parts.nScheme != INTERNET_SCHEME_HTTP && parts.nScheme != INTERNET_SCHEME_HTTPS) {
        error = "Only http:// and https:// URLs are supported";
        return false;
    }

    const std::wstring host(parts.lpszHostName, parts.dwHostNameLength);
    std::wstring path(parts.lpszUrlPath, parts.dwUrlPathLength);
    if (parts.dwExtraInfoLength > 0 && parts.lpszExtraInfo) {
        path.append(parts.lpszExtraInfo, parts.dwExtraInfoLength);
    }
    if (path.empty()) path = L"/";

    // Bypass system proxies for local endpoints (e.g. NapCat / OneBot / localhost adapters).
    const DWORD accessType = IsLoopbackHost(host) ? WINHTTP_ACCESS_TYPE_NO_PROXY : WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY;
    HINTERNET rawSession = WinHttpOpen(L"CabbirdCaptureNotify/1.0", accessType, WINHTTP_NO_PROXY_NAME,
                                       WINHTTP_NO_PROXY_BYPASS, 0);
    if (!rawSession && accessType == WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY) {
        rawSession = WinHttpOpen(L"CabbirdCaptureNotify/1.0", WINHTTP_ACCESS_TYPE_DEFAULT_PROXY,
                                 WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    }
    if (!rawSession) {
        error = "WinHttpOpen failed (" + std::to_string(GetLastError()) + ")";
        return false;
    }
    Handle session(rawSession, cancel, cancel ? &cancel->session : nullptr);
    if (!session) {
        error = "HTTP request cancelled";
        return false;
    }

    WinHttpSetTimeouts(session.h, 10000, 10000, 15000, 15000);

    HINTERNET rawConnect = WinHttpConnect(session.h, host.c_str(), parts.nPort, 0);
    if (!rawConnect) {
        error = (cancel && cancel->IsCancelled()) ? "HTTP request cancelled"
                                                  : ("WinHttpConnect failed (" + std::to_string(GetLastError()) + ")");
        return false;
    }
    Handle connect(rawConnect, cancel, cancel ? &cancel->connect : nullptr);
    if (!connect) {
        error = "HTTP request cancelled";
        return false;
    }

    const DWORD flags = (parts.nScheme == INTERNET_SCHEME_HTTPS) ? WINHTTP_FLAG_SECURE : 0;
    HINTERNET rawRequest = WinHttpOpenRequest(connect.h, L"POST", path.c_str(), nullptr, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, flags);
    if (!rawRequest) {
        error = (cancel && cancel->IsCancelled())
                    ? "HTTP request cancelled"
                    : ("WinHttpOpenRequest failed (" + std::to_string(GetLastError()) + ")");
        return false;
    }
    Handle request(rawRequest, cancel, cancel ? &cancel->request : nullptr);
    if (!request) {
        error = "HTTP request cancelled";
        return false;
    }

    const wchar_t* headers = L"Content-Type: application/json; charset=utf-8\r\nAccept: application/json\r\n";
    if (!WinHttpSendRequest(request.h, headers, static_cast<DWORD>(-1L), const_cast<char*>(jsonBody.data()),
            static_cast<DWORD>(jsonBody.size()), static_cast<DWORD>(jsonBody.size()), 0)) {
        error = (cancel && cancel->IsCancelled())
                    ? "HTTP request cancelled"
                    : ("WinHttpSendRequest failed (" + std::to_string(GetLastError()) + ")");
        return false;
    }

    if (!WinHttpReceiveResponse(request.h, nullptr)) {
        error = (cancel && cancel->IsCancelled())
                    ? "HTTP request cancelled"
                    : ("WinHttpReceiveResponse failed (" + std::to_string(GetLastError()) + ")");
        return false;
    }

    DWORD statusCode = 0;
    DWORD statusSize = sizeof(statusCode);
    WinHttpQueryHeaders(request.h, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
        WINHTTP_HEADER_NAME_BY_INDEX, &statusCode, &statusSize, WINHTTP_NO_HEADER_INDEX);
    out.status = static_cast<int>(statusCode);

    for (;;) {
        if (cancel && cancel->IsCancelled()) {
            error = "HTTP request cancelled";
            return false;
        }
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.h, &available) || available == 0) break;
        if (out.body.size() >= 65536) break;
        const DWORD toRead = std::min<DWORD>(available, 8192);
        std::string chunk(toRead, '\0');
        DWORD read = 0;
        if (!WinHttpReadData(request.h, chunk.data(), toRead, &read) || read == 0) break;
        chunk.resize(read);
        out.body.append(chunk);
    }
    return true;
}

inline void ReplaceAllInPlace(std::string& text, std::string_view needle, std::string_view repl) {
    if (needle.size() < 4 || text.empty()) return;
    std::size_t pos = 0;
    while ((pos = text.find(needle, pos)) != std::string::npos) {
        text.replace(pos, needle.size(), repl);
        pos += repl.size();
    }
}

// Redact secrets/tokens/webhooks (and query/path tokens extracted from URLs) before surfacing server bodies.
inline std::string ShortBody(const std::string& body, std::initializer_list<std::string_view> secrets = {}) {
    if (body.empty()) return {};
    std::string redacted = body;
    std::vector<std::string_view> fragments;
    fragments.reserve(secrets.size() * 3);
    for (std::string_view secret : secrets) {
        if (secret.size() < 4) continue;
        fragments.push_back(secret);
        if (const auto schemeEnd = secret.find("://"); schemeEnd != std::string_view::npos) {
            const auto pathStart = secret.find('/', schemeEnd + 3);
            if (pathStart != std::string_view::npos) {
                const auto queryStart = secret.find('?', pathStart);
                const std::string_view pathPart =
                    secret.substr(pathStart + 1, queryStart == std::string_view::npos ? std::string_view::npos
                                                                                      : queryStart - pathStart - 1);
                // Redact long path tokens (e.g., Discord/Feishu/Bark/ServerChan path segments).
                std::size_t segPos = 0;
                while (segPos < pathPart.size()) {
                    const auto slash = pathPart.find('/', segPos);
                    const std::string_view seg =
                        pathPart.substr(segPos, slash == std::string_view::npos ? std::string_view::npos : slash - segPos);
                    if (seg.size() >= 12) fragments.push_back(seg);
                    if (slash == std::string_view::npos) break;
                    segPos = slash + 1;
                }
                // Redact query values (e.g., ?key=..., ?access_token=...).
                if (queryStart != std::string_view::npos) {
                    std::size_t qPos = queryStart + 1;
                    while (qPos < secret.size()) {
                        const auto amp = secret.find('&', qPos);
                        const std::string_view pair =
                            secret.substr(qPos, amp == std::string_view::npos ? std::string_view::npos : amp - qPos);
                        if (const auto eq = pair.find('='); eq != std::string_view::npos) {
                            const std::string_view val = pair.substr(eq + 1);
                            if (val.size() >= 6) fragments.push_back(val);
                        }
                        if (amp == std::string_view::npos) break;
                        qPos = amp + 1;
                    }
                }
            }
        }
    }
    std::sort(fragments.begin(), fragments.end(),
              [](std::string_view a, std::string_view b) { return a.size() > b.size(); });
    for (std::string_view frag : fragments) ReplaceAllInPlace(redacted, frag, "***");
    std::string s = redacted.substr(0, 120);
    for (char& c : s) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    return s;
}

inline std::string ResolveServerChanUrl(const std::string& key) {
    if (key.rfind("http://", 0) == 0 || key.rfind("https://", 0) == 0) return key;
    if (key.rfind("sctp", 0) == 0) {
        const auto tpos = key.find('t', 4);
        if (tpos != std::string::npos && tpos > 4) {
            const std::string uid = key.substr(4, tpos - 4);
            const bool allDigits = std::all_of(uid.begin(), uid.end(),
                [](unsigned char ch) { return std::isdigit(ch) != 0; });
            if (allDigits) return "https://" + uid + ".push.ft07.com/send/" + key + ".send";
        }
    }
    return "https://sctapi.ftqq.com/" + key + ".send";
}

inline std::string ResolveBarkUrl(const std::string& keyOrUrl) {
    std::string url = keyOrUrl;
    while (!url.empty() && url.back() == '/') url.pop_back();
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
        return "https://api.day.app/" + url;
    }
    // Strip the sample text path segment copied from the Bark iOS app on api.day.app/<key>/<sample>.
    constexpr std::string_view kOfficialPrefix = "https://api.day.app/";
    if (url.rfind(kOfficialPrefix, 0) == 0) {
        const auto nextSlash = url.find('/', kOfficialPrefix.size());
        if (nextSlash != std::string::npos) url.resize(nextSlash);
    }
    return url;
}

// 1. ServerChan (Turbo & ServerChan^3)
inline bool SendServerChan(const std::string& key, const std::string& title, const std::string& body,
                           std::string& error, CancelToken* cancel = nullptr) {
    const std::string url = ResolveServerChanUrl(key);
    const Json payload{{"title", title}, {"desp", body}};
    Response resp;
    if (!PostJson(url, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {key, url});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("code") && j["code"].is_number_integer() && j["code"].get<int>() != 0) {
            error = "ServerChan error(" + std::to_string(j["code"].get<int>()) + "): " +
                    ShortBody(j.value("message", resp.body), {key, url});
            return false;
        }
    } catch (...) {}
    return true;
}

// 2. PushPlus
inline bool SendPushPlus(const std::string& token, const std::string& topic, const std::string& title,
                         const std::string& body, std::string& error,
                         const std::string& endpoint = "https://www.pushplus.plus/send",
                         CancelToken* cancel = nullptr) {
    Json payload{{"token", token}, {"title", title}, {"content", body}, {"template", "txt"}};
    if (!topic.empty()) payload["topic"] = topic;
    Response resp;
    if (!PostJson(endpoint, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {token});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("code") && j["code"].is_number_integer() && j["code"].get<int>() != 200) {
            error = "PushPlus error(" + std::to_string(j["code"].get<int>()) + "): " +
                    ShortBody(j.value("msg", resp.body), {token});
            return false;
        }
    } catch (...) {}
    return true;
}

// 3. Bark (iOS)
inline bool SendBark(const std::string& keyOrUrl, const std::string& group, const std::string& sound,
                     const std::string& title, const std::string& body, std::string& error,
                     CancelToken* cancel = nullptr) {
    const std::string url = ResolveBarkUrl(keyOrUrl);
    Json payload{{"title", title}, {"body", body}};
    if (!group.empty()) payload["group"] = group;
    if (!sound.empty()) payload["sound"] = sound;
    Response resp;
    if (!PostJson(url, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {keyOrUrl, url});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("code") && j["code"].is_number_integer() && j["code"].get<int>() != 200) {
            error = "Bark error(" + std::to_string(j["code"].get<int>()) + "): " +
                    ShortBody(j.value("message", resp.body), {keyOrUrl, url});
            return false;
        }
    } catch (...) {}
    return true;
}

// 4. WeCom group webhook
inline bool SendWeCom(const std::string& webhook, const std::string& title, const std::string& body,
                      std::string& error, CancelToken* cancel = nullptr) {
    const Json payload{{"msgtype", "text"}, {"text", {{"content", title + "\n" + body}}}};
    Response resp;
    if (!PostJson(webhook, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {webhook});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("errcode") && j["errcode"].is_number_integer() && j["errcode"].get<int>() != 0) {
            error = "WeCom error(" + std::to_string(j["errcode"].get<int>()) + "): " +
                    ShortBody(j.value("errmsg", resp.body), {webhook});
            return false;
        }
    } catch (...) {}
    return true;
}

// 5. DingTalk group webhook
inline bool SendDingTalk(const std::string& webhook, const std::string& title, const std::string& body,
                         std::string& error, CancelToken* cancel = nullptr) {
    const Json payload{{"msgtype", "text"}, {"text", {{"content", title + "\n" + body}}}};
    Response resp;
    if (!PostJson(webhook, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {webhook});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("errcode") && j["errcode"].is_number_integer() && j["errcode"].get<int>() != 0) {
            error = "DingTalk error(" + std::to_string(j["errcode"].get<int>()) + "): " +
                    ShortBody(j.value("errmsg", resp.body), {webhook});
            return false;
        }
    } catch (...) {}
    return true;
}

// 6. Feishu group webhook
inline bool SendFeishu(const std::string& webhook, const std::string& title, const std::string& body,
                       std::string& error, CancelToken* cancel = nullptr) {
    const Json payload{{"msgtype", "text"}, {"content", {{"text", title + "\n" + body}}}};
    Response resp;
    if (!PostJson(webhook, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {webhook});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        const int code = j.value("code", j.value("StatusCode", 0));
        if (code != 0) {
            error = "Feishu error(" + std::to_string(code) + "): " +
                    ShortBody(j.value("msg", j.value("StatusMessage", resp.body)), {webhook});
            return false;
        }
    } catch (...) {}
    return true;
}

// 7. Discord webhook
inline bool SendDiscord(const std::string& webhook, const std::string& title, const std::string& body,
                        std::string& error, CancelToken* cancel = nullptr) {
    const Json payload{{"content", "**" + title + "**\n" + body}};
    Response resp;
    if (!PostJson(webhook, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "Discord HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {webhook});
        return false;
    }
    return true;
}

// 8. Telegram bot
inline bool SendTelegram(const std::string& apiBase, const std::string& botToken, const std::string& chatId,
                         const std::string& title, const std::string& body, std::string& error,
                         CancelToken* cancel = nullptr) {
    std::string base = apiBase.empty() ? "https://api.telegram.org" : apiBase;
    while (!base.empty() && base.back() == '/') base.pop_back();
    const std::string url = base + "/bot" + botToken + "/sendMessage";
    const Json payload{{"chat_id", chatId}, {"text", title + "\n" + body}};
    Response resp;
    if (!PostJson(url, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "Telegram HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {botToken, url});
        return false;
    }
    try {
        const auto j = Json::parse(resp.body);
        if (j.contains("ok") && j["ok"].is_boolean() && !j["ok"].get<bool>()) {
            error = "Telegram error: " + ShortBody(j.value("description", resp.body), {botToken, url});
            return false;
        }
    } catch (...) {}
    return true;
}

// 9. Custom JSON webhook (NapCat / OneBot / ntfy / generic)
inline bool SendCustomWebhook(const std::string& webhook, const std::string& title, const std::string& body,
                              std::string& error, CancelToken* cancel = nullptr) {
    const std::string combined = title + "\n" + body;
    const Json payload{{"title", title}, {"content", body}, {"text", combined}, {"message", combined}};
    Response resp;
    if (!PostJson(webhook, payload.dump(), resp, error, cancel)) return false;
    if (resp.status < 200 || resp.status >= 300) {
        error = "Webhook HTTP " + std::to_string(resp.status) + " " + ShortBody(resp.body, {webhook});
        return false;
    }
    return true;
}

}  // namespace capture_notify::http

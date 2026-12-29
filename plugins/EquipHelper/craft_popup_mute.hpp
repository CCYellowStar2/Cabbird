#pragma once
#include "cabbird/plugin_support/native_runtime.hpp"
#include "cabbird/sdk/services/unity_method_hook.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string_view>

namespace equiphelper::popup {
namespace native = cabbird::plugins::native;
namespace sdk = cabbird::sdk;

inline constexpr bool IsRewardPageName(std::u16string_view name) noexcept {
    const auto lower = [](char16_t c) { return c >= u'A' && c <= u'Z' ? c + (u'a' - u'A') : c; };
    const auto matches = [&](std::u16string_view expected) {
        if (name.size() != expected.size()) return false;
        for (std::size_t i = 0; i < name.size(); ++i)
            if (lower(name[i]) != lower(expected[i])) return false;
        return true;
    };
    return matches(u"pageReward") || matches(u"PageCommonRewardsTip") || matches(u"pageCommonReward");
}

namespace detail {
struct PageNameProbe {
    CabbirdIl2CppObjectV1* value{};
    bool reward{};
};

inline CabbirdStatusV1 CABBIRD_CALL ReadPageName(void* raw, const CabbirdIl2CppApiV2* api) noexcept {
    auto& probe = *static_cast<PageNameProbe*>(raw);
    try {
        if (!api || !probe.value || !api->v1.il2cpp_string_length || !api->v1.il2cpp_string_chars) return sdk::Ok();
        const auto len = api->v1.il2cpp_string_length(probe.value);
        if (len <= 0) return sdk::Ok();
        const auto* chars = api->v1.il2cpp_string_chars(probe.value);
        if (chars) probe.reward = IsRewardPageName({chars, static_cast<std::size_t>(len)});
    } catch (...) { probe.reward = false; }
    return sdk::Ok();
}
} // namespace detail

class UiOpenMute final {
    using Object = CabbirdIl2CppObjectV1*;
    using Original = void(CABBIRD_CALL*)(Object, Object, Object, bool, const CabbirdMethodInfoV1*);
    static constexpr const char* kType = "Azur.Gameplay.UI.UIManager";
    static constexpr const char* kMethod = "Open";
    static constexpr std::array<std::string_view, 4> kParams{
        "System.String", "Azur.Gameplay.UI.UIOptions", "System.Action<System.Boolean>", "System.Boolean"};
    static constexpr const char* kLabel = "sakuya.equip-helper.craft-ui-open";
public:
    const CabbirdUnityMethodHookServiceV1* service{};
    ~UiOpenMute() noexcept {
        // A failed release can leave this instance published after Stop().
        auto* expected = this;
        active_.compare_exchange_strong(expected, nullptr, std::memory_order_release, std::memory_order_relaxed);
    }
    // Return false only on the first failure so the caller logs it once.
    bool Begin(native::Runtime& r) noexcept {
        if (!service || unavailable_ || releaseFailed_) return true;
        try {
            if (!info_.handle.id) Install(r);
            Extend();
            return true;
        } catch (...) { unavailable_ = true; return false; }
    }
    void Extend() noexcept {
        if (info_.handle.id && !unavailable_ && !releaseFailed_) until_.store(Now() + 2750);
    }
    void Clear() noexcept { until_.store(0); }
    bool Active() const noexcept { return Now() < until_.load(); }
    bool Disable() noexcept {
        if (releaseFailed_) return true; // Already reported. Only lifecycle teardown retries.
        releaseFailed_ = !Stop();
        return !releaseFailed_;
    }
    bool Stop() noexcept {
        Clear();
        if (info_.handle.id) {
            try {
                const auto status = service->release(service->user, info_.handle);
                if (!sdk::Succeeded(status) && status.code != CABBIRD_STATUS_V1_NOT_FOUND) return false;
            } catch (...) { return false; }
            active_.store(nullptr, std::memory_order_release);
            info_ = {sizeof(info_)};
        }
        unavailable_ = releaseFailed_ = false;
        return true;
    }
private:
    static std::int64_t Now() noexcept {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void Install(native::Runtime& r) {
        native::Require(service && service->create && service->release &&
            service->begin_callback && service->end_callback && service->with_runtime,
            "The method hook service is unavailable");
        method_ = r.Method(kType, kMethod, "System.Void", {kParams[0], kParams[1], kParams[2], kParams[3]}, true);
        CabbirdStringViewV1 params[kParams.size()]{};
        for (std::size_t i{}; i < kParams.size(); ++i) params[i] = sdk::StringView(kParams[i]);
        CabbirdUnityMethodHookRequestV1 request{sizeof(request)};
        request.method = {sizeof(request.method), CABBIRD_UNITY_METHOD_V1_STATIC, sdk::StringView("GameAssembly.dll"),
            sdk::StringView(kType), sdk::StringView(kMethod), sdk::StringView("System.Void"), params, std::size(params)};
        request.detour = reinterpret_cast<void*>(Detour);
        request.passthrough = &passthrough_;
        request.label = sdk::StringView(kLabel);
        active_.store(this, std::memory_order_release);
        const auto status = service->create(service->user, &request, &info_);
        if (!sdk::Succeeded(status)) {
            if (status.code != CABBIRD_STATUS_V1_FAILED || !info_.handle.id) {
                info_ = {sizeof(info_)};
                active_.store(nullptr, std::memory_order_release);
            }
            throw std::runtime_error("Cannot hook UIManager.Open");
        }
    }
    static void CABBIRD_CALL Detour(Object pageName, Object options, Object callback, bool flag,
                                    const CabbirdMethodInfoV1* method) noexcept {
        const auto original = reinterpret_cast<Original>(
            std::atomic_ref<std::uintptr_t>(passthrough_).load(std::memory_order_acquire));
        struct Lease {
            const CabbirdUnityMethodHookServiceV1* service{};
            CabbirdGenerationHandleV1 handle{};
            ~Lease() {
                if (service) try { static_cast<void>(service->end_callback(service->user, handle)); } catch (...) {}
            }
        } lease;
        try {
            auto* owner = active_.load(std::memory_order_acquire);
            if (owner && sdk::Succeeded(owner->service->begin_callback(
                    owner->service->user, owner->info_.handle, &lease.handle))) {
                lease.service = owner->service;
                if (!callback && owner->Active() &&
                    (!(owner->info_.flags & CABBIRD_UNITY_METHOD_HOOK_V1_INTERPRETED) || method == owner->method_)) {
                    detail::PageNameProbe probe{pageName};
                    if (sdk::Succeeded(lease.service->with_runtime(lease.service->user, lease.handle,
                                                                  detail::ReadPageName, &probe)) && probe.reward) {
                        owner->mutedCount_.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
            }
        } catch (...) {}
        // Keep the lease through passthrough. An exception from the original must never retry it.
        try { if (original) original(pageName, options, callback, flag, method); } catch (...) {}
    }
    inline static std::atomic<UiOpenMute*> active_{};
    alignas(std::atomic_ref<std::uintptr_t>::required_alignment) inline static std::uintptr_t passthrough_{};
    std::atomic<std::int64_t> until_{};
    std::atomic<std::uint64_t> mutedCount_{};
    bool unavailable_{};
    bool releaseFailed_{};
    CabbirdUnityMethodHookInfoV1 info_{sizeof(info_)};
    const CabbirdMethodInfoV1* method_{};
};

} // namespace equiphelper::popup

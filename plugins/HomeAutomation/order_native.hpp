#pragma once

// Home Exchange daily demand orders (OrderBoard) read, refresh, and submit helpers.
#include "cabbird/plugin_support/home_names.hpp"
#include "cabbird/plugin_support/native_runtime.hpp"
#include "mill_native.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace cabbird::plugins::home_orders {
using native::Object;
using native::Runtime;
using Clock = std::chrono::steady_clock;

constexpr auto kOrderModule = "Lens.Gameplay.UI.Home.HomeStoreModule_Order";
constexpr auto kOrderBoard = "Lens.Gameplay.UI.Home.HomeExchangeOrderBoardData";
constexpr auto kOrderData = "Lens.Gameplay.UI.Home.HomeExchangeOrderData";
constexpr auto kOrderState = "Lens.Gameplay.UI.Home.HomeExchangeOrderData.OrderState";
constexpr auto kRewardData = "Lens.Gameplay.UI.Util.RewardData";
constexpr auto kRewardList = "System.Collections.Generic.List<Lens.Gameplay.UI.Util.RewardData>";
constexpr auto kOrderList =
    "System.Collections.Generic.List<Lens.Gameplay.UI.Home.HomeExchangeOrderData>";

enum class OrderStatus { Unknown, Unfinished, Finished, Claimed };

struct DemandItem {
    int itemType{};
    int itemId{};
    int need{};
    int have{};
    std::string name;
};

struct DemandOrder {
    std::uint32_t guid{};
    int orderId{};
    OrderStatus status{OrderStatus::Unknown};
    int coinReward{};
    std::vector<DemandItem> items;

    // In-game OrderState: Unfinished = missing items, Finished = conditions met and ready to submit,
    // GetReward = already submitted and rewarded.
    [[nodiscard]] bool Done() const noexcept { return status == OrderStatus::Claimed; }
    [[nodiscard]] bool Unclaimed() const noexcept {
        return status == OrderStatus::Unfinished || status == OrderStatus::Finished;
    }
    [[nodiscard]] bool Ready() const noexcept {
        if (!Unclaimed() || items.empty()) return false;
        return std::all_of(items.begin(), items.end(),
            [](const DemandItem& item) { return item.need > 0 && item.have >= item.need; });
    }
};

struct DemandBoard {
    bool valid{};
    bool needRefresh{};
    bool complete{};
    std::uint32_t startTime{};
    std::uint32_t endTime{};
    std::vector<DemandOrder> orders;
    // Total required quantity per common itemId across all Unfinished orders.
    std::map<int, int> neededByItem;

    // True only when the board is valid, not expired/stale, and fully parsed.
    [[nodiscard]] bool CanReserveForSell() const noexcept {
        return valid && !needRefresh && complete;
    }
};

struct SellReservePlan {
    bool allowed{};
    std::map<int, int> remainingReserved;
};

[[nodiscard]] inline SellReservePlan PrepareSellReservation(
    bool reserveEnabled, const DemandBoard* board) {
    if (!reserveEnabled) return {true, {}};
    if (!board || !board->CanReserveForSell()) return {false, {}};
    return {true, board->neededByItem};
}

[[nodiscard]] inline int ComputeSellableQuantity(
    int have, std::optional<int> itemId, std::map<int, int>& remainingReserved) {
    if (have <= 0) return 0;
    if (remainingReserved.empty()) return have;
    if (!itemId || *itemId <= 0) return 0;
    auto it = remainingReserved.find(*itemId);
    if (it == remainingReserved.end() || it->second <= 0) return have;
    const int kept = std::min(have, it->second);
    it->second -= kept;
    return have - kept;
}

inline Object* OrderModule(Runtime& r) {
    auto* store = r.Invoke(r.Method(mill::HomeStore, "GetStore", mill::HomeStore, {}, true));
    if (!store) return nullptr;
    return mill::Call(r, store, "get_OrderModule", kOrderModule);
}

inline int OrderItemHave(Runtime& r, Object* bag, int itemType, int itemId) {
    if (itemId <= 0) return 0;
    if (itemType == 3 && bag) {
        return mill::Have(r, bag, itemId);
    }
    return 0;
}

inline DemandBoard ReadDemandBoard(Runtime& r, bool requestIfStale = false,
                                   Clock::time_point* lastRequest = nullptr) {
    DemandBoard board;
    auto* module = OrderModule(r);
    if (!module) return board;

    auto* data = mill::Call(r, module, "get_OrderBoardData", kOrderBoard);
    if (!data) return board;

    board.valid = r.Read<bool>(data, "IsValid", "System.Boolean");
    try {
        board.needRefresh = r.Value<bool>(mill::Call(r, data, "get_NeedReqData", "System.Boolean"));
    } catch (...) {
        board.needRefresh = true;
    }

    if (requestIfStale && (!board.valid || board.needRefresh)) {
        const auto now = Clock::now();
        if (!lastRequest || *lastRequest == Clock::time_point{} ||
            std::chrono::duration<double>(now - *lastRequest).count() >= 5.0) {
            if (lastRequest) *lastRequest = now;
            try {
                if (const auto* reqFn = r.TryMethod(
                        kOrderModule, "ReqExchangeOrderBoard", "System.Void", {"System.Action"})) {
                    r.Invoke(reqFn, module, {static_cast<Object*>(nullptr)});
                }
            } catch (...) {}
        }
    }

    if (!board.valid) return board;

    try { board.startTime = r.Read<std::uint32_t>(data, "startTime", "System.UInt32"); } catch (...) {}
    try { board.endTime = r.Read<std::uint32_t>(data, "endTime", "System.UInt32"); } catch (...) {}

    Object* bag = nullptr;
    try { bag = mill::Bag(r); } catch (...) {}

    auto* list = r.Read<Object*>(data, "orderList", kOrderList);
    if (!list) return board;

    const auto* getState = r.TryMethod(kOrderData, "get_orderState", kOrderState);
    if (!getState) {
        board.valid = false;
        return board;
    }
    int stateUnfinished{}, stateFinished{}, stateGetReward{};
    try {
        stateUnfinished = r.Enum(kOrderState, "Unfinished");
        stateFinished = r.Enum(kOrderState, "Finished");
        stateGetReward = r.Enum(kOrderState, "GetReward");
    } catch (...) {
        board.valid = false;
        return board;
    }
    const auto* getCond = r.TryMethod(kOrderData, "GetConditionList", kRewardList);
    const auto* getReward = r.TryMethod(kOrderData, "GetRewardList", kRewardList, {"System.Boolean"});
    bool complete = (getCond != nullptr);

    for (auto* entry : r.Items(list, 64)) {
        if (!entry) {
            complete = false;
            continue;
        }
        DemandOrder order;
        try {
            order.guid = r.Read<std::uint32_t>(entry, "guid", "System.UInt32");
            order.orderId = r.Read<std::int32_t>(entry, "orderId", "System.Int32");
            const auto rawState = r.Value<std::int32_t>(r.Invoke(getState, entry), kOrderState);
            if (rawState == stateUnfinished) order.status = OrderStatus::Unfinished;
            else if (rawState == stateFinished) order.status = OrderStatus::Finished;
            else if (rawState == stateGetReward) order.status = OrderStatus::Claimed;
        } catch (...) {
            complete = false;
            continue;
        }
        if (order.guid == 0) {
            complete = false;
            continue;
        }
        if (order.status == OrderStatus::Unknown) {
            complete = false;
        }

        if (getCond) {
            try {
                auto* conds = r.Invoke(getCond, entry);
                if (!conds) {
                    if (order.Unclaimed()) complete = false;
                } else {
                    for (auto* cond : r.Items(conds, 16)) {
                        if (!cond) {
                            if (order.Unclaimed()) complete = false;
                            continue;
                        }
                        DemandItem item;
                        item.itemType = r.Read<std::int32_t>(cond, "itemType", "System.Int32");
                        item.itemId = r.Read<std::int32_t>(cond, "itemId", "System.Int32");
                        item.need = r.Read<std::int32_t>(cond, "itemNum", "System.Int32");
                        if (item.itemId <= 0 || item.need <= 0) {
                            if (order.Unclaimed()) complete = false;
                            continue;
                        }
                        try {
                            item.have = OrderItemHave(r, bag, item.itemType, item.itemId);
                            item.name = mill::ItemName(r, item.itemId);
                        } catch (...) {}
                        if (order.Unclaimed() && item.itemType == 3) {
                            const std::int64_t sum =
                                static_cast<std::int64_t>(board.neededByItem[item.itemId]) + item.need;
                            board.neededByItem[item.itemId] =
                                static_cast<int>(std::min<std::int64_t>(sum, INT32_MAX));
                        }
                        order.items.push_back(std::move(item));
                    }
                }
            } catch (...) {
                complete = false;
            }
        }

        if (getReward) {
            try {
                bool includeRep = false;
                auto* rewards = r.Invoke(getReward, entry, {&includeRep});
                for (auto* rw : r.Items(rewards, 8)) {
                    if (!rw) continue;
                    const auto num = r.Read<std::int32_t>(rw, "itemNum", "System.Int32");
                    if (num > 0) {
                        const std::int64_t sum = static_cast<std::int64_t>(order.coinReward) + num;
                        order.coinReward = static_cast<int>(std::min<std::int64_t>(sum, INT32_MAX));
                    }
                }
            } catch (...) {}
        }

        board.orders.push_back(std::move(order));
    }
    board.complete = complete;
    return board;
}

inline bool RequestExchangeOrderBoard(Runtime& r) {
    auto* module = OrderModule(r);
    if (!module) return false;
    const auto* reqFn = r.TryMethod(
        kOrderModule, "ReqExchangeOrderBoard", "System.Void", {"System.Action"});
    if (!reqFn) return false;
    r.Invoke(reqFn, module, {static_cast<Object*>(nullptr)});
    return true;
}

inline bool RequestFinishOrder(Runtime& r, std::uint32_t orderGuid) {
    if (orderGuid == 0) return false;
    auto* module = OrderModule(r);
    if (!module) return false;
    const auto* fn = r.TryMethod(
        kOrderModule, "ReqFinishOrder", "System.Void",
        {"System.UInt32", "System.Action", "System.Action"});
    if (!fn) return false;
    auto guid = orderGuid;
    r.Invoke(fn, module, {&guid, static_cast<Object*>(nullptr), static_cast<Object*>(nullptr)});
    return true;
}

// Count total units currently queued or finished (uncollected) per recipe across buildings.
inline std::map<int, int> QueuedUnitsByRecipe(
    Runtime& r, const std::vector<mill::Building>& buildings) {
    std::map<int, int> counts;
    for (const auto& b : buildings) {
        if (!b.data) continue;
        try {
            for (auto* product : mill::QueueItems(r, b.data)) {
                if (!product) continue;
                const auto recipe =
                    static_cast<int>(r.Read<std::uint32_t>(product, "productId", "System.UInt32"));
                if (recipe <= 0) continue;
                const auto left = r.Read<std::uint32_t>(product, "totalCount", "System.UInt32");
                const auto done = r.Read<std::uint32_t>(product, "finishCount", "System.UInt32");
                if (left > 0 || done > 0) {
                    const std::int64_t sum = static_cast<std::int64_t>(counts[recipe]) +
                        static_cast<std::int64_t>(left) + static_cast<std::int64_t>(done);
                    counts[recipe] = static_cast<int>(std::min<std::int64_t>(sum, INT32_MAX));
                }
            }
        } catch (...) {}
    }
    return counts;
}

} // namespace cabbird::plugins::home_orders

#pragma once

// Pure C++20 AE2-inspired multi-tier crafting planner.
// Zero host/IL2CPP dependencies so it can be unit-tested standalone and invoked
// cleanly from both Game and Render snapshots.
#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cabbird::plugins::ae2 {

enum class StarPolicy : int {
    LowToHigh = 0,  // Prefer 1-star -> 5-star ingredients/recipes first
    HighToLow = 1   // Prefer 5-star -> 1-star ingredients/recipes first
};

enum class RecipeKind : int {
    Mill = 0,    // Stone mill (ReqCook with single multi-quality crop)
    Cook = 1,    // Cooking pot / cook shop (ReqCook)
    Normal = 2   // Workbench / studio / furnace / tannery / textile / etc. (ReqNormalProductStart)
};

enum class Category : int {
    All = 0,
    Cook = 1,
    Mill = 2,
    Goods = 3,
    Material = 4
};

struct ItemInfo {
    int id{};
    std::string name;
    int quality{};  // 0 = non-starred, 1..5 = star grade
    int type{};
    int rarity{};   // TDCommonItem.rarity (low -> high)
};

struct IngredientCandidate {
    int itemId{};
    std::int64_t perUnit{1};
    int quality{};          // 0 = non-starred, 1..5 = star grade
    int optionRowId{};      // TDProductsMaterialGroup row id for ReqNormalProductStart (0 if fixed)
};

struct IngredientSlot {
    // Fixed ingredients have 1 candidate; selectable/multi-quality groups have multiple.
    std::vector<IngredientCandidate> candidates;
};

struct RecipeDef {
    int key{};               // Unique key across catalog
    int recipeId{};          // Game recipe / product id passed to ReqCook / ReqNormalProductStart
    int productId{};         // TDProducts id for GetMaxCanProductNum
    int outputItem{};        // Reward item id
    std::int64_t outputCount{1};
    int quality{};           // 0 = non-starred, 1..5 = star grade
    int rarity{};            // TDCommonItem.rarity of output item
    int gameOrder{};         // Discovery order from native PageList
    RecipeKind kind{RecipeKind::Normal};
    Category category{Category::Material};
    bool locked{};
    std::string name;
    std::string buildingTag; // Primary i18n tag such as "mill", "cook", "workbench", "furnace", etc.
    std::vector<std::string> buildingTags; // All facility tags that can craft this recipe
    std::vector<int> buildingIds;
    std::vector<IngredientSlot> ingredients;
};

struct Catalog {
    std::map<int, ItemInfo> items;              // itemId -> metadata
    std::map<int, std::int64_t> stock;          // itemId -> current bag/wallet stock
    std::map<int, std::int64_t> inFlight;       // itemId -> currently queued/ready in buildings
    std::vector<RecipeDef> recipes;             // all discovered recipes
};

struct PlanRequest {
    // When targetItem > 0, plan that exact item (e.g. a specific good, material, or starred item).
    // When targetItem == 0 and autoRecipeId > 0, plan across all unlocked star variants of
    // autoRecipeId (same kind) in StarPolicy order.
    int targetItem{};
    int autoRecipeId{};
    RecipeKind autoKind{RecipeKind::Cook};
    std::int64_t units{1};
    StarPolicy starPolicy{StarPolicy::LowToHigh};
    bool useInFlight{true};
};

struct MaterialSummary {
    int itemId{};
    std::string name;
    int quality{};
    std::int64_t initialStock{};
    std::int64_t inFlightUsed{};
    std::int64_t consumed{};   // consumed from initialStock
    std::int64_t remaining{};  // initialStock - consumed
    std::int64_t missing{};    // shortfall beyond initialStock + craftable intermediates
};

struct CraftStep {
    int depth{};               // 0 = root target, larger = deeper prerequisite
    int recipeKey{};
    int recipeId{};
    int productId{};
    int outputItem{};
    std::int64_t outputCount{1};
    int quality{};
    RecipeKind kind{RecipeKind::Normal};
    std::string name;
    std::string buildingTag;
    std::vector<int> buildingIds;
    std::int64_t craftsNeeded{};
    std::int64_t outputTotal{};
    std::int64_t reusedStock{};
    std::int64_t reusedInFlight{};
    // Concrete per-unit materials resolved for execution.
    std::vector<std::pair<int, int>> orderItems;  // {itemId, perUnit}
    std::vector<int> orderPicks;                  // ReqNormalProductStart picks
};

struct CraftPlan {
    bool valid{};
    bool feasible{};
    std::int64_t requestedUnits{};
    std::int64_t craftableUnits{};
    std::vector<MaterialSummary> materials;
    std::vector<CraftStep> steps;  // Ordered bottom-up (dependencies first, root last)
};

namespace detail {

constexpr std::int64_t kMaxCount = std::numeric_limits<std::int64_t>::max() / 4;

inline std::int64_t SatAdd(std::int64_t a, std::int64_t b) noexcept {
    if (a >= kMaxCount - b) return kMaxCount;
    return a + b;
}

inline std::int64_t SatMul(std::int64_t a, std::int64_t b) noexcept {
    if (a <= 0 || b <= 0) return 0;
    if (a > kMaxCount / b) return kMaxCount;
    return a * b;
}

inline std::int64_t CeilDiv(std::int64_t num, std::int64_t den) noexcept {
    if (num <= 0 || den <= 0) return 0;
    return (num - 1) / den + 1;
}

struct WorkState {
    std::map<int, std::int64_t> stock;
    std::map<int, std::int64_t> inFlight;
    std::map<int, std::int64_t> inFlightUsed;
    std::map<int, std::int64_t> missing;
    std::map<int, std::int64_t> reusedStockByItem;
    std::map<int, std::int64_t> reusedInFlightByItem;

    struct StepAccum {
        const RecipeDef* recipe{};
        int maxDepth{};
        std::int64_t crafts{};
        std::vector<std::pair<int, int>> orderItems;
        std::vector<int> orderPicks;
    };
    using StepKey = std::pair<int, std::vector<int>>;  // {recipe.key, orderPicks}
    std::map<StepKey, StepAccum> steps;
};

class PlannerEngine {
public:
    PlannerEngine(const Catalog& catalog, StarPolicy policy, bool useInFlight)
        : catalog_(catalog), policy_(policy), useInFlight_(useInFlight) {
        for (const auto& r : catalog_.recipes) {
            if (!r.locked && r.outputItem > 0 && r.outputCount > 0) {
                recipesByOutput_[r.outputItem].push_back(&r);
            }
        }
        // Sort alternative recipes for the same output deterministically.
        for (auto& [item, list] : recipesByOutput_) {
            std::sort(list.begin(), list.end(), [policy](const RecipeDef* a, const RecipeDef* b) {
                if (a->quality != b->quality) {
                    return policy == StarPolicy::LowToHigh ? a->quality < b->quality : a->quality > b->quality;
                }
                return a->key < b->key;
            });
        }
    }

    WorkState InitialState() const {
        WorkState s;
        s.stock = catalog_.stock;
        if (useInFlight_) s.inFlight = catalog_.inFlight;
        return s;
    }

    // Return candidates ordered by StarPolicy (when starred) or by current craftable stock (when non-starred).
    std::vector<const IngredientCandidate*> OrderedCandidates(const IngredientSlot& slot, const WorkState& state) const {
        std::vector<const IngredientCandidate*> ordered;
        ordered.reserve(slot.candidates.size());
        for (const auto& c : slot.candidates) ordered.push_back(&c);
        if (ordered.size() <= 1) return ordered;

        bool hasQualityDiff = false;
        const int firstQ = ordered.front()->quality;
        for (const auto* c : ordered) {
            if (c->quality != firstQ) { hasQualityDiff = true; break; }
        }

        if (hasQualityDiff) {
            std::sort(ordered.begin(), ordered.end(), [&](const IngredientCandidate* a, const IngredientCandidate* b) {
                if (a->quality != b->quality) {
                    return policy_ == StarPolicy::LowToHigh ? a->quality < b->quality : a->quality > b->quality;
                }
                return a->itemId < b->itemId;
            });
            return ordered;
        }

        std::sort(ordered.begin(), ordered.end(), [&](const IngredientCandidate* a, const IngredientCandidate* b) {
            const auto ia = state.stock.find(a->itemId);
            const auto ib = state.stock.find(b->itemId);
            const std::int64_t ha = ia == state.stock.end() ? 0 : ia->second;
            const std::int64_t hb = ib == state.stock.end() ? 0 : ib->second;
            const std::int64_t ca = a->perUnit > 0 ? ha / a->perUnit : 0;
            const std::int64_t cb = b->perUnit > 0 ? hb / b->perUnit : 0;
            if (ca != cb) return ca > cb;
            return a->itemId < b->itemId;
        });
        return ordered;
    }

    const IngredientCandidate* PickCandidate(const IngredientSlot& slot, const WorkState& state) const {
        const auto ordered = OrderedCandidates(slot, state);
        if (ordered.empty()) return nullptr;
        if (ordered.size() == 1) return ordered.front();
        for (const auto* c : ordered) {
            const auto it = state.stock.find(c->itemId);
            if (it != state.stock.end() && it->second >= c->perUnit) return c;
            if (recipesByOutput_.contains(c->itemId)) return c;
        }
        return ordered.front();
    }

    // Expand a concrete recipe for `crafts` executions at `depth`.
    // When a recipe contains a selectable ingredient slot (e.g. softwood/hardwood charcoal or element particles),
    // relay across candidates sequentially so combined stock from multiple candidates can be utilized.
    void ExpandRecipe(const RecipeDef& recipe, std::int64_t crafts, int depth, WorkState& state,
                      std::set<int>& visiting) const {
        if (crafts <= 0) return;

        // Check if there is a multi-candidate selectable slot to relay across.
        int multiSlotIdx = -1;
        for (int i = 0; i < static_cast<int>(recipe.ingredients.size()); ++i) {
            if (recipe.ingredients[static_cast<std::size_t>(i)].candidates.size() > 1) {
                multiSlotIdx = i;
                break;
            }
        }

        auto expandSingleChoice = [&](std::int64_t batchCrafts, const IngredientCandidate* forcedCand) {
            if (batchCrafts <= 0) return;
            std::vector<std::pair<int, int>> chosenItems;
            std::vector<int> chosenPicks;

            visiting.insert(recipe.outputItem);
            for (int i = 0; i < static_cast<int>(recipe.ingredients.size()); ++i) {
                const auto& slot = recipe.ingredients[static_cast<std::size_t>(i)];
                const auto* cand = (i == multiSlotIdx && forcedCand != nullptr) ? forcedCand : PickCandidate(slot, state);
                if (!cand || cand->itemId <= 0 || cand->perUnit <= 0) continue;
                chosenItems.emplace_back(cand->itemId, static_cast<int>(std::min<std::int64_t>(cand->perUnit, INT32_MAX)));
                if (cand->optionRowId > 0) chosenPicks.push_back(cand->optionRowId);

                const std::int64_t need = SatMul(batchCrafts, cand->perUnit);
                FulfillItem(cand->itemId, need, depth + 1, false, state, visiting);
            }
            visiting.erase(recipe.outputItem);

            const WorkState::StepKey stepKey{recipe.key, chosenPicks};
            auto& acc = state.steps[stepKey];
            if (!acc.recipe) {
                acc.recipe = &recipe;
                acc.maxDepth = depth;
                acc.orderItems = std::move(chosenItems);
                acc.orderPicks = std::move(chosenPicks);
            } else {
                acc.maxDepth = std::max(acc.maxDepth, depth);
            }
            acc.crafts = SatAdd(acc.crafts, batchCrafts);
        };

        if (multiSlotIdx < 0) {
            expandSingleChoice(crafts, nullptr);
            return;
        }

        const auto& multiSlot = recipe.ingredients[static_cast<std::size_t>(multiSlotIdx)];
        const auto ordered = OrderedCandidates(multiSlot, state);
        if (ordered.empty()) return;

        std::int64_t remain = crafts;
        for (const auto* cand : ordered) {
            if (remain <= 0) break;
            if (!cand || cand->itemId <= 0 || cand->perUnit <= 0) continue;
            const auto stIt = state.stock.find(cand->itemId);
            const std::int64_t haveStock = stIt == state.stock.end() ? 0 : stIt->second;
            const auto flIt = useInFlight_ ? state.inFlight.find(cand->itemId) : state.inFlight.end();
            const std::int64_t haveInFlight = (useInFlight_ && flIt != state.inFlight.end()) ? flIt->second : 0;
            const std::int64_t avail = SatAdd(haveStock, haveInFlight);
            const std::int64_t canCover = avail / cand->perUnit;
            if (canCover <= 0) continue;
            const std::int64_t take = std::min(remain, canCover);
            expandSingleChoice(take, cand);
            remain -= take;
        }

        if (remain > 0) {
            expandSingleChoice(remain, ordered.front());
        }
    }

    // Fulfill `needed` units of `itemId`.
    // When `isRoot` is true, existing bag stock and in-flight queues are NOT consumed (the player
    // explicitly requested to craft `needed` new units).
    void FulfillItem(int itemId, std::int64_t needed, int depth, bool isRoot, WorkState& state,
                     std::set<int>& visiting) const {
        if (needed <= 0) return;

        std::int64_t remain = needed;

        if (!isRoot) {
            // 1. Reuse existing bag stock.
            if (auto it = state.stock.find(itemId); it != state.stock.end() && it->second > 0) {
                const std::int64_t take = std::min(remain, it->second);
                it->second -= take;
                remain -= take;
                state.reusedStockByItem[itemId] = SatAdd(state.reusedStockByItem[itemId], take);
            }
            // 2. Reuse in-flight building output.
            if (remain > 0 && useInFlight_) {
                if (auto it = state.inFlight.find(itemId); it != state.inFlight.end() && it->second > 0) {
                    const std::int64_t take = std::min(remain, it->second);
                    it->second -= take;
                    remain -= take;
                    state.inFlightUsed[itemId] = SatAdd(state.inFlightUsed[itemId], take);
                    state.reusedInFlightByItem[itemId] = SatAdd(state.reusedInFlightByItem[itemId], take);
                }
            }
        }

        if (remain <= 0) return;

        // 3. Try crafting from an unlocked recipe (guarding against cycles).
        const auto recIt = recipesByOutput_.find(itemId);
        if (recIt == recipesByOutput_.end() || recIt->second.empty() || visiting.contains(itemId)) {
            state.missing[itemId] = SatAdd(state.missing[itemId], remain);
            return;
        }

        const RecipeDef* chosen = recIt->second.front();
        const std::int64_t crafts = CeilDiv(remain, chosen->outputCount);
        const std::int64_t produced = SatMul(crafts, chosen->outputCount);
        ExpandRecipe(*chosen, crafts, depth, state, visiting);

        if (!isRoot && produced > remain) {
            state.stock[itemId] = SatAdd(state.stock[itemId], produced - remain);
        }
    }

    // Binary-search the maximum number of crafts of `recipe` feasible without any shortfall
    // starting from a snapshot of `baseState`.
    std::int64_t MaxFeasibleCrafts(const RecipeDef& recipe, std::int64_t limit, const WorkState& baseState) const {
        if (limit <= 0) return 0;
        std::int64_t lo = 0;
        std::int64_t hi = limit;
        while (lo < hi) {
            const std::int64_t mid = lo + (hi - lo + 1) / 2;
            WorkState trial = baseState;
            std::set<int> visiting;
            ExpandRecipe(recipe, mid, 0, trial, visiting);
            if (trial.missing.empty()) {
                lo = mid;
            } else {
                hi = mid - 1;
            }
        }
        return lo;
    }

    CraftPlan Finalize(const WorkState& state, std::int64_t requested, std::int64_t craftable) const {
        CraftPlan plan;
        plan.valid = true;
        plan.feasible = state.missing.empty() && !state.steps.empty();
        plan.requestedUnits = requested;
        plan.craftableUnits = craftable;

        // Build material summary for every item touched (consumed from stock, in-flight used, or missing).
        std::set<int> touched;
        for (const auto& [id, initQty] : catalog_.stock) {
            const auto it = state.stock.find(id);
            const std::int64_t rem = it == state.stock.end() ? 0 : it->second;
            if (rem < initQty) touched.insert(id);
        }
        for (const auto& [id, qty] : state.inFlightUsed) {
            if (qty > 0) touched.insert(id);
        }
        for (const auto& [id, qty] : state.missing) {
            if (qty > 0) touched.insert(id);
        }

        for (int id : touched) {
            const auto initIt = catalog_.stock.find(id);
            const std::int64_t initial = initIt == catalog_.stock.end() ? 0 : initIt->second;
            const auto remIt = state.stock.find(id);
            const std::int64_t remaining = remIt == state.stock.end() ? 0 : remIt->second;
            const std::int64_t consumed = initial > remaining ? (initial - remaining) : 0;
            const auto flIt = state.inFlightUsed.find(id);
            const std::int64_t inFlightUsed = flIt == state.inFlightUsed.end() ? 0 : flIt->second;
            const auto missIt = state.missing.find(id);
            const std::int64_t missing = missIt == state.missing.end() ? 0 : missIt->second;

            if (consumed == 0 && inFlightUsed == 0 && missing == 0) continue;

            MaterialSummary row;
            row.itemId = id;
            if (const auto infoIt = catalog_.items.find(id); infoIt != catalog_.items.end()) {
                row.name = infoIt->second.name;
                row.quality = infoIt->second.quality;
            }
            if (row.name.empty()) row.name = std::to_string(id);
            row.initialStock = initial;
            row.inFlightUsed = inFlightUsed;
            row.consumed = consumed;
            row.remaining = remaining;
            row.missing = missing;
            plan.materials.push_back(std::move(row));
        }

        // Sort materials: missing first, then by star policy if starred, then consumed desc, then id.
        std::sort(plan.materials.begin(), plan.materials.end(), [&](const MaterialSummary& a, const MaterialSummary& b) {
            const bool aMiss = a.missing > 0;
            const bool bMiss = b.missing > 0;
            if (aMiss != bMiss) return aMiss > bMiss;
            if (a.consumed != b.consumed) return a.consumed > b.consumed;
            if (a.quality != b.quality) {
                return policy_ == StarPolicy::LowToHigh ? a.quality < b.quality : a.quality > b.quality;
            }
            return a.itemId < b.itemId;
        });

        // Build bottom-up step list.
        for (const auto& [key, acc] : state.steps) {
            if (!acc.recipe || acc.crafts <= 0) continue;
            CraftStep step;
            step.depth = acc.maxDepth;
            step.recipeKey = acc.recipe->key;
            step.recipeId = acc.recipe->recipeId;
            step.productId = acc.recipe->productId;
            step.outputItem = acc.recipe->outputItem;
            step.outputCount = acc.recipe->outputCount;
            step.quality = acc.recipe->quality;
            step.kind = acc.recipe->kind;
            step.name = acc.recipe->name;
            step.buildingTag = acc.recipe->buildingTag;
            step.buildingIds = acc.recipe->buildingIds;
            step.craftsNeeded = acc.crafts;
            step.outputTotal = SatMul(acc.crafts, acc.recipe->outputCount);
            if (const auto it = state.reusedStockByItem.find(step.outputItem); it != state.reusedStockByItem.end()) {
                step.reusedStock = it->second;
            }
            if (const auto it = state.reusedInFlightByItem.find(step.outputItem); it != state.reusedInFlightByItem.end()) {
                step.reusedInFlight = it->second;
            }
            step.orderItems = acc.orderItems;
            step.orderPicks = acc.orderPicks;
            plan.steps.push_back(std::move(step));
        }

        std::sort(plan.steps.begin(), plan.steps.end(), [&](const CraftStep& a, const CraftStep& b) {
            if (a.depth != b.depth) return a.depth > b.depth;  // deeper dependencies first
            if (a.quality != b.quality) {
                return policy_ == StarPolicy::LowToHigh ? a.quality < b.quality : a.quality > b.quality;
            }
            return a.recipeKey < b.recipeKey;
        });

        return plan;
    }

    const std::vector<const RecipeDef*>* RecipesForItem(int itemId) const {
        const auto it = recipesByOutput_.find(itemId);
        return it == recipesByOutput_.end() ? nullptr : &it->second;
    }

private:
    const Catalog& catalog_;
    StarPolicy policy_;
    bool useInFlight_;
    std::map<int, std::vector<const RecipeDef*>> recipesByOutput_;
};

} // namespace detail

inline CraftPlan BuildPlan(const Catalog& catalog, const PlanRequest& request) {
    CraftPlan empty;
    if (request.units <= 0) return empty;

    detail::PlannerEngine engine(catalog, request.starPolicy, request.useInFlight);
    auto state = engine.InitialState();

    if (request.targetItem > 0) {
        const auto* candidates = engine.RecipesForItem(request.targetItem);
        if (!candidates || candidates->empty()) return empty;
        const RecipeDef* root = candidates->front();
        const std::int64_t crafts = detail::CeilDiv(request.units, root->outputCount);
        const std::int64_t feasibleCrafts = engine.MaxFeasibleCrafts(*root, crafts, state);
        std::set<int> visiting;
        engine.ExpandRecipe(*root, crafts, 0, state, visiting);
        const std::int64_t craftableUnits = std::min(request.units, detail::SatMul(feasibleCrafts, root->outputCount));
        return engine.Finalize(state, request.units, craftableUnits);
    }

    if (request.autoRecipeId > 0) {
        std::vector<const RecipeDef*> variants;
        for (const auto& r : catalog.recipes) {
            if (!r.locked && r.recipeId == request.autoRecipeId && r.kind == request.autoKind) {
                variants.push_back(&r);
            }
        }
        if (variants.empty()) return empty;

        std::sort(variants.begin(), variants.end(), [&](const RecipeDef* a, const RecipeDef* b) {
            if (a->quality != b->quality) {
                return request.starPolicy == StarPolicy::LowToHigh ? a->quality < b->quality : a->quality > b->quality;
            }
            return a->key < b->key;
        });

        std::int64_t remaining = request.units;
        std::int64_t craftable = 0;

        for (const auto* variant : variants) {
            if (remaining <= 0) break;
            const std::int64_t needCrafts = detail::CeilDiv(remaining, variant->outputCount);
            const std::int64_t canCrafts = engine.MaxFeasibleCrafts(*variant, needCrafts, state);
            if (canCrafts <= 0) continue;
            std::set<int> visiting;
            engine.ExpandRecipe(*variant, canCrafts, 0, state, visiting);
            const std::int64_t made = detail::SatMul(canCrafts, variant->outputCount);
            craftable = detail::SatAdd(craftable, std::min(remaining, made));
            remaining = remaining > made ? (remaining - made) : 0;
        }

        // If all star variants combined still cannot cover the requested amount,
        // expand the shortfall against the policy-preferred variant so the UI shows exact missing ingredients.
        if (remaining > 0) {
            const RecipeDef* fallback = variants.front();
            const std::int64_t shortCrafts = detail::CeilDiv(remaining, fallback->outputCount);
            std::set<int> visiting;
            engine.ExpandRecipe(*fallback, shortCrafts, 0, state, visiting);
        }

        return engine.Finalize(state, request.units, craftable);
    }

    return empty;
}

inline std::int64_t ComputeMaxCraftable(const Catalog& catalog, const PlanRequest& request,
                                        std::int64_t cap = 100000) {
    if (cap <= 0) return 0;
    detail::PlannerEngine engine(catalog, request.starPolicy, request.useInFlight);
    auto state = engine.InitialState();

    if (request.targetItem > 0) {
        const auto* candidates = engine.RecipesForItem(request.targetItem);
        if (!candidates || candidates->empty()) return 0;
        const RecipeDef* root = candidates->front();
        const std::int64_t maxCrafts = engine.MaxFeasibleCrafts(*root, detail::CeilDiv(cap, root->outputCount), state);
        return std::min(cap, detail::SatMul(maxCrafts, root->outputCount));
    }

    if (request.autoRecipeId > 0) {
        std::vector<const RecipeDef*> variants;
        for (const auto& r : catalog.recipes) {
            if (!r.locked && r.recipeId == request.autoRecipeId && r.kind == request.autoKind) {
                variants.push_back(&r);
            }
        }
        if (variants.empty()) return 0;

        std::sort(variants.begin(), variants.end(), [&](const RecipeDef* a, const RecipeDef* b) {
            if (a->quality != b->quality) {
                return request.starPolicy == StarPolicy::LowToHigh ? a->quality < b->quality : a->quality > b->quality;
            }
            return a->key < b->key;
        });

        std::int64_t total = 0;
        for (const auto* variant : variants) {
            const std::int64_t remainCap = cap - total;
            if (remainCap <= 0) break;
            const std::int64_t maxCrafts = engine.MaxFeasibleCrafts(
                *variant, detail::CeilDiv(remainCap, variant->outputCount), state);
            if (maxCrafts <= 0) continue;
            std::set<int> visiting;
            engine.ExpandRecipe(*variant, maxCrafts, 0, state, visiting);
            total = std::min(cap, detail::SatAdd(total, detail::SatMul(maxCrafts, variant->outputCount)));
        }
        return total;
    }

    return 0;
}

} // namespace cabbird::plugins::ae2

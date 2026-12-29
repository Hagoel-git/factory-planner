#include "core/graph/ProductionGeneratorInternal.h"

#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/data/NodeEvaluator.h"

namespace generator_detail {

namespace {

constexpr size_t kMaxRecyclingRecipes = 2000;
constexpr size_t kMaxRecyclingRecipesLarge = 200;
constexpr size_t kMaxHop1PerByproductLarge = 6;
constexpr size_t kUnconstrainedConeThreshold = 2500;
constexpr size_t kLargeConeAlternateBudget = 1600;
constexpr size_t kLargeConeSpineFanout = 6;
constexpr size_t kLargeConePerResFanout = 20;

uint64_t fnv1aHash64(std::string_view s) {
    uint64_t h = 14695981039346656037ULL;
    for (unsigned char c : s) {
        h ^= static_cast<uint64_t>(c);
        h *= 1099511628211ULL;
    }
    return h;
}

bool evalRecipePickerFilters(
    const gamedata::GamePackage& pkg,
    const gamedata::Recipe& recipe,
    const GeneratorPickerFilters& filters,
    const gamedata::ResolvedGlobals& globals,
    std::string* outBlockingFilterLabel = nullptr) {
    if (filters.empty() || !pkg.recipe_picker.is_present) {
        return true;
    }
    for (const auto& fdef : pkg.recipe_picker.filters) {
        if (fdef.type == gamedata::RecipePickerFilterType::Enum) {
            auto it = filters.enum_filters.find(fdef.id);
            if (it != filters.enum_filters.end() && !it->second.empty()) {
                if (!gamedata::evaluateRecipePickerEnumFilter(pkg, fdef, recipe, it->second, globals)) {
                    if (outBlockingFilterLabel) {
                        *outBlockingFilterLabel = fdef.label.empty() ? fdef.id : fdef.label;
                    }
                    return false;
                }
            }
        } else if (fdef.type == gamedata::RecipePickerFilterType::Tristate) {
            auto it = filters.tristate_filters.find(fdef.id);
            if (it != filters.tristate_filters.end() && it->second != gamedata::RecipePickerTristate::Any) {
                const bool matched = gamedata::evaluateRecipePickerTristateFilter(pkg, fdef, recipe, globals);
                const bool want = (it->second == gamedata::RecipePickerTristate::Yes);
                if (matched != want) {
                    if (outBlockingFilterLabel) {
                        *outBlockingFilterLabel = fdef.label.empty() ? fdef.id : fdef.label;
                    }
                    return false;
                }
            }
        } else if (fdef.type == gamedata::RecipePickerFilterType::Range) {
            auto it = filters.range_filters.find(fdef.id);
            if (it != filters.range_filters.end() && it->second.active()) {
                const auto val = gamedata::evaluateRecipePickerNumberExpr(pkg, fdef.compiled_match, recipe, globals);
                bool ok = val.has_value();
                if (ok && it->second.min_val.has_value() && *val < *it->second.min_val - 1e-9) {
                    ok = false;
                }
                if (ok && it->second.max_val.has_value() && *val > *it->second.max_val + 1e-9) {
                    ok = false;
                }
                if (!ok) {
                    if (outBlockingFilterLabel) {
                        *outBlockingFilterLabel = fdef.label.empty() ? fdef.id : fdef.label;
                    }
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

bool GenerateContext::isMachineAllowedAndVisible(uint32_t mIdx, uint32_t rIdx) const {
    const uint8_t f = machineVisFast[mIdx];
    if (f == 0) return false;
    if (f == 1) return true;
    return gamedata::isMachineVisibleForRecipe(
        *pkg, index.m_visibility, globals, mIdx, machineProfilePtr[mIdx], pkg->recipes[rIdx]);
}

// Read-only counterpart to GenerateContext::isRecipeAllowed used by const methods.
bool GenerateContext::isRecipeAllowedConst(uint32_t rIdx) const {
    const RecipeRejectReason cached = recipeStatusCache[rIdx];
    if (cached != RecipeRejectReason::Unknown) {
        return cached == RecipeRejectReason::Allowed;
    }
    const gamedata::Recipe& rec = pkg->recipes[rIdx];
    if (!index.m_visibility.isRecipeVisible(rIdx)) {
        return false;
    }
    if (blacklistedRecipes[rIdx]) {
        return false;
    }
    bool anyNonBlacklistedVisibleMachine = false;
    for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
        if (isMachineAllowedAndVisible(mIdx, rIdx)) {
            anyNonBlacklistedVisibleMachine = true;
            break;
        }
    }
    if (!anyNonBlacklistedVisibleMachine) {
        return false;
    }
    if (!req.picker_filters.empty()) {
        if (!evalRecipePickerFilters(*pkg, rec, req.picker_filters, globals, nullptr)) {
            return false;
        }
    }
    return true;
}

// In Strict mode (!req.auto_raw_inputs), every recipe must be bootstrapped from listed inputs.
// Returns true if rIdx consumes at least one mandatory static/param input or requires an active
// non-energy extra_port input on every allowed machine (so zero-input freebies like Solar Panel,
// Geothermal Generator, or Botania Daybloom cannot fire out of thin air in Strict mode).
bool GenerateContext::recipeHasBootstrapInputForStrict(uint32_t rIdx) const {
    if (!index.m_recipeMandatoryInputs[rIdx].empty()) return true;
    for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
        if (!grp.allow_none && !grp.candidate_res_indices.empty()) return true;
    }
    if (!recipeHasAnyExtraIn(rIdx)) return false;
    // True iff every allowed machine has at least one active non-energy extra_port input
    const auto neverAvail = [](uint32_t) { return false; };
    return allMachinesBlockedByExtraInputsPred(
        rIdx, neverAvail, nullptr, /*ignoreRateInvariant=*/true);
}

// Static port amount lookup using pre-resolved CSR arrays.
void GenerateContext::staticPortInOutAmt(
    uint32_t rIdx,
    uint32_t resIdx,
    double& inAmt,
    double& outAmt) const {
    inAmt = 0.0;
    outAmt = 0.0;
    for (uint32_t i = index.m_staticInOffset[rIdx], end = index.m_staticInOffset[rIdx + 1]; i < end; ++i) {
        if (index.m_staticInEntries[i].res_idx == resIdx) {
            inAmt = index.m_staticInEntries[i].amount;
            break;
        }
    }
    for (uint32_t i = index.m_staticOutOffset[rIdx], end = index.m_staticOutOffset[rIdx + 1]; i < end; ++i) {
        if (index.m_staticOutEntries[i].res_idx == resIdx) {
            outAmt = index.m_staticOutEntries[i].amount;
            break;
        }
    }
}

// Strict-mode matter-duplication guard: for a recipe with a strictly net-positive self-loop
// resource `s` (outAmt > inAmt > 0, e.g. Kovarex `40 U-235 + 2 U-238 -> 41 U-235 + 1 U-238`
// vs Botania Mana Conjuration `1 Coal + 2100 Mana -> 2 Coal`), require `s` to already be
// reached in Strict mode UNLESS the recipe directly consumes a user-listed Strict input
// (preserving Kovarex from listed U-238 while blocking unlisted matter-duplication exploits
// fueled by derived Mana).
bool GenerateContext::strictNeedsSeedForNetPosSelfLoop(uint32_t rIdx) const {
    if (req.auto_raw_inputs) return false;
    if (index.m_recipeNetPositiveSelfLoopResources[rIdx].empty()) return false;
    for (uint32_t inR : index.m_recipeMandatoryInputs[rIdx]) {
        if (!hasExternalSupply(inR)) continue;
        double inA = 0.0, outA = 0.0;
        staticPortInOutAmt(rIdx, inR, inA, outA);
        if (inA > outA + 1e-9) {
            return false;
        }
    }
    return true;
}

// Strict-mode passive zero-energy regenerator guard (e.g. Solar Tower heating Cold Solar Salt
// -> Hot Solar Salt with zero external reagents, zero byproducts, and zero power consumption):
// blocks unlisted passive ambient-energy collectors from bootstrapping zero-input islands in
// Strict catalytic cycle discovery while preserving real chemical/cell/powered regenerators.
bool GenerateContext::isPassiveZeroEnergyRegenerator(
    uint32_t rIdx,
    const std::optional<std::string>& powerMetricIdForStrict) {
    if (index.m_recipeMandatoryInputs[rIdx].size() != 1 ||
        index.m_recipeStaticInputs[rIdx].size() != 1 ||
        !index.m_recipeParamInputGroups[rIdx].empty()) {
        return false;
    }
    if (index.m_recipeNetStaticOutputs[rIdx].size() != 1 ||
        index.m_recipeStaticOutputs[rIdx].size() != 1 ||
        index.m_recipeNetStaticOutputs[rIdx][0] == index.m_recipeMandatoryInputs[rIdx][0]) {
        return false;
    }
    if (recipeHasAnyExtraIn(rIdx) || recipeHasAnyExtraOut(rIdx)) {
        return false;
    }
    if (auto it = passiveRegenCache.find(rIdx); it != passiveRegenCache.end()) {
        return it->second;
    }
    const gamedata::Recipe& rec = pkg->recipes[rIdx];
    bool anyVisibleMachine = false;
    bool anyMachineConsumesEnergy = false;
    for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
        if (!isMachineAllowedAndVisible(mIdx, rIdx)) {
            continue;
        }
        anyVisibleMachine = true;
        const gamedata::Profile* prof = machineProfilePtr[mIdx];
        if (prof == nullptr) continue;
        const gamedata::NodeEval ne = gamedata::evaluateNode(
            *pkg, pkg->machines[mIdx], rec, *prof, req.default_param_overrides, globals, {},
            /*collectUi=*/false, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
        if (ne.status == gamedata::EvalStatus::BLOCKED || ne.status == gamedata::EvalStatus::ERROR) {
            continue;
        }
        for (const auto& ep : ne.ports) {
            if (ep.active && ep.dir != "out" && ep.amount_per_craft > kZeroEps) {
                auto rit = index.m_resourceIdToIdx.find(ep.resource);
                if (rit != index.m_resourceIdToIdx.end() && index.isRateInvariant(rit->second)) {
                    anyMachineConsumesEnergy = true;
                    break;
                }
            }
        }
        if (!anyMachineConsumesEnergy && powerMetricIdForStrict.has_value()) {
            for (const auto& mc : ne.metric_coeffs) {
                if (mc.enabled && mc.metric_id == *powerMetricIdForStrict &&
                    std::isfinite(mc.coeff) && mc.coeff > 1e-9) {
                    anyMachineConsumesEnergy = true;
                    break;
                }
            }
        }
        if (anyMachineConsumesEnergy) break;
    }
    const bool isPassive = anyVisibleMachine && !anyMachineConsumesEnergy;
    passiveRegenCache[rIdx] = isPassive;
    return isPassive;
}

// Exact 2-phase level-synchronous Horn-clause forward BFS over CatalogIncidenceIndex:
//  - Never mutates resDist during initialization (eliminates index-order cascade bugs).
//  - Never pushes dist=0 resources into fwdQ (eliminates double-decrementing recUnmet on 2-input recipes).
//  - Tracks both m_recipeMandatoryInputs and mandatory OreDict m_recipeParamInputGroups.
//  - Propagates only net-positive static outputs (m_recipeNetStaticOutputs) + visible extra_port outputs,
//    preventing identity self-loops (e.g. Glass -> Glass) from fabricating resources at dist=1.
//  - Gates recipes whose allowed machines all require an unreached unconditional extra-port input.
//  - Supports driven conserved/net-positive catalytic cycles (1-recipe like Kovarex and 2-recipe like
//    Ca <-> CaCl2 or Empty Cell <-> Nitric Acid Cell) that strictly net-consume a reached feedstock,
//    while rejecting zero-input perpetual-motion islands.
GenerateContext::ForwardBfsResult GenerateContext::runForwardReachabilityBfs(
    const std::vector<uint8_t>& seedSupplied,
    const std::vector<uint8_t>* excludedRecs,
    uint32_t depthSlack,
    bool recordTrace,
    const std::optional<std::string>& powerMetricIdForStrict) {
    ForwardBfsResult out;
    out.resDist.assign(numRes, kInfDist);
    out.recMaxInDist.assign(numRec, 0);
    out.recReachable.assign(numRec, 0);

    std::vector<uint32_t> recUnmet(numRec, 0);
    std::vector<uint32_t> paramGroupSatMask(numRec, 0);
    std::vector<uint32_t> readyAtDist0;
    std::vector<uint32_t> oneMissingCandidates;
    std::vector<uint8_t> oneMissingQueued(numRec, 0);
    std::unordered_map<uint32_t, std::vector<uint32_t>> waitingOnExtraInput;
    std::queue<uint32_t> fwdQ;

    // Phase 1: Seed dist=0 resources (do NOT push into fwdQ; Phase 2 accounts for them directly).
    for (size_t i = 0; i < numRes; ++i) {
        if (seedSupplied[i]) {
            out.resDist[i] = 0;
        }
    }
    for (const auto& t : targets) {
        if (out.resDist[t.res_idx] == kInfDist) {
            ++out.unreachedTargets;
        }
    }

    auto recordResourceDist = [&](uint32_t outR, uint32_t outD) {
        if (out.resDist[outR] == kInfDist) {
            out.resDist[outR] = outD;
            if (isTargetRes[outR] && out.unreachedTargets > 0) {
                --out.unreachedTargets;
                out.maxTargetDist = std::max(out.maxTargetDist, outD);
            }
            fwdQ.push(outR);
        }
    };

    auto resReachedFn = [&](uint32_t ri) -> bool {
        return out.resDist[ri] != kInfDist;
    };

    auto fireRecipe = [&](uint32_t rIdx, uint32_t maxInD) {
        if (out.recReachable[rIdx]) return;
        out.recReachable[rIdx] = 1;
        out.recMaxInDist[rIdx] = maxInD;
        const uint32_t outD = maxInD + 1;
        for (uint32_t outR : index.m_recipeNetStaticOutputs[rIdx]) {
            recordResourceDist(outR, outD);
        }
        if (recipeHasAnyExtraOut(rIdx)) {
            for (const auto& ep : getRecipeExtraPorts(rIdx)) {
                if (ep.is_input) continue;
                if (isMachineAllowedAndVisible(ep.machine_idx, rIdx)) {
                    recordResourceDist(ep.res_idx, outD);
                }
            }
        }
    };

    auto allMandatoryParamGroupsSatisfied = [&](uint32_t rIdx) -> bool {
        const auto& paramGroups = index.m_recipeParamInputGroups[rIdx];
        for (size_t gi = 0; gi < paramGroups.size() && gi < 32; ++gi) {
            if (paramGroups[gi].allow_none) continue;
            if ((paramGroupSatMask[rIdx] & (1u << gi)) == 0) return false;
        }
        return true;
    };

    // Phase 2: Count unmet mandatory fixed inputs and OreDict param groups against immutable dist=0.
    std::vector<uint32_t> missingExtra;
    for (size_t r = 0; r < numRec; ++r) {
        if ((r & 8191u) == 0 && isCancelled(cancelFlag)) {
            out.cancelled = true;
            return out;
        }
        const uint32_t rIdx = static_cast<uint32_t>(r);
        if (index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx]) continue;
        if (isBlockedStrictWorldExtractor(rIdx)) continue;
        if (!index.m_visibility.isRecipeVisible(rIdx) || blacklistedRecipes[rIdx]) continue;
        if (excludedRecs != nullptr && (*excludedRecs)[rIdx]) continue;
        if (index.m_recipeNetStaticOutputs[rIdx].empty() && !recipeHasAnyExtraOut(rIdx)) {
            continue;
        }

        uint32_t unmet = 0;
        for (uint32_t inR : index.m_recipeMandatoryInputs[rIdx]) {
            if (out.resDist[inR] == kInfDist) ++unmet;
        }
        if (strictNeedsSeedForNetPosSelfLoop(rIdx)) {
            for (uint32_t sRes : index.m_recipeNetPositiveSelfLoopResources[rIdx]) {
                if (out.resDist[sRes] == kInfDist) ++unmet;
            }
        }

        const auto& paramGroups = index.m_recipeParamInputGroups[rIdx];
        uint32_t satMask = 0;
        for (size_t gi = 0; gi < paramGroups.size() && gi < 32; ++gi) {
            const auto& grp = paramGroups[gi];
            if (grp.allow_none) continue;
            bool anySeed = false;
            for (uint32_t candR : grp.candidate_res_indices) {
                if (out.resDist[candR] == 0) {
                    anySeed = true;
                    break;
                }
            }
            if (anySeed) {
                satMask |= (1u << gi);
            } else {
                ++unmet;
            }
        }
        paramGroupSatMask[rIdx] = satMask;
        recUnmet[rIdx] = unmet;

        if (unmet == 1 && index.m_recipeMandatoryInputs[rIdx].size() >= 2 &&
            allMandatoryParamGroupsSatisfied(rIdx)) {
            oneMissingQueued[rIdx] = 1;
            oneMissingCandidates.push_back(rIdx);
        } else if (unmet == 0 && isRecipeAllowed(rIdx)) {
            if (!req.auto_raw_inputs && !recipeHasBootstrapInputForStrict(rIdx)) {
                continue;
            }
            missingExtra.clear();
            if (allMachinesBlockedByExtraInputsPred(
                    rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
                for (uint32_t mRes : missingExtra) {
                    waitingOnExtraInput[mRes].push_back(rIdx);
                }
            } else {
                readyAtDist0.push_back(rIdx);
            }
        }
    }

    // Phase 3: Fire all genuinely dist=0 ready recipes, populating dist=1 resources in fwdQ.
    if (recordTrace && result.cone_trace.has_value()) {
        result.cone_trace->zero_dist_recipe_count = 0;
        result.cone_trace->zero_dist_param_only_recipe_count = 0;
        result.cone_trace->zero_dist_recipes_sample.clear();
    }
    for (uint32_t rIdx : readyAtDist0) {
        if (recordTrace && result.cone_trace.has_value()) {
            ++result.cone_trace->zero_dist_recipe_count;
            if (index.m_recipeMandatoryInputs[rIdx].empty() &&
                !index.m_recipeParamInputGroups[rIdx].empty()) {
                ++result.cone_trace->zero_dist_param_only_recipe_count;
            }
            if (result.cone_trace->zero_dist_recipes_sample.size() < 64) {
                result.cone_trace->zero_dist_recipes_sample.push_back(GeneratorConeTraceRecipe{
                    rIdx,
                    pkg->recipes[rIdx].id,
                    0,
                    index.m_recipeMandatoryInputs[rIdx].size(),
                    index.m_recipeParamInputGroups[rIdx].size(),
                    index.m_recipeStaticInputs[rIdx].size(),
                    index.m_isExtractorRecipe[rIdx] != 0,
                    index.m_isDisposalRecipe[rIdx] != 0
                });
            }
        }
        fireRecipe(rIdx, 0);
    }

    // Phase 4: Level-synchronous BFS over newly reached resources, interleaved with bounded
    // driven-catalytic-cycle waves (so closed conserved catalysts like Ca <-> CaCl2 or
    // Empty Cell <-> Nitric Acid Cell bootstrap cleanly from reached feedstocks).
    auto drainFwdQueue = [&]() -> bool {
        while (!fwdQ.empty()) {
            if (isCancelled(cancelFlag)) {
                out.cancelled = true;
                return false;
            }
            const uint32_t ri = fwdQ.front();
            fwdQ.pop();
            const uint32_t d = out.resDist[ri];
            if (out.unreachedTargets == 0 && depthSlack != kInfDist) {
                const uint32_t limitD = (out.maxTargetDist <= kInfDist - depthSlack)
                    ? (out.maxTargetDist + depthSlack)
                    : kInfDist;
                if (d > limitD) {
                    while (!fwdQ.empty()) fwdQ.pop();
                    break;
                }
            }

            // Wake recipes waiting solely on an unconditional extra-port input
            if (auto wit = waitingOnExtraInput.find(ri); wit != waitingOnExtraInput.end()) {
                std::vector<uint32_t> waiters = std::move(wit->second);
                waitingOnExtraInput.erase(wit);
                for (uint32_t rIdx : waiters) {
                    if (out.recReachable[rIdx]) continue;
                    out.recMaxInDist[rIdx] = std::max(out.recMaxInDist[rIdx], d);
                    missingExtra.clear();
                    if (allMachinesBlockedByExtraInputsPred(
                            rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
                        for (uint32_t mRes : missingExtra) {
                            waitingOnExtraInput[mRes].push_back(rIdx);
                        }
                    } else {
                        fireRecipe(rIdx, out.recMaxInDist[rIdx]);
                    }
                }
            }

            for (uint32_t rIdx : index.m_consumersOf[ri]) {
                if (recUnmet[rIdx] == 0) continue;
                bool matched = false;
                const auto& mand = index.m_recipeMandatoryInputs[rIdx];
                if (std::binary_search(mand.begin(), mand.end(), ri)) {
                    --recUnmet[rIdx];
                    matched = true;
                } else if (strictNeedsSeedForNetPosSelfLoop(rIdx)) {
                    const auto& sl = index.m_recipeNetPositiveSelfLoopResources[rIdx];
                    if (std::binary_search(sl.begin(), sl.end(), ri)) {
                        --recUnmet[rIdx];
                        matched = true;
                    }
                }
                const auto& paramGroups = index.m_recipeParamInputGroups[rIdx];
                if (!paramGroups.empty()) {
                    for (size_t gi = 0; gi < paramGroups.size() && gi < 32; ++gi) {
                        const auto& grp = paramGroups[gi];
                        if (grp.allow_none) continue;
                        const uint32_t bit = (1u << gi);
                        if ((paramGroupSatMask[rIdx] & bit) != 0) continue;
                        if (std::binary_search(grp.candidate_res_indices.begin(),
                                               grp.candidate_res_indices.end(), ri)) {
                            paramGroupSatMask[rIdx] |= bit;
                            if (recUnmet[rIdx] > 0) --recUnmet[rIdx];
                            matched = true;
                        }
                    }
                }
                if (!matched) continue;
                out.recMaxInDist[rIdx] = std::max(out.recMaxInDist[rIdx], d);
                if (recUnmet[rIdx] == 1 && !oneMissingQueued[rIdx] &&
                    mand.size() >= 2 && allMandatoryParamGroupsSatisfied(rIdx)) {
                    oneMissingQueued[rIdx] = 1;
                    oneMissingCandidates.push_back(rIdx);
                } else if (recUnmet[rIdx] == 0) {
                    if (!isRecipeAllowed(rIdx)) continue;
                    missingExtra.clear();
                    if (allMachinesBlockedByExtraInputsPred(
                            rIdx, resReachedFn, &missingExtra, /*ignoreRateInvariant=*/true)) {
                        for (uint32_t mRes : missingExtra) {
                            waitingOnExtraInput[mRes].push_back(rIdx);
                        }
                    } else {
                        fireRecipe(rIdx, out.recMaxInDist[rIdx]);
                    }
                }
            }
        }
        return true;
    };

    if (!drainFwdQueue()) {
        return out;
    }

    constexpr int kMaxCatalyticWaves = 4;
    for (int wave = 0; wave < kMaxCatalyticWaves; ++wave) {
        if (isCancelled(cancelFlag)) {
            out.cancelled = true;
            return out;
        }
        const uint32_t catLimitD = (out.unreachedTargets == 0 && depthSlack != kInfDist)
            ? ((out.maxTargetDist <= kInfDist - depthSlack) ? (out.maxTargetDist + depthSlack) : kInfDist)
            : kInfDist;

        bool anyCatalyticFired = false;
        const size_t candSnapshot = oneMissingCandidates.size();
        for (size_t ci = 0; ci < candSnapshot; ++ci) {
            const uint32_t r1 = oneMissingCandidates[ci];
            if (out.recReachable[r1] || recUnmet[r1] != 1) continue;
            if (!allMandatoryParamGroupsSatisfied(r1)) continue;
            if (!isRecipeAllowed(r1)) continue;

            const auto& mand1 = index.m_recipeMandatoryInputs[r1];
            uint32_t catRes = kInfDist;
            uint32_t unreachedCount = 0;
            uint32_t maxReachedInD = out.recMaxInDist[r1];
            bool hasNetConsumedFeedstock = false;

            for (uint32_t inR : mand1) {
                if (out.resDist[inR] == kInfDist) {
                    catRes = inR;
                    ++unreachedCount;
                } else {
                    maxReachedInD = std::max(maxReachedInD, out.resDist[inR]);
                    if (!hasNetConsumedFeedstock) {
                        double inA = 0.0, outA = 0.0;
                        staticPortInOutAmt(r1, inR, inA, outA);
                        if (inA > outA + 1e-9) {
                            hasNetConsumedFeedstock = true;
                        }
                    }
                }
            }
            if (unreachedCount != 1 || catRes == kInfDist || !hasNetConsumedFeedstock) continue;
            if (maxReachedInD > catLimitD) continue;
            if (allMachinesBlockedByExtraInputsPred(
                    r1, resReachedFn, nullptr, /*ignoreRateInvariant=*/true)) {
                continue;
            }

            double inCat1 = 0.0, outCat1 = 0.0;
            staticPortInOutAmt(r1, catRes, inCat1, outCat1);
            if (inCat1 <= kZeroEps) continue;

            // Case 1: 1-recipe driven self-loop.
            // In Strict mode, permit ONLY strictly conserved catalysts (out == in with a
            // distinct net product) so unlisted matter-duplication loops (e.g. 1 X + Mana -> 2 X)
            // cannot conjure unlisted raw items out of thin air.
            const bool case1Allowed = req.auto_raw_inputs
                ? (outCat1 >= inCat1 - 1e-9)
                : (std::abs(outCat1 - inCat1) <= 1e-9 &&
                   std::any_of(index.m_recipeNetStaticOutputs[r1].begin(),
                               index.m_recipeNetStaticOutputs[r1].end(),
                               [&](uint32_t outR) { return outR != catRes; }));
            if (case1Allowed) {
                recUnmet[r1] = 0;
                fireRecipe(r1, maxReachedInD);
                recordResourceDist(catRes, maxReachedInD + 1);
                anyCatalyticFired = true;
                continue;
            }

            // Case 2: 2-recipe driven conserved/net-positive catalytic cycle (r1 <-> r2)
            const double netInCat1 = inCat1 - outCat1;
            bool firedPair = false;
            for (uint32_t midRes : index.m_recipeNetStaticOutputs[r1]) {
                if (midRes == catRes || out.resDist[midRes] != kInfDist ||
                    index.isRateInvariant(midRes)) {
                    continue;
                }
                if (index.m_consumersOf[midRes].size() > 64) continue;

                double midIn1 = 0.0, midOut1 = 0.0;
                staticPortInOutAmt(r1, midRes, midIn1, midOut1);
                const double netOutMid1 = midOut1 - midIn1;
                if (netOutMid1 <= kZeroEps) continue;

                for (uint32_t r2 : index.m_consumersOf[midRes]) {
                    if (r2 == r1 || out.recReachable[r2]) continue;
                    if (index.m_isExtractorRecipe[r2] || index.m_isDisposalRecipe[r2]) continue;
                    if (!index.m_visibility.isRecipeVisible(r2) || blacklistedRecipes[r2]) continue;
                    if (excludedRecs != nullptr && (*excludedRecs)[r2]) continue;
                    if (!isRecipeAllowed(r2)) continue;

                    double midIn2 = 0.0, midOut2 = 0.0;
                    staticPortInOutAmt(r2, midRes, midIn2, midOut2);
                    const double netInMid2 = midIn2 - midOut2;
                    if (netInMid2 <= kZeroEps) continue;

                    double catIn2 = 0.0, catOut2 = 0.0;
                    staticPortInOutAmt(r2, catRes, catIn2, catOut2);
                    const double netOutCat2 = catOut2 - catIn2;
                    if (netOutCat2 <= kZeroEps) continue;

                    // Must close catalyst stoichiometry without net loss
                    if ((netOutMid1 / netInMid2) * netOutCat2 < netInCat1 - 1e-9) continue;
                    if (!req.auto_raw_inputs &&
                        isPassiveZeroEnergyRegenerator(r2, powerMetricIdForStrict)) {
                        continue;
                    }

                    // All other inputs of r2 must already be reached
                    bool r2InputsOk = true;
                    uint32_t maxOtherInD2 = 0;
                    const auto& mand2 = index.m_recipeMandatoryInputs[r2];
                    for (uint32_t in2 : mand2) {
                        if (in2 == midRes) continue;
                        if (out.resDist[in2] == kInfDist) {
                            r2InputsOk = false;
                            break;
                        }
                        maxOtherInD2 = std::max(maxOtherInD2, out.resDist[in2]);
                    }
                    if (!r2InputsOk) continue;

                    for (const auto& grp2 : index.m_recipeParamInputGroups[r2]) {
                        if (grp2.allow_none) continue;
                        bool anyOk = false;
                        for (uint32_t cr : grp2.candidate_res_indices) {
                            if (cr == midRes || out.resDist[cr] != kInfDist) {
                                anyOk = true;
                                if (cr != midRes) maxOtherInD2 = std::max(maxOtherInD2, out.resDist[cr]);
                                break;
                            }
                        }
                        if (!anyOk) {
                            r2InputsOk = false;
                            break;
                        }
                    }
                    if (!r2InputsOk) continue;

                    auto reachedWithMid = [&](uint32_t ri) -> bool {
                        return ri == midRes || out.resDist[ri] != kInfDist;
                    };
                    if (allMachinesBlockedByExtraInputsPred(
                            r2, reachedWithMid, nullptr, /*ignoreRateInvariant=*/true)) {
                        continue;
                    }

                    // Reject exact reverse/canceling loops (e.g. Fluid + Cell <-> Fluid Cell)
                    // and, in Strict mode, unlisted-catalyst transmutation loops whose only
                    // outputs are already-reached resources (e.g. Water -> Steam -> unlisted
                    // Ethylene -> 80x Water): require at least one net product not consumed
                    // back by the partner recipe (and genuinely new in Strict mode).
                    bool hasUsefulNetProduct = false;
                    for (uint32_t o1 : index.m_recipeNetStaticOutputs[r1]) {
                        if (o1 != midRes && !std::binary_search(mand2.begin(), mand2.end(), o1) &&
                            (req.auto_raw_inputs || out.resDist[o1] == kInfDist)) {
                            hasUsefulNetProduct = true;
                            break;
                        }
                    }
                    if (!hasUsefulNetProduct) {
                        for (uint32_t o2 : index.m_recipeNetStaticOutputs[r2]) {
                            if (o2 != catRes && !std::binary_search(mand1.begin(), mand1.end(), o2) &&
                                (req.auto_raw_inputs || out.resDist[o2] == kInfDist)) {
                                hasUsefulNetProduct = true;
                                break;
                            }
                        }
                    }
                    if (!hasUsefulNetProduct) continue;

                    // Fire driven catalytic pair (r1 -> midRes -> r2 -> catRes)
                    recUnmet[r1] = 0;
                    fireRecipe(r1, maxReachedInD);
                    const uint32_t dMid = (out.resDist[midRes] != kInfDist)
                        ? out.resDist[midRes]
                        : (maxReachedInD + 1);
                    const uint32_t maxInD2 = std::max(dMid, maxOtherInD2);
                    recUnmet[r2] = 0;
                    fireRecipe(r2, maxInD2);
                    recordResourceDist(catRes, maxInD2 + 1);
                    anyCatalyticFired = true;
                    firedPair = true;
                    break;
                }
                if (firedPair) break;
            }

            // Case 3: 3-recipe conserved carrier cycle (r1 -> mid1 -> r2 -> mid2 -> r3 -> catRes),
            // including split-return cell cycles (e.g. Empty Cell + H2 -> H2 Cell;
            // Sulfuric Light Fuel + 2 H2 Cell -> Light Fuel + 1 Empty Cell + 1 H2S Cell;
            // H2S Cell -> Empty Cell + H2S). Runs only while a target remains unreached so
            // already-feasible Strict setups do not unlock unrelated container air/mana loops.
            if (!firedPair && out.unreachedTargets > 0) {
                bool firedTriple = false;
                for (uint32_t mid1 : index.m_recipeNetStaticOutputs[r1]) {
                    if (mid1 == catRes || out.resDist[mid1] != kInfDist ||
                        index.isRateInvariant(mid1)) {
                        continue;
                    }
                    if (index.m_consumersOf[mid1].size() > 64) continue;

                    double mid1In1 = 0.0, mid1Out1 = 0.0;
                    staticPortInOutAmt(r1, mid1, mid1In1, mid1Out1);
                    const double netOutMid1 = mid1Out1 - mid1In1;
                    if (netOutMid1 <= kZeroEps) continue;

                    for (uint32_t r2 : index.m_consumersOf[mid1]) {
                        if (r2 == r1 || out.recReachable[r2]) continue;
                        if (index.m_isExtractorRecipe[r2] || index.m_isDisposalRecipe[r2]) continue;
                        if (!index.m_visibility.isRecipeVisible(r2) || blacklistedRecipes[r2]) continue;
                        if (excludedRecs != nullptr && (*excludedRecs)[r2]) continue;
                        if (!isRecipeAllowed(r2)) continue;

                        double mid1In2 = 0.0, mid1Out2 = 0.0;
                        staticPortInOutAmt(r2, mid1, mid1In2, mid1Out2);
                        const double netInMid1_2 = mid1In2 - mid1Out2;
                        if (netInMid1_2 <= kZeroEps) continue;
                        if (!req.auto_raw_inputs &&
                            isPassiveZeroEnergyRegenerator(r2, powerMetricIdForStrict)) {
                            continue;
                        }

                        bool r2InputsOk = true;
                        uint32_t maxOtherInD2 = 0;
                        const auto& mand2 = index.m_recipeMandatoryInputs[r2];
                        for (uint32_t in2 : mand2) {
                            if (in2 == mid1) continue;
                            if (out.resDist[in2] == kInfDist) {
                                r2InputsOk = false;
                                break;
                            }
                            maxOtherInD2 = std::max(maxOtherInD2, out.resDist[in2]);
                        }
                        if (!r2InputsOk) continue;
                        for (const auto& grp2 : index.m_recipeParamInputGroups[r2]) {
                            if (grp2.allow_none) continue;
                            bool anyOk = false;
                            for (uint32_t cr : grp2.candidate_res_indices) {
                                if (cr == mid1 || out.resDist[cr] != kInfDist) {
                                    anyOk = true;
                                    if (cr != mid1) maxOtherInD2 = std::max(maxOtherInD2, out.resDist[cr]);
                                    break;
                                }
                            }
                            if (!anyOk) {
                                r2InputsOk = false;
                                break;
                            }
                        }
                        if (!r2InputsOk) continue;
                        auto reachedWithMid1 = [&](uint32_t ri) -> bool {
                            return ri == mid1 || out.resDist[ri] != kInfDist;
                        };
                        if (allMachinesBlockedByExtraInputsPred(
                                r2, reachedWithMid1, nullptr, /*ignoreRateInvariant=*/true)) {
                            continue;
                        }

                        double catIn2 = 0.0, catOut2 = 0.0;
                        staticPortInOutAmt(r2, catRes, catIn2, catOut2);
                        const double netOutCat2 = std::max(0.0, catOut2 - catIn2);
                        const double k1PerR2 = netInMid1_2 / netOutMid1;
                        const double catConsumedPerR2 = k1PerR2 * netInCat1;

                        for (uint32_t mid2 : index.m_recipeNetStaticOutputs[r2]) {
                            if (mid2 == catRes || mid2 == mid1 || out.resDist[mid2] != kInfDist ||
                                index.isRateInvariant(mid2)) {
                                continue;
                            }
                            if (index.m_consumersOf[mid2].size() > 32) continue;

                            double mid2In2 = 0.0, mid2Out2 = 0.0;
                            staticPortInOutAmt(r2, mid2, mid2In2, mid2Out2);
                            const double netOutMid2 = mid2Out2 - mid2In2;
                            if (netOutMid2 <= kZeroEps) continue;

                            for (uint32_t r3 : index.m_consumersOf[mid2]) {
                                if (r3 == r1 || r3 == r2 || out.recReachable[r3]) continue;
                                if (index.m_isExtractorRecipe[r3] || index.m_isDisposalRecipe[r3]) continue;
                                if (!index.m_visibility.isRecipeVisible(r3) || blacklistedRecipes[r3]) continue;
                                if (excludedRecs != nullptr && (*excludedRecs)[r3]) continue;
                                if (!isRecipeAllowed(r3)) continue;

                                double mid2In3 = 0.0, mid2Out3 = 0.0;
                                staticPortInOutAmt(r3, mid2, mid2In3, mid2Out3);
                                const double netInMid2_3 = mid2In3 - mid2Out3;
                                if (netInMid2_3 <= kZeroEps) continue;

                                double catIn3 = 0.0, catOut3 = 0.0;
                                staticPortInOutAmt(r3, catRes, catIn3, catOut3);
                                const double netOutCat3 = catOut3 - catIn3;
                                if (netOutCat3 <= kZeroEps) continue;

                                const double catReturnedPerR2 =
                                    netOutCat2 + (netOutMid2 / netInMid2_3) * netOutCat3;
                                if (catReturnedPerR2 < catConsumedPerR2 - 1e-9) continue;
                                if (!req.auto_raw_inputs &&
                                    std::abs(catReturnedPerR2 - catConsumedPerR2) >
                                        1e-9 * std::max(1.0, catConsumedPerR2)) {
                                    continue;
                                }
                                if (!req.auto_raw_inputs &&
                                    isPassiveZeroEnergyRegenerator(r3, powerMetricIdForStrict)) {
                                    continue;
                                }

                                bool r3InputsOk = true;
                                uint32_t maxOtherInD3 = 0;
                                const auto& mand3 = index.m_recipeMandatoryInputs[r3];
                                for (uint32_t in3 : mand3) {
                                    if (in3 == mid2) continue;
                                    if (out.resDist[in3] == kInfDist) {
                                        r3InputsOk = false;
                                        break;
                                    }
                                    maxOtherInD3 = std::max(maxOtherInD3, out.resDist[in3]);
                                }
                                if (!r3InputsOk) continue;
                                for (const auto& grp3 : index.m_recipeParamInputGroups[r3]) {
                                    if (grp3.allow_none) continue;
                                    bool anyOk = false;
                                    for (uint32_t cr : grp3.candidate_res_indices) {
                                        if (cr == mid2 || out.resDist[cr] != kInfDist) {
                                            anyOk = true;
                                            if (cr != mid2) maxOtherInD3 = std::max(maxOtherInD3, out.resDist[cr]);
                                            break;
                                        }
                                    }
                                    if (!anyOk) {
                                        r3InputsOk = false;
                                        break;
                                    }
                                }
                                if (!r3InputsOk) continue;
                                auto reachedWithMid2 = [&](uint32_t ri) -> bool {
                                    return ri == mid2 || ri == mid1 || out.resDist[ri] != kInfDist;
                                };
                                if (allMachinesBlockedByExtraInputsPred(
                                        r3, reachedWithMid2, nullptr, /*ignoreRateInvariant=*/true)) {
                                    continue;
                                }

                                bool hasUsefulNetProduct = false;
                                auto checkUseful = [&](uint32_t rx) {
                                    for (uint32_t o : index.m_recipeNetStaticOutputs[rx]) {
                                        if (o != catRes && o != mid1 && o != mid2) {
                                            hasUsefulNetProduct = true;
                                            return;
                                        }
                                    }
                                };
                                checkUseful(r1);
                                if (!hasUsefulNetProduct) checkUseful(r2);
                                if (!hasUsefulNetProduct) checkUseful(r3);
                                if (!hasUsefulNetProduct) continue;

                                recUnmet[r1] = 0;
                                fireRecipe(r1, maxReachedInD);
                                const uint32_t dMid1 = (out.resDist[mid1] != kInfDist)
                                    ? out.resDist[mid1]
                                    : (maxReachedInD + 1);
                                const uint32_t maxInD2 = std::max(dMid1, maxOtherInD2);
                                recUnmet[r2] = 0;
                                fireRecipe(r2, maxInD2);
                                const uint32_t dMid2 = (out.resDist[mid2] != kInfDist)
                                    ? out.resDist[mid2]
                                    : (maxInD2 + 1);
                                const uint32_t maxInD3 = std::max(dMid2, maxOtherInD3);
                                recUnmet[r3] = 0;
                                fireRecipe(r3, maxInD3);
                                recordResourceDist(catRes, maxInD3 + 1);
                                anyCatalyticFired = true;
                                firedTriple = true;
                                break;
                            }
                            if (firedTriple) break;
                        }
                        if (firedTriple) break;
                    }
                    if (firedTriple) break;
                }
            }
        }

        if (!anyCatalyticFired) break;
        if (!drainFwdQueue()) {
            return out;
        }
    }

    if (recordTrace && result.cone_trace.has_value()) {
        result.cone_trace->max_target_dist = out.maxTargetDist;
        result.cone_trace->unreached_targets_in_fwd_bfs = out.unreachedTargets;
        result.cone_trace->target_dists.clear();
        for (const auto& t : targets) {
            const bool reached = (out.resDist[t.res_idx] != kInfDist);
            result.cone_trace->target_dists.push_back(GeneratorConeTraceTargetDist{
                t.res_id,
                reached ? out.resDist[t.res_idx] : 0u,
                reached
            });
        }
    }
    return out;
}

namespace {

struct LargeConeTierConfig {
    size_t spineFanout = kLargeConeSpineFanout;
    size_t perResFanout = kLargeConePerResFanout;
    size_t altBudget = kLargeConeAlternateBudget;
    uint32_t depthSlack = 4;
    uint32_t altDistSlack = 0; // Phase B allows producers with maxInDist <= myD + altDistSlack
};

constexpr LargeConeTierConfig kLargeConeTiers[] = {
    {kLargeConeSpineFanout, kLargeConePerResFanout, kLargeConeAlternateBudget, 4, 1},
    {12, 48, 4000, kInfDist, 2},
    {32, 128, 10000, kInfDist, 3},
};

} // namespace

// ----------------------------------------------------------------------------
// 0. Validate Request, Resolve Targets, Inputs, and Blacklist
// ----------------------------------------------------------------------------
bool GenerateContext::validateAndResolveRequest() {
    if (!pkg) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "No game data package provided.";
        finalizeTiming();
        return false;
    }
    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return false;
    }

    numRes = pkg->resources.size();
    numRec = pkg->recipes.size();
    numMach = pkg->machines.size();
    result.stats.total_pack_recipes = numRec;
    displayUnit = req.display_rate_unit.value_or(pkg->units.default_rate);

    if (req.objective == GeneratorObjectiveKind::MinimizeMetric) {
        if (req.objective_metric_id.empty() || !index.isLinearMetric(req.objective_metric_id)) {
            result.status = GeneratorStatus::InvalidRequest;
            result.error_message = req.objective_metric_id.empty()
                ? "MinimizeMetric objective requires a linear metric ID."
                : ("Metric '" + req.objective_metric_id +
                   "' is not a linear (per_machine/per_craft) metric and cannot be minimized.");
            finalizeTiming();
            return false;
        }
    } else if (req.objective == GeneratorObjectiveKind::CustomWeighted &&
               req.weights.metric_weight > 0.0 &&
               !req.objective_metric_id.empty() &&
               !index.isLinearMetric(req.objective_metric_id)) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "Metric '" + req.objective_metric_id +
                               "' is not a linear (per_machine/per_craft) metric.";
        finalizeTiming();
        return false;
    }

    targetSlotByRes.clear();
    targets.clear();
    isTargetRes.assign(numRes, 0);
    isFixedTargetRes.assign(numRes, 0);
    isCoProductTargetRes.assign(numRes, 0);

    for (const auto& tspec : req.targets) {
        const std::string resolvedId = pkg->resolveResourceId(tspec.resource_id);
        auto it = index.m_resourceIdToIdx.find(resolvedId);
        if (it == index.m_resourceIdToIdx.end()) {
            result.status = GeneratorStatus::InvalidRequest;
            result.error_message = "Unknown target resource: '" + tspec.resource_id + "'.";
            finalizeTiming();
            return false;
        }
        const bool isCoProd = (tspec.mode == GeneratorTargetMode::CoProduct);
        double rate = 0.0;
        if (!isCoProd) {
            rate = tspec.canonical_rate_per_s;
            if ((!std::isfinite(rate) || rate <= 0.0) && !tspec.rate_expr.empty()) {
                if (auto parsed = evaluateRateExprToCanonical(*pkg, resolvedId, tspec.rate_expr, tspec.rate_unit)) {
                    rate = *parsed;
                }
            }
            if (!std::isfinite(rate) || rate <= kZeroEps) {
                result.status = GeneratorStatus::InvalidRequest;
                result.error_message = "Target resource '" + resolvedId + "' must have a positive rate.";
                finalizeTiming();
                return false;
            }
        }

        const uint32_t resIdx = it->second;
        auto slotIt = targetSlotByRes.find(resIdx);
        if (slotIt == targetSlotByRes.end()) {
            targetSlotByRes[resIdx] = targets.size();
            targets.push_back(ResolvedTarget{
                resIdx, resolvedId, rate, isCoProd ? std::string{} : tspec.rate_expr,
                tspec.rate_unit, isCoProd ? 0u : 1u, tspec.mode
            });
            isTargetRes[resIdx] = 1;
            if (isCoProd) {
                isCoProductTargetRes[resIdx] = 1;
            } else {
                isFixedTargetRes[resIdx] = 1;
            }
        } else {
            auto& existing = targets[slotIt->second];
            if (!isCoProd) {
                if (existing.mode == GeneratorTargetMode::CoProduct) {
                    existing.mode = GeneratorTargetMode::Fixed;
                    existing.rate_per_s = rate;
                    existing.single_rate_expr = tspec.rate_expr;
                    existing.single_rate_unit = tspec.rate_unit;
                    existing.spec_count = 1;
                    isCoProductTargetRes[resIdx] = 0;
                    isFixedTargetRes[resIdx] = 1;
                } else {
                    existing.rate_per_s += rate;
                    existing.single_rate_expr.clear();
                    ++existing.spec_count;
                }
            }
        }
    }

    fixedTargetCount = 0;
    size_t coProductTargetCount = 0;
    for (const auto& t : targets) {
        if (t.mode == GeneratorTargetMode::Fixed) ++fixedTargetCount;
        else ++coProductTargetCount;
    }
    hasCoProductTargets = (coProductTargetCount > 0);

    if (targets.empty()) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "At least one desired output target with a positive rate is required.";
        finalizeTiming();
        return false;
    }

    std::sort(targets.begin(), targets.end(), [](const ResolvedTarget& a, const ResolvedTarget& b) {
        return a.res_idx < b.res_idx;
    });

    // Blacklist bitmasks
    blacklistedRecipes.assign(numRec, 0);
    blacklistedMachines.assign(numMach, 0);
    std::vector<uint8_t> blacklistedInputs(numRes, 0);

    for (const auto& entry : req.blacklist) {
        switch (entry.kind) {
            case GeneratorBlacklistKind::Recipe: {
                const std::string rid = pkg->resolveRecipeId(entry.id);
                auto it = pkg->recipe_index.find(rid);
                if (it != pkg->recipe_index.end()) {
                    blacklistedRecipes[it->second] = 1;
                }
                break;
            }
            case GeneratorBlacklistKind::Machine: {
                const std::string mid = pkg->resolveMachineId(entry.id);
                auto it = pkg->machine_index.find(mid);
                if (it != pkg->machine_index.end()) {
                    blacklistedMachines[it->second] = 1;
                }
                break;
            }
            case GeneratorBlacklistKind::ResourceInput: {
                const std::string rid = pkg->resolveResourceId(entry.id);
                auto it = index.m_resourceIdToIdx.find(rid);
                if (it != index.m_resourceIdToIdx.end()) {
                    blacklistedInputs[it->second] = 1;
                }
                break;
            }
        }
    }

    // Effective available inputs I (populated after eligibility cache init so auto_raw_inputs
    // respects active picker_filters and machine/recipe blacklists on extractor-backed raws).
    availInput.assign(numRes, 0);
    inputUnlimited.assign(numRes, 0);
    disabledInput.assign(numRes, 0);
    inputCap.assign(numRes, 0.0);
    inputCustomWeight.assign(numRes, std::nullopt);
    userInputSpec.assign(numRes, nullptr);

    // Preferred machine lookup
    preferredMachineRank.clear();
    preferredMachineRank.reserve(preferredMachines.size());
    for (size_t i = 0; i < preferredMachines.size(); ++i) {
        preferredMachineRank.emplace(preferredMachines[i], i);
    }

    // Precompute dense per-machine visibility, profile pointers, preferred rank, and extra-port metadata
    machineProfilePtr.assign(numMach, nullptr);
    machineVisFast.assign(numMach, 0);
    machinePrefRank.assign(numMach, std::numeric_limits<size_t>::max());
    machineExtraInMeta.assign(numMach, MachineExtraInMeta{});
    for (size_t mi = 0; mi < numMach; ++mi) {
        const gamedata::Machine& mach = pkg->machines[mi];
        if (auto pit = preferredMachineRank.find(mach.id); pit != preferredMachineRank.end()) {
            machinePrefRank[mi] = pit->second;
        }
        const gamedata::Profile* prof = pkg->findProfile(mach.profile);
        machineProfilePtr[mi] = prof;
        if (!blacklistedMachines[mi] &&
            (index.m_visibility.all_visible || index.m_visibility.isMachineVisible(mi))) {
            if (prof == nullptr || !prof->recipe_visible_if.is_present) {
                machineVisFast[mi] = 1;
            } else if (prof->recipe_visible_if.is_literal) {
                machineVisFast[mi] = prof->recipe_visible_if.literal_value ? 1 : 0;
            } else {
                machineVisFast[mi] = 2;
            }
        }
        if (prof != nullptr && !prof->extra_ports.empty()) {
            MachineExtraInMeta meta;
            meta.has_extra_ports = true;
            for (const auto& epDef : prof->extra_ports) {
                if (epDef.dir == "out") continue;
                const bool isUncond = boolOrExprIsUnconditionallyTrue(epDef.enabled);
                if (epDef.resource.has_value()) {
                    auto rit = index.m_resourceIdToIdx.find(*epDef.resource);
                    if (rit != index.m_resourceIdToIdx.end()) {
                        meta.fixed_res_indices.push_back(rit->second);
                        if (isUncond) {
                            meta.uncond_fixed_res_indices.push_back(rit->second);
                        }
                    }
                } else if (isUncond && epDef.resource_param.has_value()) {
                    const gamedata::ParameterDef* pdef = pkg->findParameter(*epDef.resource_param);
                    if (pdef != nullptr && !pdef->allow_none && !pdef->candidate_resources.empty()) {
                        std::vector<uint32_t> group;
                        group.reserve(pdef->candidate_resources.size());
                        for (const std::string& cid : pdef->candidate_resources) {
                            auto rit = index.m_resourceIdToIdx.find(cid);
                            if (rit != index.m_resourceIdToIdx.end()) {
                                group.push_back(rit->second);
                            }
                        }
                        if (!group.empty()) {
                            meta.uncond_param_groups.push_back(std::move(group));
                        }
                    }
                }
            }
            sortUnique(meta.fixed_res_indices);
            machineExtraInMeta[mi] = std::move(meta);
        }
    }

    // Lazy recipe eligibility cache (avoids evaluating picker_filters on untouched 200k recipes)
    recipeStatusCache.assign(numRec, RecipeRejectReason::Unknown);
    recipeFilterBlockLabel.clear();

    if (req.auto_raw_inputs) {
        for (uint32_t resIdx : index.m_naturalRawResources) {
            // If this resource is classified as natural raw via extractor recipes (e.g. bees,
            // fluid drilling rigs, mob crushers, mass fabricators), require at least one
            // extractor to pass active picker_filters and machine/recipe blacklists with an
            // allowed zero-input extractor machine. Skip this gate for pack-declared "raw": true
            // resources (e.g. Water, Air) which are inherently ambient raw inputs even when
            // higher-tier extractor machines are hidden or blacklisted.
            const auto& exts = index.m_extractorsOf[resIdx];
            if (!exts.empty() && !index.isExplicitRaw(resIdx)) {
                bool anyAllowedExt = false;
                for (uint32_t extIdx : exts) {
                    if (hasAllowedZeroInputExtractorMachine(extIdx)) {
                        anyAllowedExt = true;
                        break;
                    }
                }
                if (!anyAllowedExt) {
                    continue;
                }
            }
            // Never satisfy a user target with an implicit auto-raw ResourceSource when allowed
            // non-extractor crafting recipes can synthesize it (while include_extractor_nodes
            // already suppresses ResourceSource via useExtractorOnly in Stage D).
            if (isTargetRes[resIdx] && !req.include_extractor_nodes) {
                bool hasAllowedNonExtProducer = false;
                for (uint32_t pIdx : index.m_producersOf[resIdx]) {
                    if (!index.m_isExtractorRecipe[pIdx] && isRecipeAllowed(pIdx)) {
                        hasAllowedNonExtProducer = true;
                        break;
                    }
                }
                if (hasAllowedNonExtProducer) {
                    continue;
                }
            }
            availInput[resIdx] = 1;
            inputUnlimited[resIdx] = 1;
            inputCap[resIdx] = std::numeric_limits<double>::infinity();
        }
    }

    for (const auto& inp : req.inputs) {
        const std::string resolvedId = pkg->resolveResourceId(inp.resource_id);
        auto it = index.m_resourceIdToIdx.find(resolvedId);
        if (it == index.m_resourceIdToIdx.end()) {
            continue;
        }
        const uint32_t resIdx = it->second;
        userInputSpec[resIdx] = &inp;

        double cap = inp.canonical_limit_per_s;
        if (inp.enabled && !inp.unlimited && (!std::isfinite(cap) || cap <= 0.0) && !inp.limit_expr.empty()) {
            if (auto parsed = evaluateRateExprToCanonical(*pkg, resolvedId, inp.limit_expr, inp.limit_unit)) {
                cap = *parsed;
            }
        }

        if (!inp.enabled || (!inp.unlimited && (!std::isfinite(cap) || cap <= kZeroEps))) {
            availInput[resIdx] = 0;
            inputUnlimited[resIdx] = 0;
            disabledInput[resIdx] = 1;
            inputCap[resIdx] = 0.0;
        } else {
            availInput[resIdx] = 1;
            disabledInput[resIdx] = 0;
            inputUnlimited[resIdx] = inp.unlimited ? 1 : 0;
            inputCap[resIdx] = inp.unlimited ? std::numeric_limits<double>::infinity() : cap;
            inputCustomWeight[resIdx] = inp.custom_cost_weight;
        }
    }

    for (size_t i = 0; i < numRes; ++i) {
        if (blacklistedInputs[i]) {
            availInput[i] = 0;
            inputUnlimited[i] = 0;
            disabledInput[i] = 1;
            inputCap[i] = 0.0;
        }
    }

    bool hasFiniteCappedInput = false;
    for (size_t i = 0; i < numRes; ++i) {
        if (!isCoProductTargetRes[i] && availInput[i] && !inputUnlimited[i] &&
            std::isfinite(inputCap[i]) && inputCap[i] > kZeroEps) {
            hasFiniteCappedInput = true;
            break;
        }
    }
    if (fixedTargetCount == 0 && !hasFiniteCappedInput) {
        result.status = GeneratorStatus::InvalidRequest;
        result.error_message = "Auto (co-product) targets require at least one Fixed target or a finite capped input.";
        finalizeTiming();
        return false;
    }

    forbidExcessRes.assign(numRes, 0);
    for (const std::string& rid : req.forbid_excess_resources) {
        auto it = index.m_resourceIdToIdx.find(pkg->resolveResourceId(rid));
        if (it != index.m_resourceIdToIdx.end()) {
            forbidExcessRes[it->second] = 1;
        }
    }

    return true;
}

RecipeRejectReason GenerateContext::checkRecipeEligibility(uint32_t rIdx) {
    RecipeRejectReason& cached = recipeStatusCache[rIdx];
    if (cached != RecipeRejectReason::Unknown) {
        return cached;
    }
    const gamedata::Recipe& rec = pkg->recipes[rIdx];
    if (!index.m_visibility.isRecipeVisible(rIdx)) {
        cached = RecipeRejectReason::HiddenByGlobal;
        return cached;
    }
    if (blacklistedRecipes[rIdx]) {
        cached = RecipeRejectReason::BlacklistedRecipe;
        return cached;
    }
    bool anyVisibleMachine = false;
    bool anyNonBlacklistedVisibleMachine = false;
    for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
        if (!blacklistedMachines[mIdx]) {
            if (isMachineAllowedAndVisible(mIdx, rIdx)) {
                anyVisibleMachine = true;
                anyNonBlacklistedVisibleMachine = true;
                break;
            }
        } else if (!anyVisibleMachine &&
                   (index.m_visibility.all_visible ||
                    (index.m_visibility.isMachineVisible(mIdx) &&
                     gamedata::isMachineVisibleForRecipe(
                         *pkg, index.m_visibility, globals, mIdx, machineProfilePtr[mIdx], rec)))) {
            anyVisibleMachine = true;
        }
    }
    if (!anyVisibleMachine || !anyNonBlacklistedVisibleMachine) {
        cached = RecipeRejectReason::NoAllowedMachine;
        return cached;
    }
    if (!req.picker_filters.empty()) {
        std::string blockLabel;
        if (!evalRecipePickerFilters(*pkg, rec, req.picker_filters, globals, &blockLabel)) {
            recipeFilterBlockLabel[rIdx] = std::move(blockLabel);
            cached = RecipeRejectReason::FilteredByPicker;
            return cached;
        }
    }
    cached = RecipeRejectReason::Allowed;
    return cached;
}

bool GenerateContext::isRecipeAllowed(uint32_t rIdx) {
    return checkRecipeEligibility(rIdx) == RecipeRejectReason::Allowed;
}

bool GenerateContext::hasAllowedZeroInputExtractorMachine(uint32_t rIdx) const {
    if (!isRecipeAllowedConst(rIdx)) return false;
    const auto& extMachs = index.m_extractorMachines[rIdx];
    if (extMachs.empty()) return false;
    for (uint32_t mIdx : extMachs) {
        if (isMachineAllowedAndVisible(mIdx, rIdx)) {
            return true;
        }
    }
    return false;
}

bool GenerateContext::isExtractorAllowedFor(uint32_t rIdx, uint32_t resIdx) {
    if (!req.include_extractor_nodes) return false;
    if (disabledInput[resIdx]) return false;
    if (!availInput[resIdx] && !(req.auto_raw_inputs && isTargetRes[resIdx])) return false;
    return isRecipeAllowed(rIdx);
}

// Block zero-static-input world extractors (e.g. Crop Farms, Ore Drills) in Strict mode
// so ambient fluids cannot conjure unlisted raw resources, EXCEPT when the user explicitly
// enabled an extra-port output via `default_param_overrides` (e.g. Eye of Harmony failed
// spacetime craft) or when the recipe directly produces a target from non-ambient listed
// extra-port inputs (e.g. Mindustry Erekir Reinforced Pump consuming Hydrogen for Slag).
bool GenerateContext::isBlockedStrictWorldExtractor(uint32_t rIdx) const {
    if (req.auto_raw_inputs || req.include_extractor_nodes) return false;
    if (rIdx >= index.m_isStrictWorldExtractor.size() || index.m_isStrictWorldExtractor[rIdx] == 0) {
        return false;
    }
    if (!hasOverrideExtraPorts.empty() && hasOverrideExtraPorts[rIdx] &&
        rIdx < overrideRecHasExtraOut.size() && overrideRecHasExtraOut[rIdx] != 0) {
        return false;
    }
    bool producesTargetDirectly = false;
    for (uint32_t outRes : index.m_recipeStaticOutputs[rIdx]) {
        if (isTargetRes[outRes]) {
            producesTargetDirectly = true;
            break;
        }
    }
    if (!producesTargetDirectly) {
        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
            if (!ep.is_input && isTargetRes[ep.res_idx]) {
                producesTargetDirectly = true;
                break;
            }
        }
    }
    if (producesTargetDirectly) {
        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
            if (ep.is_input && !index.isRateInvariant(ep.res_idx) &&
                !index.isExplicitRaw(ep.res_idx) && hasExternalSupply(ep.res_idx)) {
                return false;
            }
        }
    }
    return true;
}

// Check whether all allowed machines of rIdx require an active non-energy (or any, when
// !ignoreRateInvariant) extra-port input that is currently unavailable according to `resAvailFn`.
// Uses default-evaluated (or param-override-evaluated) extra_ports plus unconditional profile extra_ports.
bool GenerateContext::allMachinesBlockedByExtraInputsPred(
    uint32_t rIdx,
    ResPredRef resAvailFn,
    std::vector<uint32_t>* outMissingExtra,
    bool ignoreRateInvariant) const {
    if (!recipeHasAnyExtraIn(rIdx)) return false;
    const auto& eps = getRecipeExtraPorts(rIdx);
    bool anyMachineSurvives = false;
    std::vector<uint32_t> localMissing;
    for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
        if (!isMachineAllowedAndVisible(mIdx, rIdx)) {
            continue;
        }
        const MachineExtraInMeta& meta = machineExtraInMeta[mIdx];
        if (!meta.has_extra_ports) {
            anyMachineSurvives = true;
            break;
        }
        bool machineBlocked = false;
        // 1. Check default-evaluated active extra_port inputs for FIXED-resource extra_ports
        for (const auto& ep : eps) {
            if (!ep.is_input || !ep.from_default_eval || ep.machine_idx != mIdx) continue;
            if (ignoreRateInvariant && index.isRateInvariant(ep.res_idx)) continue;
            if (!std::binary_search(
                    meta.fixed_res_indices.begin(), meta.fixed_res_indices.end(), ep.res_idx)) {
                continue;
            }
            if (!resAvailFn(ep.res_idx)) {
                machineBlocked = true;
                if (outMissingExtra != nullptr) {
                    localMissing.push_back(ep.res_idx);
                }
                break;
            }
        }
        // 2. Also check unconditional profile extra_port inputs (covers resource_param choices)
        if (!machineBlocked) {
            for (uint32_t resIdx : meta.uncond_fixed_res_indices) {
                if (ignoreRateInvariant && index.isRateInvariant(resIdx)) continue;
                if (!resAvailFn(resIdx)) {
                    machineBlocked = true;
                    if (outMissingExtra != nullptr) {
                        localMissing.push_back(resIdx);
                    }
                    break;
                }
            }
        }
        if (!machineBlocked) {
            for (const auto& group : meta.uncond_param_groups) {
                bool anyCandProd = false;
                for (uint32_t resIdx : group) {
                    if ((ignoreRateInvariant && index.isRateInvariant(resIdx)) || resAvailFn(resIdx)) {
                        anyCandProd = true;
                        break;
                    }
                }
                if (!anyCandProd) {
                    machineBlocked = true;
                    if (outMissingExtra != nullptr) {
                        localMissing.insert(localMissing.end(), group.begin(), group.end());
                    }
                    break;
                }
            }
        }
        if (!machineBlocked) {
            anyMachineSurvives = true;
            break;
        }
    }
    if (!anyMachineSurvives && outMissingExtra != nullptr) {
        sortUnique(localMissing);
        *outMissingExtra = std::move(localMissing);
    }
    return !anyMachineSurvives;
}

void GenerateContext::recipeOutputsForCone(uint32_t rIdx, std::vector<uint32_t>& outResList) const {
    outResList.clear();
    for (uint32_t outRes : index.m_recipeStaticOutputs[rIdx]) {
        outResList.push_back(outRes);
    }
    for (const auto& ep : getRecipeExtraPorts(rIdx)) {
        if (!ep.is_input && !blacklistedMachines[ep.machine_idx]) {
            outResList.push_back(ep.res_idx);
        }
    }
    sortUnique(outResList);
}

// ----------------------------------------------------------------------------
// 1. Stage B Pass 1 — Initial Backward BFS & Seed Initialization
// ----------------------------------------------------------------------------
bool GenerateContext::runInitialBackwardBfs() {
    tPruneStart = absl::Now();

    inBackRes.assign(numRes, 0);
    inBackRec.assign(numRec, 0);
    backConeResources.clear();
    backConeRecipes.clear();
    passiveRegenCache.clear();
    std::queue<uint32_t> bfsQueue;

    auto enqueueBackRes = [&](uint32_t resIdx) {
        if (!inBackRes[resIdx]) {
            inBackRes[resIdx] = 1;
            backConeResources.push_back(resIdx);
            bfsQueue.push(resIdx);
        }
    };

    for (const auto& t : targets) {
        enqueueBackRes(t.res_idx);
    }

    auto enqueueRecipeInputs = [&](uint32_t rIdx) {
        for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
            enqueueBackRes(inRes);
        }
        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
            if (!ep.is_input) continue;
            if (blacklistedMachines[ep.machine_idx]) continue;
            enqueueBackRes(ep.res_idx);
        }
    };

    // Pass 1: Backward BFS from targets with GTNH Hub Stop Rule.
    // If unconstrained BFS exceeds kUnconstrainedConeThreshold (e.g. GTNH 225k pack with mega-hubs
    // like Empty Cell / Essentia / Steel Ingot), switch seamlessly to forward-distance-guided,
    // hub-capped 2-phase expansion so generation stays interactive (< 1 s).
    largeConeMode = false;
    while (!bfsQueue.empty()) {
        if (isCancelled(cancelFlag)) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return false;
        }
        if (backConeRecipes.size() > kUnconstrainedConeThreshold) {
            largeConeMode = true;
            break;
        }
        const uint32_t resIdx = bfsQueue.front();
        bfsQueue.pop();

        const bool isUnlimitedNoCustomWeight =
            availInput[resIdx] && inputUnlimited[resIdx] && !inputCustomWeight[resIdx].has_value();

        // GTNH Hub Stop Rule: unlimited natural raw resources (non-targets) stop backward expansion
        if (!isTargetRes[resIdx] && req.auto_raw_inputs && index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
            if (req.include_extractor_nodes) {
                // Expand only extractors of this raw resource, not thousands of byproduct recipes
                for (uint32_t extIdx : index.m_extractorsOf[resIdx]) {
                    if (!inBackRec[extIdx] && isExtractorAllowedFor(extIdx, resIdx)) {
                        inBackRec[extIdx] = 1;
                        backConeRecipes.push_back(extIdx);
                        enqueueRecipeInputs(extIdx);
                    }
                }
            }
            continue;
        }

        // Unlimited ready intermediate (non-target): skips upstream crafting completely
        if (!isTargetRes[resIdx] && !index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
            continue;
        }

        for (uint32_t rIdx : getProducersOf(resIdx)) {
            if (inBackRec[rIdx]) continue;
            if (index.m_isExtractorRecipe[rIdx]) {
                if (!isExtractorAllowedFor(rIdx, resIdx)) continue;
            } else {
                if (!isRecipeAllowed(rIdx)) continue;
            }
            inBackRec[rIdx] = 1;
            backConeRecipes.push_back(rIdx);
            enqueueRecipeInputs(rIdx);
            if (backConeRecipes.size() > kUnconstrainedConeThreshold) {
                largeConeMode = true;
                break;
            }
        }
    }

    result.stats.large_cone_mode = largeConeMode;
    if (result.cone_trace.has_value()) {
        result.cone_trace->large_cone_mode = largeConeMode;
    }

    maxWidenTiers = largeConeMode ? 3 : 1;
    widenTier = 0;
    fwdUnreachedTargets = 0;

    seedAllSupplied.assign(numRes, 0);
    seedExtractableSupplied.assign(numRes, 0);
    seedUnlimitedSupplied.assign(numRes, 0);
    hasAnyFiniteInputCap = false;
    hasAnyOrphanSeed = false;
    for (size_t i = 0; i < numRes; ++i) {
        const uint32_t ri = static_cast<uint32_t>(i);
        if (hasExternalSupply(ri)) {
            seedAllSupplied[ri] = 1;
            if (isOrphanNonExtractableRaw(ri)) {
                hasAnyOrphanSeed = true;
            } else {
                seedExtractableSupplied[ri] = 1;
            }
            if (inputUnlimited[ri]) {
                seedUnlimitedSupplied[ri] = 1;
            } else {
                hasAnyFiniteInputCap = true;
            }
        }
    }

    excludedLargeConeRecipes.assign(numRec, 0);
    totalBlockedEvalPruned = 0;
    priorTierFailedInLp = false;
    stableEvalCache.clear();

    accumPruneMs = absl::ToDoubleMilliseconds(absl::Now() - tPruneStart);
    return true;
}

// ----------------------------------------------------------------------------
// 1b. Stage B Widening Pass — Stratified Hub Expansion, Pass 2/2b, Tier 1, Pass 3
// ----------------------------------------------------------------------------
StageFlow GenerateContext::runWideningConePass() {
    const absl::Time tTierPruneStart = absl::Now();
    fwdUnreachedTargets = 0;
    const std::optional<std::string> powerMetricIdForStrict = index.primaryPowerMetricId();

    if (largeConeMode) {
        const auto& tierCfg = kLargeConeTiers[widenTier];
        const std::vector<uint8_t>* exclPtr = (widenTier > 0) ? &excludedLargeConeRecipes : nullptr;
        // Prefer extractable/user-listed seeds first so depth-1 orphan non-extractable shortcuts
        // (e.g. GTNH Plastic Fuel Can or Ruthenium Turbine Blade) cannot collapse resDist and
        // crowd genuine extractable production chains out of the large cone.
        ForwardBfsResult fwd;
        const bool tryExtractableFirst =
            hasAnyOrphanSeed && !(widenTier + 1 == maxWidenTiers && priorTierFailedInLp);
        if (tryExtractableFirst) {
            fwd = runForwardReachabilityBfs(
                seedExtractableSupplied, exclPtr, tierCfg.depthSlack,
                /*recordTrace=*/true, powerMetricIdForStrict);
            if (fwd.cancelled) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return StageFlow::ReturnEarly;
            }
        }
        if (!tryExtractableFirst || fwd.unreachedTargets > 0) {
            fwd = runForwardReachabilityBfs(
                seedAllSupplied, exclPtr, tierCfg.depthSlack,
                /*recordTrace=*/true, powerMetricIdForStrict);
        }
        if (fwd.cancelled) {
            result.status = GeneratorStatus::Cancelled;
            finalizeTiming();
            return StageFlow::ReturnEarly;
        }
        fwdUnreachedTargets = fwd.unreachedTargets;
        const auto& resDist = fwd.resDist;
        const auto& recMaxInDist = fwd.recMaxInDist;
        const auto& recReachable = fwd.recReachable;

        if (result.cone_trace.has_value()) {
            result.cone_trace->widening_tier = widenTier;
            result.cone_trace->stratified_hub_resources = 0;
            result.cone_trace->blocked_eval_pruned_recipes = totalBlockedEvalPruned;
        }

        // Reset backward cone containers and run 2-phase guided stratified hub expansion
        std::fill(inBackRes.begin(), inBackRes.end(), 0);
        std::fill(inBackRec.begin(), inBackRec.end(), 0);
        backConeResources.clear();
        backConeRecipes.clear();

        std::vector<uint8_t> expandedRes(numRes, 0);
        std::unordered_map<uint32_t, uint64_t> recipeFamilyCache;
        recipeFamilyCache.reserve(1024);
        size_t stratifiedHubResources = 0;

        auto getRecipeFamilyKey = [&](uint32_t rIdx) -> uint64_t {
            if (auto it = recipeFamilyCache.find(rIdx); it != recipeFamilyCache.end()) {
                return it->second;
            }
            const gamedata::Recipe& rec = pkg->recipes[rIdx];
            uint64_t key = 0;
            if (rec.category.has_value() && !rec.category->empty()) {
                key = (1ULL << 63) | fnv1aHash64(*rec.category);
            } else {
                for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
                    if (isMachineAllowedAndVisible(mIdx, rIdx)) {
                        key = static_cast<uint64_t>(mIdx) + 1ULL;
                        break;
                    }
                }
            }
            recipeFamilyCache.emplace(rIdx, key);
            return key;
        };

        struct RecipeRankMeta {
            uint64_t familyKey = 0;
            uint32_t primaryIn = std::numeric_limits<uint32_t>::max();
            double totalInNorm = 0.0;
            double totalOutNorm = 0.0;
            uint8_t nonExt = 0;
        };
        std::unordered_map<uint32_t, RecipeRankMeta> recipeRankMetaCache;
        recipeRankMetaCache.reserve(2048);

        auto getRecipeRankMeta = [&](uint32_t rIdx) -> const RecipeRankMeta& {
            auto it = recipeRankMetaCache.find(rIdx);
            if (it != recipeRankMetaCache.end()) {
                return it->second;
            }
            RecipeRankMeta meta;
            meta.familyKey = getRecipeFamilyKey(rIdx);
            for (uint32_t inR : index.m_recipeStaticInputs[rIdx]) {
                if (index.isNaturalRaw(inR) && !index.isExplicitRaw(inR) &&
                    index.packHasExtractors() && index.extractorsOf(inR).empty()) {
                    meta.nonExt = 1;
                    break;
                }
            }
            for (uint32_t i = index.m_staticOutOffset[rIdx], end = index.m_staticOutOffset[rIdx + 1]; i < end; ++i) {
                const auto& e = index.m_staticOutEntries[i];
                meta.totalOutNorm += e.amount * resourceNormWeight(e.res_idx);
            }
            double bestInMass = -1.0;
            for (uint32_t i = index.m_staticInOffset[rIdx], end = index.m_staticInOffset[rIdx + 1]; i < end; ++i) {
                const auto& e = index.m_staticInEntries[i];
                const double w = e.amount * resourceNormWeight(e.res_idx);
                meta.totalInNorm += w;
                if (w > bestInMass) {
                    bestInMass = w;
                    meta.primaryIn = e.res_idx;
                }
            }
            return recipeRankMetaCache.emplace(rIdx, meta).first->second;
        };

        struct RankedProd {
            uint32_t rIdx = 0;
            uint64_t familyKey = 0;
            uint32_t primaryInRes = std::numeric_limits<uint32_t>::max();
            uint32_t maxInDist = 0;
            uint32_t sumInDist = 0;
            double yieldScore = 0.0;
            double speedScore = 0.0;
            int16_t yieldBucket = -32000;
            uint8_t distBucket = 0;
            uint8_t isPrimaryOut = 1;
            uint8_t nonExtRaw = 0;
            uint8_t multiOut = 0;
            uint8_t inCount = 0;
        };

        auto qualityCmp = [](const RankedProd& a, const RankedProd& b) {
            if (a.nonExtRaw != b.nonExtRaw) return a.nonExtRaw < b.nonExtRaw;
            if (a.isPrimaryOut != b.isPrimaryOut) return a.isPrimaryOut > b.isPrimaryOut;
            if (a.distBucket != b.distBucket) return a.distBucket < b.distBucket;
            if (a.maxInDist != b.maxInDist) return a.maxInDist < b.maxInDist;
            if (a.yieldBucket != b.yieldBucket) return a.yieldBucket > b.yieldBucket;
            if (a.inCount != b.inCount) return a.inCount < b.inCount;
            if (a.sumInDist != b.sumInDist) return a.sumInDist < b.sumInDist;
            return a.rIdx < b.rIdx;
        };

        auto collectRankedProducers = [&](uint32_t resIdx,
                                          uint32_t myD,
                                          uint32_t maxAllowedInDist,
                                          size_t cap,
                                          const std::vector<uint32_t>& dists,
                                          const std::vector<uint32_t>& maxInDists,
                                          const std::vector<uint8_t>& reachFlags,
                                          std::vector<RankedProd>& out,
                                          bool skipExisting = true,
                                          bool stratified = true) {
            out.clear();
            if (cap == 0) return;

            std::vector<RankedProd> pool;
            const auto& prods = getProducersOf(resIdx);
            pool.reserve(std::min<size_t>(prods.size(), 256));

            const double targetResNorm = resourceNormWeight(resIdx);
            for (uint32_t rIdx : prods) {
                if ((skipExisting && inBackRec[rIdx]) || index.m_isExtractorRecipe[rIdx]) continue;
                if (!reachFlags[rIdx]) continue;
                const uint32_t mInD = maxInDists[rIdx];
                if (mInD > maxAllowedInDist) continue;

                uint32_t sumD = 0;
                for (uint32_t inR : index.m_recipeStaticInputs[rIdx]) {
                    if (dists[inR] < kInfDist) sumD += dists[inR];
                }

                const RecipeRankMeta& meta = getRecipeRankMeta(rIdx);
                const gamedata::Recipe& rec = pkg->recipes[rIdx];
                double outAmtNorm = 0.0;
                for (uint32_t i = index.m_staticOutOffset[rIdx], end = index.m_staticOutOffset[rIdx + 1]; i < end; ++i) {
                    const auto& e = index.m_staticOutEntries[i];
                    if (e.res_idx == resIdx) {
                        outAmtNorm = e.amount * targetResNorm;
                        break;
                    }
                }
                const double totalOutNorm = meta.totalOutNorm;
                const double totalInNorm = meta.totalInNorm;
                const uint32_t primaryIn = meta.primaryIn;
                const uint8_t nonExt = meta.nonExt;

                const bool isExtraOrParamOut = (outAmtNorm <= kZeroEps);
                const double outShare = (!isExtraOrParamOut && totalOutNorm > kZeroEps)
                    ? (outAmtNorm / totalOutNorm)
                    : 0.5;
                const uint8_t isPrimOut = (isExtraOrParamOut || outShare >= 0.15) ? 1 : 0;
                const double yScore = !isExtraOrParamOut
                    ? (outAmtNorm / std::max(1e-6, totalInNorm))
                    : 0.0;
                const double sScore = !isExtraOrParamOut
                    ? (outAmtNorm / std::max(1e-3, rec.time_raw))
                    : 0.0;
                const int16_t yBucket = (yScore > 1e-12 && std::isfinite(yScore))
                    ? static_cast<int16_t>(std::clamp(std::floor(std::log2(yScore) * 2.0), -1000.0, 1000.0))
                    : static_cast<int16_t>(-32000);
                const uint8_t dBucket = (mInD < myD) ? 0 : ((mInD == myD) ? 1 : 2);

                pool.push_back(RankedProd{
                    rIdx,
                    meta.familyKey,
                    primaryIn,
                    mInD,
                    sumD,
                    yScore,
                    sScore,
                    yBucket,
                    dBucket,
                    isPrimOut,
                    nonExt,
                    static_cast<uint8_t>(index.m_recipeNetStaticOutputs[rIdx].size() > 1 ? 1 : 0),
                    static_cast<uint8_t>(std::min<size_t>(255, index.m_recipeStaticInputs[rIdx].size()))
                });
            }

            if (pool.size() <= cap) {
                std::sort(pool.begin(), pool.end(), qualityCmp);
                out = std::move(pool);
                return;
            }

            if (!stratified || cap <= 1) {
                std::partial_sort(pool.begin(), pool.begin() + cap, pool.end(), qualityCmp);
                pool.resize(cap);
                out = std::move(pool);
                return;
            }

            // Stratified hub selection: prevents a single machine family, single-output set,
            // or shallow 1-hop shortcuts from crowding out industrial chains (e.g. Distillation
            // Tower, Oil Cracker, Electrolysis, EBF) on high-fanout GTNH hub resources.
            ++stratifiedHubResources;
            std::vector<uint8_t> picked(pool.size(), 0);
            out.reserve(cap);

            auto pickIdx = [&](size_t idx) {
                if (idx < pool.size() && !picked[idx] && out.size() < cap) {
                    picked[idx] = 1;
                    out.push_back(pool[idx]);
                }
            };

            // 1. Reserve deduplicated Global Champion slots (extractable routes only)
            if (cap >= 4) {
                // Yield champion (highest target-per-input ratio among primary producers)
                size_t bestYield = pool.size();
                for (size_t i = 0; i < pool.size(); ++i) {
                    const auto& c = pool[i];
                    if (c.nonExtRaw != 0 || !c.isPrimaryOut || c.yieldScore <= 0.0) continue;
                    if (bestYield == pool.size() ||
                        c.yieldScore > pool[bestYield].yieldScore * (1.0 + 1e-6) ||
                        (std::abs(c.yieldScore - pool[bestYield].yieldScore) <= 1e-6 * std::max(1.0, c.yieldScore) &&
                         qualityCmp(c, pool[bestYield]))) {
                        bestYield = i;
                    }
                }
                pickIdx(bestYield);

                // Speed champion (highest static target throughput per second)
                size_t bestSpeed = pool.size();
                for (size_t i = 0; i < pool.size(); ++i) {
                    if (picked[i]) continue;
                    const auto& c = pool[i];
                    if (c.nonExtRaw != 0 || !c.isPrimaryOut || c.speedScore <= 0.0) continue;
                    if (bestSpeed == pool.size() ||
                        c.speedScore > pool[bestSpeed].speedScore * (1.0 + 1e-6) ||
                        (std::abs(c.speedScore - pool[bestSpeed].speedScore) <= 1e-6 * std::max(1.0, c.speedScore) &&
                         qualityCmp(c, pool[bestSpeed]))) {
                        bestSpeed = i;
                    }
                }
                pickIdx(bestSpeed);

                // Multi-output champion (guarantees distillation / cracking / electrolysis representation)
                size_t bestMulti = pool.size();
                for (size_t i = 0; i < pool.size(); ++i) {
                    if (picked[i]) continue;
                    const auto& c = pool[i];
                    if (c.nonExtRaw != 0 || c.multiOut == 0) continue;
                    if (bestMulti == pool.size() || qualityCmp(c, pool[bestMulti])) {
                        bestMulti = i;
                    }
                }
                pickIdx(bestMulti);

                // Deeper-chain champion (guarantees >=myD industrial chains survive shallow shortcuts)
                if (maxAllowedInDist >= myD) {
                    size_t bestDeep = pool.size();
                    for (size_t i = 0; i < pool.size(); ++i) {
                        if (picked[i]) continue;
                        const auto& c = pool[i];
                        if (c.nonExtRaw != 0 || c.distBucket == 0 || !c.isPrimaryOut) continue;
                        if (bestDeep == pool.size() ||
                            c.yieldScore > pool[bestDeep].yieldScore * (1.0 + 1e-6) ||
                            (std::abs(c.yieldScore - pool[bestDeep].yieldScore) <= 1e-6 * std::max(1.0, c.yieldScore) &&
                             qualityCmp(c, pool[bestDeep]))) {
                            bestDeep = i;
                        }
                    }
                    pickIdx(bestDeep);
                }
            }

            // 2. Partition remaining candidates into (nonExtRaw, familyKey, multiOut) strata
            //    and round-robin with within-stratum primary-input diversity.
            struct Stratum {
                uint8_t nonExtRaw = 0;
                uint64_t familyKey = 0;
                uint8_t multiOut = 0;
                std::vector<size_t> members;
                std::unordered_set<uint32_t> usedPrimaryIns;
                size_t cursor = 0;
            };
            std::map<std::tuple<uint8_t, uint64_t, uint8_t>, size_t> stratumMap;
            std::vector<Stratum> strata;
            for (size_t i = 0; i < pool.size(); ++i) {
                if (picked[i]) continue;
                const auto skey = std::make_tuple(pool[i].nonExtRaw, pool[i].familyKey, pool[i].multiOut);
                auto [it, inserted] = stratumMap.emplace(skey, strata.size());
                if (inserted) {
                    Stratum s;
                    s.nonExtRaw = pool[i].nonExtRaw;
                    s.familyKey = pool[i].familyKey;
                    s.multiOut = pool[i].multiOut;
                    strata.push_back(std::move(s));
                }
                strata[it->second].members.push_back(i);
            }

            for (auto& st : strata) {
                std::sort(st.members.begin(), st.members.end(), [&](size_t a, size_t b) {
                    return qualityCmp(pool[a], pool[b]);
                });
            }
            std::sort(strata.begin(), strata.end(), [&](const Stratum& a, const Stratum& b) {
                if (a.nonExtRaw != b.nonExtRaw) return a.nonExtRaw < b.nonExtRaw;
                return qualityCmp(pool[a.members.front()], pool[b.members.front()]);
            });

            // Round-robin extractable strata first, then orphan-raw strata if slots remain
            for (uint8_t passNonExt = 0; passNonExt <= 1 && out.size() < cap; ++passNonExt) {
                bool progress = true;
                while (progress && out.size() < cap) {
                    progress = false;
                    for (auto& st : strata) {
                        if (out.size() >= cap) break;
                        if (st.nonExtRaw != passNonExt) continue;
                        while (st.cursor < st.members.size() && picked[st.members[st.cursor]]) {
                            ++st.cursor;
                        }
                        if (st.cursor >= st.members.size()) continue;

                        // Prefer the highest-ranked unpicked member with a fresh primary input
                        size_t chosenPos = st.members.size();
                        for (size_t pos = st.cursor; pos < st.members.size(); ++pos) {
                            const size_t idx = st.members[pos];
                            if (picked[idx]) continue;
                            const uint32_t pIn = pool[idx].primaryInRes;
                            if (pIn == std::numeric_limits<uint32_t>::max() ||
                                st.usedPrimaryIns.count(pIn) == 0) {
                                chosenPos = pos;
                                break;
                            }
                        }
                        if (chosenPos == st.members.size()) {
                            chosenPos = st.cursor;
                        }
                        const size_t chosenIdx = st.members[chosenPos];
                        pickIdx(chosenIdx);
                        if (pool[chosenIdx].primaryInRes != std::numeric_limits<uint32_t>::max()) {
                            st.usedPrimaryIns.insert(pool[chosenIdx].primaryInRes);
                        }
                        if (chosenPos == st.cursor) {
                            ++st.cursor;
                        }
                        progress = true;
                    }
                }
            }
        };

        auto shouldStopExpansionAt = [&](uint32_t resIdx) -> bool {
            const bool isUnlimitedNoCustomWeight =
                availInput[resIdx] && inputUnlimited[resIdx] && !inputCustomWeight[resIdx].has_value();
            if (!isTargetRes[resIdx] && req.auto_raw_inputs && index.isNaturalRaw(resIdx) &&
                isUnlimitedNoCustomWeight) {
                return true;
            }
            if (!isTargetRes[resIdx] && !index.isNaturalRaw(resIdx) && isUnlimitedNoCustomWeight) {
                return true;
            }
            return false;
        };

        std::vector<RankedProd> ranked;
        ranked.reserve(128);

        // Phase A: Guaranteed-reachable shortest-path spine (strictly decreasing resDist DAG)
        std::queue<uint32_t> spineQ;
        auto pushSpineRes = [&](uint32_t resIdx) {
            if (!inBackRes[resIdx]) {
                inBackRes[resIdx] = 1;
                backConeResources.push_back(resIdx);
            }
            if (!expandedRes[resIdx]) {
                expandedRes[resIdx] = 1;
                spineQ.push(resIdx);
            }
        };
        for (const auto& t : targets) {
            pushSpineRes(t.res_idx);
        }
        while (!spineQ.empty()) {
            const uint32_t resIdx = spineQ.front();
            spineQ.pop();
            if (shouldStopExpansionAt(resIdx)) continue;
            const uint32_t myD = resDist[resIdx];
            if (myD == 0 || myD == kInfDist) continue;

            collectRankedProducers(resIdx, myD, myD - 1, tierCfg.spineFanout,
                                   resDist, recMaxInDist, recReachable, ranked);
            for (const auto& rp : ranked) {
                if (inBackRec[rp.rIdx]) continue;
                inBackRec[rp.rIdx] = 1;
                backConeRecipes.push_back(rp.rIdx);
                for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                    pushSpineRes(inR);
                }
                for (const auto& ep : getRecipeExtraPorts(rp.rIdx)) {
                    if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                        pushSpineRes(ep.res_idx);
                    }
                }
            }
        }

        // Phase B: Bounded alternate expansion (allows tierCfg.altDistSlack depth slack)
        // Seed with all Phase A spine resources (targets first in BFS order) so intermediate
        // hub resources are expanded even when the target itself has <= spineFanout recipes.
        std::vector<uint8_t> altExpanded(numRes, 0);
        std::queue<uint32_t> altQ;
        for (uint32_t resIdx : backConeResources) {
            if (!altExpanded[resIdx]) {
                altExpanded[resIdx] = 1;
                altQ.push(resIdx);
            }
        }
        while (!altQ.empty() && backConeRecipes.size() < tierCfg.altBudget) {
            if (isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return StageFlow::ReturnEarly;
            }
            const uint32_t resIdx = altQ.front();
            altQ.pop();
            if (shouldStopExpansionAt(resIdx)) continue;
            const uint32_t myD = resDist[resIdx];
            if (myD == kInfDist) continue;

            const uint32_t altMaxD = (myD <= kInfDist - tierCfg.altDistSlack)
                ? (myD + tierCfg.altDistSlack)
                : kInfDist;
            collectRankedProducers(resIdx, myD, altMaxD, tierCfg.perResFanout,
                                   resDist, recMaxInDist, recReachable, ranked);
            for (const auto& rp : ranked) {
                if (backConeRecipes.size() >= tierCfg.altBudget) break;
                if (inBackRec[rp.rIdx]) continue;
                inBackRec[rp.rIdx] = 1;
                backConeRecipes.push_back(rp.rIdx);
                for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                    if (!inBackRes[inR]) {
                        inBackRes[inR] = 1;
                        backConeResources.push_back(inR);
                    }
                    if (!altExpanded[inR]) {
                        altExpanded[inR] = 1;
                        altQ.push(inR);
                    }
                }
                for (const auto& ep : getRecipeExtraPorts(rp.rIdx)) {
                    if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                        if (!inBackRes[ep.res_idx]) {
                            inBackRes[ep.res_idx] = 1;
                            backConeResources.push_back(ep.res_idx);
                        }
                        if (!altExpanded[ep.res_idx]) {
                            altExpanded[ep.res_idx] = 1;
                            altQ.push(ep.res_idx);
                        }
                    }
                }
            }
        }

        // Spine completion: ensure every newly introduced non-raw input from Phase B has a live
        // shortest-path producer chain to available inputs so alternates are not orphaned.
        for (size_t i = 0; i < backConeResources.size(); ++i) {
            const uint32_t resIdx = backConeResources[i];
            if (!expandedRes[resIdx]) {
                expandedRes[resIdx] = 1;
                spineQ.push(resIdx);
            }
        }
        while (!spineQ.empty()) {
            const uint32_t resIdx = spineQ.front();
            spineQ.pop();
            if (shouldStopExpansionAt(resIdx)) continue;
            const uint32_t myD = resDist[resIdx];
            if (myD == 0 || myD == kInfDist) continue;

            collectRankedProducers(resIdx, myD, myD - 1, /*cap=*/1,
                                   resDist, recMaxInDist, recReachable, ranked,
                                   /*skipExisting=*/true, /*stratified=*/false);
            for (const auto& rp : ranked) {
                if (inBackRec[rp.rIdx]) continue;
                inBackRec[rp.rIdx] = 1;
                backConeRecipes.push_back(rp.rIdx);
                for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                    pushSpineRes(inR);
                }
                for (const auto& ep : getRecipeExtraPorts(rp.rIdx)) {
                    if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                        pushSpineRes(ep.res_idx);
                    }
                }
            }
        }

        // Capped-input monotonicity union: when a prior tier failed in Stage D LP and any
        // available input has a finite cap, run an auxiliary forward BFS over UNLIMITED inputs
        // only and union its shortest-path spines for all targets and capped inputs. This
        // guarantees adding a small capped input can never starve unlimited-input fallback paths.
        if (widenTier > 0 && priorTierFailedInLp && hasAnyFiniteInputCap) {
            ForwardBfsResult unlimFwd = runForwardReachabilityBfs(
                seedUnlimitedSupplied, exclPtr, kInfDist,
                /*recordTrace=*/false, powerMetricIdForStrict);
            if (unlimFwd.cancelled) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return StageFlow::ReturnEarly;
            }
            std::vector<uint8_t> unlimExpanded(numRes, 0);
            std::queue<uint32_t> unlimQ;
            auto pushUnlimRes = [&](uint32_t resIdx) {
                if (!inBackRes[resIdx]) {
                    inBackRes[resIdx] = 1;
                    backConeResources.push_back(resIdx);
                }
                if (!unlimExpanded[resIdx]) {
                    unlimExpanded[resIdx] = 1;
                    unlimQ.push(resIdx);
                }
            };
            for (const auto& t : targets) {
                pushUnlimRes(t.res_idx);
            }
            for (size_t i = 0; i < numRes; ++i) {
                const uint32_t ri = static_cast<uint32_t>(i);
                if (availInput[ri] && !inputUnlimited[ri] && unlimFwd.resDist[ri] < kInfDist) {
                    pushUnlimRes(ri);
                }
            }
            while (!unlimQ.empty()) {
                const uint32_t resIdx = unlimQ.front();
                unlimQ.pop();
                if (shouldStopExpansionAt(resIdx)) continue;
                const uint32_t myD = unlimFwd.resDist[resIdx];
                if (myD == 0 || myD == kInfDist) continue;
                collectRankedProducers(resIdx, myD, myD - 1, tierCfg.spineFanout,
                                       unlimFwd.resDist, unlimFwd.recMaxInDist,
                                       unlimFwd.recReachable, ranked, /*skipExisting=*/false,
                                       /*stratified=*/true);
                for (const auto& rp : ranked) {
                    if (!inBackRec[rp.rIdx]) {
                        inBackRec[rp.rIdx] = 1;
                        backConeRecipes.push_back(rp.rIdx);
                    }
                    for (uint32_t inR : index.m_recipeStaticInputs[rp.rIdx]) {
                        pushUnlimRes(inR);
                    }
                    for (const auto& ep : getRecipeExtraPorts(rp.rIdx)) {
                        if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                            pushUnlimRes(ep.res_idx);
                        }
                    }
                }
            }
        }

        if (result.cone_trace.has_value()) {
            result.cone_trace->stratified_hub_resources = stratifiedHubResources;
        }

        // Attach allowed extractors for any natural raw resources in the cone when requested
        if (req.include_extractor_nodes) {
            const size_t nConeResSnapshot = backConeResources.size();
            for (size_t i = 0; i < nConeResSnapshot; ++i) {
                const uint32_t resIdx = backConeResources[i];
                if (!index.isNaturalRaw(resIdx)) continue;
                for (uint32_t extIdx : index.m_extractorsOf[resIdx]) {
                    if (!inBackRec[extIdx] && isExtractorAllowedFor(extIdx, resIdx)) {
                        inBackRec[extIdx] = 1;
                        backConeRecipes.push_back(extIdx);
                    }
                }
            }
        }
    }

    result.stats.backward_cone_recipes = backConeRecipes.size();

    // Pass 2: Co-Inductive Dead-End Pruning (Greatest Fixed Point on Backward Cone)
    // Preserves steady-state self-loops (Kovarex) and catalytic cycles while pruning 100% of
    // dead-end branches rooted at disabled/blacklisted/missing resources.
    aliveRec.assign(numRec, 0);
    for (uint32_t rIdx : backConeRecipes) {
        aliveRec[rIdx] = 1;
    }

    std::vector<uint32_t> aliveProducerCount(numRes, 0);
    std::unordered_map<uint32_t, std::vector<uint32_t>> coneConsumers;
    coneConsumers.reserve(backConeResources.size());

    std::vector<uint32_t> tmpOuts;
    for (uint32_t rIdx : backConeRecipes) {
        const auto outs = recipeOutputsSpan(rIdx, tmpOuts);
        for (uint32_t outRes : outs) {
            ++aliveProducerCount[outRes];
        }
        for (uint32_t inRes : index.m_recipeMandatoryInputs[rIdx]) {
            coneConsumers[inRes].push_back(rIdx);
        }
        if (strictNeedsSeedForNetPosSelfLoop(rIdx)) {
            for (uint32_t sRes : index.m_recipeNetPositiveSelfLoopResources[rIdx]) {
                coneConsumers[sRes].push_back(rIdx);
            }
        }
        for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
            if (grp.allow_none) continue;
            for (uint32_t candRes : grp.candidate_res_indices) {
                coneConsumers[candRes].push_back(rIdx);
            }
        }
        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
            if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                coneConsumers[ep.res_idx].push_back(rIdx);
            }
        }
    }
    for (auto& [_, vec] : coneConsumers) {
        sortUnique(vec);
    }

    producible.assign(numRes, 0);
    std::queue<uint32_t> deadQueue;
    for (uint32_t resIdx : backConeResources) {
        if (hasExternalSupply(resIdx) || aliveProducerCount[resIdx] > 0) {
            producible[resIdx] = 1;
        } else {
            deadQueue.push(resIdx);
        }
    }

    // Check whether all allowed machines of rIdx unconditionally require an unproducible extra-port input
    auto allMachinesBlockedByExtraInputs = [&](uint32_t rIdx) -> bool {
        return allMachinesBlockedByExtraInputsPred(
            rIdx,
            [&](uint32_t ri) { return producible[ri] != 0; },
            nullptr,
            /*ignoreRateInvariant=*/false);
    };

    while (!deadQueue.empty()) {
        const uint32_t deadRes = deadQueue.front();
        deadQueue.pop();

        auto cit = coneConsumers.find(deadRes);
        if (cit == coneConsumers.end()) continue;

        for (uint32_t rIdx : cit->second) {
            if (!aliveRec[rIdx]) continue;
            bool kill = false;

            const auto& mand = index.m_recipeMandatoryInputs[rIdx];
            if (std::binary_search(mand.begin(), mand.end(), deadRes)) {
                kill = true;
            }
            if (!kill) {
                for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
                    if (grp.allow_none) continue;
                    bool anyProd = false;
                    for (uint32_t candRes : grp.candidate_res_indices) {
                        if (producible[candRes]) {
                            anyProd = true;
                            break;
                        }
                    }
                    if (!anyProd) {
                        kill = true;
                        break;
                    }
                }
            }
            if (!kill && allMachinesBlockedByExtraInputs(rIdx)) {
                kill = true;
            }

            if (kill) {
                aliveRec[rIdx] = 0;
                const auto outs = recipeOutputsSpan(rIdx, tmpOuts);
                for (uint32_t outRes : outs) {
                    if (aliveProducerCount[outRes] > 0) {
                        --aliveProducerCount[outRes];
                    }
                    if (aliveProducerCount[outRes] == 0 && !hasExternalSupply(outRes) && producible[outRes]) {
                        producible[outRes] = 0;
                        deadQueue.push(outRes);
                    }
                }
            }
        }
    }

    std::vector<uint32_t> forwardConeRecipes;
    for (uint32_t rIdx : backConeRecipes) {
        if (aliveRec[rIdx]) {
            forwardConeRecipes.push_back(rIdx);
        }
    }

    // Pass 2b (Strict-Mode Zero-Input Loop Guard):
    // When auto_raw_inputs is OFF (Strict listed-only mode), Pass 2's greatest-fixed-point
    // pruning can still preserve disconnected zero-input perpetual-motion islands (e.g.
    // Botania mana/coal conjuration, GTNH fertilia->water->fertilia crop loops, or free
    // Solar/Geothermal generators). Run forward-bootstrap reachability strictly from the
    // user's listed external inputs (preserving self-loops like Kovarex and self-powered
    // energy loops like Oil Berry -> Fuel -> EU) and prune any unbootstrapped island recipes.
    size_t strictPrunedRecipes = 0;
    if (!req.auto_raw_inputs && !forwardConeRecipes.empty()) {
        std::vector<uint8_t> bootRes(numRes, 0);
        std::vector<uint8_t> bootRec(numRec, 0);
        std::queue<uint32_t> bootQ;
        for (uint32_t resIdx : backConeResources) {
            if (hasExternalSupply(resIdx)) {
                bootRes[resIdx] = 1;
            }
        }
        auto bootResPred = [&](uint32_t ri) -> bool { return bootRes[ri] != 0; };
        auto isStrictBootReady = [&](uint32_t rIdx) -> bool {
            if (isBlockedStrictWorldExtractor(rIdx)) {
                return false;
            }
            if (!recipeHasBootstrapInputForStrict(rIdx)) {
                // Allow explicit extractors only if user enabled include_extractor_nodes AND
                // listed the extracted resource as an available input.
                if (req.include_extractor_nodes && index.m_isExtractorRecipe[rIdx]) {
                    bool anyListedOut = false;
                    recipeOutputsForCone(rIdx, tmpOuts);
                    for (uint32_t outRes : tmpOuts) {
                        if (hasExternalSupply(outRes)) {
                            anyListedOut = true;
                            break;
                        }
                    }
                    if (!anyListedOut) return false;
                } else {
                    return false;
                }
            }
            for (uint32_t inRes : index.m_recipeMandatoryInputs[rIdx]) {
                if (!bootRes[inRes]) return false;
            }
            if (strictNeedsSeedForNetPosSelfLoop(rIdx)) {
                for (uint32_t sRes : index.m_recipeNetPositiveSelfLoopResources[rIdx]) {
                    if (!bootRes[sRes]) return false;
                }
            }
            for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
                if (grp.allow_none) continue;
                bool anyOk = false;
                for (uint32_t candRes : grp.candidate_res_indices) {
                    if (bootRes[candRes]) {
                        anyOk = true;
                        break;
                    }
                }
                if (!anyOk) return false;
            }
            if (allMachinesBlockedByExtraInputsPred(
                    rIdx, bootResPred, nullptr, /*ignoreRateInvariant=*/true)) {
                return false;
            }
            return true;
        };

        auto fireStrictBoot = [&](uint32_t rIdx) {
            if (bootRec[rIdx]) return;
            bootRec[rIdx] = 1;
            recipeOutputsForCone(rIdx, tmpOuts);
            for (uint32_t outRes : tmpOuts) {
                if (!bootRes[outRes]) {
                    bootRes[outRes] = 1;
                    bootQ.push(outRes);
                }
            }
        };

        auto drainBootQ = [&]() {
            while (!bootQ.empty()) {
                const uint32_t ri = bootQ.front();
                bootQ.pop();
                auto cit = coneConsumers.find(ri);
                if (cit == coneConsumers.end()) continue;
                for (uint32_t rIdx : cit->second) {
                    if (!aliveRec[rIdx] || bootRec[rIdx]) continue;
                    if (isStrictBootReady(rIdx)) {
                        fireStrictBoot(rIdx);
                    }
                }
            }
        };

        for (uint32_t rIdx : forwardConeRecipes) {
            if (isStrictBootReady(rIdx)) {
                fireStrictBoot(rIdx);
            }
        }
        drainBootQ();

        // Driven catalytic cycle waves in Strict mode: allow 1-recipe self-loops (Kovarex) and
        // 2-recipe conserved/net-positive catalytic cycles (e.g. Ca <-> CaCl2, Empty Cell <->
        // Nitric Acid Cell) that strictly net-consume an already-bootstrapped feedstock, while
        // still pruning 100% of zero-input perpetual-motion islands.
        constexpr int kMaxStrictCatalyticWaves = 4;
        for (int wave = 0; wave < kMaxStrictCatalyticWaves; ++wave) {
            bool anyFired = false;
            for (uint32_t r1 : forwardConeRecipes) {
                if (!aliveRec[r1] || bootRec[r1]) continue;
                if (index.m_isExtractorRecipe[r1] || index.m_isDisposalRecipe[r1]) continue;
                const auto& mand1 = index.m_recipeMandatoryInputs[r1];
                if (mand1.size() < 2) continue;

                // All mandatory param groups of r1 must be satisfied
                bool paramsOk = true;
                for (const auto& grp : index.m_recipeParamInputGroups[r1]) {
                    if (grp.allow_none) continue;
                    bool anyOk = false;
                    for (uint32_t cr : grp.candidate_res_indices) {
                        if (bootRes[cr]) {
                            anyOk = true;
                            break;
                        }
                    }
                    if (!anyOk) {
                        paramsOk = false;
                        break;
                    }
                }
                if (!paramsOk) continue;

                uint32_t catRes = kInfDist;
                uint32_t missingCount = 0;
                bool hasNetConsumedFeedstock = false;
                for (uint32_t inR : mand1) {
                    if (!bootRes[inR]) {
                        catRes = inR;
                        ++missingCount;
                    } else if (!hasNetConsumedFeedstock) {
                        double inA = 0.0, outA = 0.0;
                        staticPortInOutAmt(r1, inR, inA, outA);
                        if (inA > outA + 1e-9) {
                            hasNetConsumedFeedstock = true;
                        }
                    }
                }
                if (missingCount != 1 || catRes == kInfDist || !hasNetConsumedFeedstock) continue;
                if (allMachinesBlockedByExtraInputsPred(
                        r1, bootResPred, nullptr, /*ignoreRateInvariant=*/true)) {
                    continue;
                }

                double inCat1 = 0.0, outCat1 = 0.0;
                staticPortInOutAmt(r1, catRes, inCat1, outCat1);
                if (inCat1 <= kZeroEps) continue;

                // Case 1: 1-recipe driven self-loop (strict mode: conserved catalysts only, no matter duplication)
                const bool case1StrictAllowed =
                    std::abs(outCat1 - inCat1) <= 1e-9 &&
                    std::any_of(index.m_recipeNetStaticOutputs[r1].begin(),
                                index.m_recipeNetStaticOutputs[r1].end(),
                                [&](uint32_t outR) { return outR != catRes; });
                if (case1StrictAllowed) {
                    fireStrictBoot(r1);
                    if (!bootRes[catRes]) {
                        bootRes[catRes] = 1;
                        bootQ.push(catRes);
                    }
                    anyFired = true;
                    continue;
                }

                // Case 2: 2-recipe driven catalytic cycle within alive cone recipes
                const double netInCat1 = inCat1 - outCat1;
                bool firedPair = false;
                for (uint32_t midRes : index.m_recipeNetStaticOutputs[r1]) {
                    if (midRes == catRes || bootRes[midRes] || index.isRateInvariant(midRes)) continue;
                    auto cit = coneConsumers.find(midRes);
                    if (cit == coneConsumers.end()) continue;

                    double midIn1 = 0.0, midOut1 = 0.0;
                    staticPortInOutAmt(r1, midRes, midIn1, midOut1);
                    const double netOutMid1 = midOut1 - midIn1;
                    if (netOutMid1 <= kZeroEps) continue;

                    for (uint32_t r2 : cit->second) {
                        if (r2 == r1 || !aliveRec[r2] || bootRec[r2]) continue;
                        if (index.m_isExtractorRecipe[r2] || index.m_isDisposalRecipe[r2]) continue;

                        double midIn2 = 0.0, midOut2 = 0.0;
                        staticPortInOutAmt(r2, midRes, midIn2, midOut2);
                        const double netInMid2 = midIn2 - midOut2;
                        if (netInMid2 <= kZeroEps) continue;

                        double catIn2 = 0.0, catOut2 = 0.0;
                        staticPortInOutAmt(r2, catRes, catIn2, catOut2);
                        const double netOutCat2 = catOut2 - catIn2;
                        if (netOutCat2 <= kZeroEps) continue;

                        if ((netOutMid1 / netInMid2) * netOutCat2 < netInCat1 - 1e-9) continue;
                        if (isPassiveZeroEnergyRegenerator(r2, powerMetricIdForStrict)) continue;

                        bool r2Ok = true;
                        const auto& mand2 = index.m_recipeMandatoryInputs[r2];
                        for (uint32_t in2 : mand2) {
                            if (in2 != midRes && !bootRes[in2]) {
                                r2Ok = false;
                                break;
                            }
                        }
                        if (!r2Ok) continue;
                        for (const auto& grp2 : index.m_recipeParamInputGroups[r2]) {
                            if (grp2.allow_none) continue;
                            bool anyOk = false;
                            for (uint32_t cr : grp2.candidate_res_indices) {
                                if (cr == midRes || bootRes[cr]) {
                                    anyOk = true;
                                    break;
                                }
                            }
                            if (!anyOk) {
                                r2Ok = false;
                                break;
                            }
                        }
                        if (!r2Ok) continue;

                        auto bootWithMid = [&](uint32_t ri) -> bool {
                            return ri == midRes || bootRes[ri] != 0;
                        };
                        if (allMachinesBlockedByExtraInputsPred(
                                r2, bootWithMid, nullptr, /*ignoreRateInvariant=*/true)) {
                            continue;
                        }

                        bool hasUsefulNetProduct = false;
                        for (uint32_t o1 : index.m_recipeNetStaticOutputs[r1]) {
                            if (o1 != midRes && !std::binary_search(mand2.begin(), mand2.end(), o1) &&
                                !bootRes[o1]) {
                                hasUsefulNetProduct = true;
                                break;
                            }
                        }
                        if (!hasUsefulNetProduct) {
                            for (uint32_t o2 : index.m_recipeNetStaticOutputs[r2]) {
                                if (o2 != catRes && !std::binary_search(mand1.begin(), mand1.end(), o2) &&
                                    !bootRes[o2]) {
                                    hasUsefulNetProduct = true;
                                    break;
                                }
                            }
                        }
                        if (!hasUsefulNetProduct) continue;

                        fireStrictBoot(r1);
                        fireStrictBoot(r2);
                        if (!bootRes[catRes]) {
                            bootRes[catRes] = 1;
                            bootQ.push(catRes);
                        }
                        anyFired = true;
                        firedPair = true;
                        break;
                    }
                    if (firedPair) break;
                }

                // Case 3: 3-recipe strictly conserved carrier cycle within alive cone recipes
                // (fallback only when at least one target is not yet bootstrapped, with fanout caps)
                bool anyTargetUnbooted = false;
                if (!firedPair) {
                    for (const auto& t : targets) {
                        if (!bootRes[t.res_idx]) {
                            anyTargetUnbooted = true;
                            break;
                        }
                    }
                }
                if (!firedPair && anyTargetUnbooted) {
                    bool firedTriple = false;
                    for (uint32_t mid1 : index.m_recipeNetStaticOutputs[r1]) {
                        if (mid1 == catRes || bootRes[mid1] || index.isRateInvariant(mid1)) continue;
                        auto cit1 = coneConsumers.find(mid1);
                        if (cit1 == coneConsumers.end() || cit1->second.size() > 64) continue;

                        double mid1In1 = 0.0, mid1Out1 = 0.0;
                        staticPortInOutAmt(r1, mid1, mid1In1, mid1Out1);
                        const double netOutMid1 = mid1Out1 - mid1In1;
                        if (netOutMid1 <= kZeroEps) continue;

                        for (uint32_t r2 : cit1->second) {
                            if (r2 == r1 || !aliveRec[r2] || bootRec[r2]) continue;
                            if (index.m_isExtractorRecipe[r2] || index.m_isDisposalRecipe[r2]) continue;

                            double mid1In2 = 0.0, mid1Out2 = 0.0;
                            staticPortInOutAmt(r2, mid1, mid1In2, mid1Out2);
                            const double netInMid1_2 = mid1In2 - mid1Out2;
                            if (netInMid1_2 <= kZeroEps) continue;
                            if (isPassiveZeroEnergyRegenerator(r2, powerMetricIdForStrict)) continue;

                            bool r2Ok = true;
                            for (uint32_t in2 : index.m_recipeMandatoryInputs[r2]) {
                                if (in2 != mid1 && !bootRes[in2]) {
                                    r2Ok = false;
                                    break;
                                }
                            }
                            if (!r2Ok) continue;
                            for (const auto& grp2 : index.m_recipeParamInputGroups[r2]) {
                                if (grp2.allow_none) continue;
                                bool anyOk = false;
                                for (uint32_t cr : grp2.candidate_res_indices) {
                                    if (cr == mid1 || bootRes[cr]) {
                                        anyOk = true;
                                        break;
                                    }
                                }
                                if (!anyOk) {
                                    r2Ok = false;
                                    break;
                                }
                            }
                            if (!r2Ok) continue;
                            auto bootWithMid1 = [&](uint32_t ri) -> bool {
                                return ri == mid1 || bootRes[ri] != 0;
                            };
                            if (allMachinesBlockedByExtraInputsPred(
                                    r2, bootWithMid1, nullptr, /*ignoreRateInvariant=*/true)) {
                                continue;
                            }

                            double catIn2 = 0.0, catOut2 = 0.0;
                            staticPortInOutAmt(r2, catRes, catIn2, catOut2);
                            const double netOutCat2 = std::max(0.0, catOut2 - catIn2);
                            const double catConsumedPerR2 = (netInMid1_2 / netOutMid1) * netInCat1;

                            for (uint32_t mid2 : index.m_recipeNetStaticOutputs[r2]) {
                                if (mid2 == catRes || mid2 == mid1 || bootRes[mid2] || index.isRateInvariant(mid2)) {
                                    continue;
                                }
                                auto cit2 = coneConsumers.find(mid2);
                                if (cit2 == coneConsumers.end() || cit2->second.size() > 32) continue;

                                double mid2In2 = 0.0, mid2Out2 = 0.0;
                                staticPortInOutAmt(r2, mid2, mid2In2, mid2Out2);
                                const double netOutMid2 = mid2Out2 - mid2In2;
                                if (netOutMid2 <= kZeroEps) continue;

                                for (uint32_t r3 : cit2->second) {
                                    if (r3 == r1 || r3 == r2 || !aliveRec[r3] || bootRec[r3]) continue;
                                    if (index.m_isExtractorRecipe[r3] || index.m_isDisposalRecipe[r3]) continue;

                                    double mid2In3 = 0.0, mid2Out3 = 0.0;
                                    staticPortInOutAmt(r3, mid2, mid2In3, mid2Out3);
                                    const double netInMid2_3 = mid2In3 - mid2Out3;
                                    if (netInMid2_3 <= kZeroEps) continue;

                                    double catIn3 = 0.0, catOut3 = 0.0;
                                    staticPortInOutAmt(r3, catRes, catIn3, catOut3);
                                    const double netOutCat3 = catOut3 - catIn3;
                                    if (netOutCat3 <= kZeroEps) continue;

                                    const double catReturnedPerR2 =
                                        netOutCat2 + (netOutMid2 / netInMid2_3) * netOutCat3;
                                    if (std::abs(catReturnedPerR2 - catConsumedPerR2) >
                                        1e-9 * std::max(1.0, catConsumedPerR2)) {
                                        continue;
                                    }
                                    if (isPassiveZeroEnergyRegenerator(r3, powerMetricIdForStrict)) continue;

                                    bool r3Ok = true;
                                    for (uint32_t in3 : index.m_recipeMandatoryInputs[r3]) {
                                        if (in3 != mid2 && !bootRes[in3]) {
                                            r3Ok = false;
                                            break;
                                        }
                                    }
                                    if (!r3Ok) continue;
                                    for (const auto& grp3 : index.m_recipeParamInputGroups[r3]) {
                                        if (grp3.allow_none) continue;
                                        bool anyOk = false;
                                        for (uint32_t cr : grp3.candidate_res_indices) {
                                            if (cr == mid2 || bootRes[cr]) {
                                                anyOk = true;
                                                break;
                                            }
                                        }
                                        if (!anyOk) {
                                            r3Ok = false;
                                            break;
                                        }
                                    }
                                    if (!r3Ok) continue;
                                    auto bootWithMid2 = [&](uint32_t ri) -> bool {
                                        return ri == mid2 || ri == mid1 || bootRes[ri] != 0;
                                    };
                                    if (allMachinesBlockedByExtraInputsPred(
                                            r3, bootWithMid2, nullptr, /*ignoreRateInvariant=*/true)) {
                                        continue;
                                    }

                                    bool hasUsefulNetProduct = false;
                                    auto checkUseful = [&](uint32_t rx) {
                                        for (uint32_t o : index.m_recipeNetStaticOutputs[rx]) {
                                            if (o != catRes && o != mid1 && o != mid2) {
                                                hasUsefulNetProduct = true;
                                                return;
                                            }
                                        }
                                    };
                                    checkUseful(r1);
                                    if (!hasUsefulNetProduct) checkUseful(r2);
                                    if (!hasUsefulNetProduct) checkUseful(r3);
                                    if (!hasUsefulNetProduct) continue;

                                    fireStrictBoot(r1);
                                    fireStrictBoot(r2);
                                    fireStrictBoot(r3);
                                    if (!bootRes[catRes]) {
                                        bootRes[catRes] = 1;
                                        bootQ.push(catRes);
                                    }
                                    anyFired = true;
                                    firedTriple = true;
                                    break;
                                }
                                if (firedTriple) break;
                            }
                            if (firedTriple) break;
                        }
                        if (firedTriple) break;
                    }
                }
            }
            if (!anyFired) break;
            drainBootQ();
        }

        std::vector<uint32_t> strictKept;
        strictKept.reserve(forwardConeRecipes.size());
        for (uint32_t rIdx : forwardConeRecipes) {
            if (bootRec[rIdx]) {
                strictKept.push_back(rIdx);
            } else {
                aliveRec[rIdx] = 0;
                ++strictPrunedRecipes;
            }
        }
        if (strictPrunedRecipes > 0) {
            forwardConeRecipes = std::move(strictKept);
            std::fill(producible.begin(), producible.end(), 0);
            for (uint32_t resIdx : backConeResources) {
                if (hasExternalSupply(resIdx)) producible[resIdx] = 1;
            }
            for (uint32_t rIdx : forwardConeRecipes) {
                const auto outs = recipeOutputsSpan(rIdx, tmpOuts);
                for (uint32_t outRes : outs) {
                    producible[outRes] = 1;
                }
            }
            // Re-verify unconditional extra_ports (including energy like power/eu) after pruning
            // disconnected zero-input islands so e.g. Strict [iron-ore] with power_mode=resource
            // still detects missing power cleanly.
            bool changed = true;
            while (changed) {
                changed = false;
                for (uint32_t rIdx : forwardConeRecipes) {
                    if (!aliveRec[rIdx]) continue;
                    if (allMachinesBlockedByExtraInputs(rIdx)) {
                        aliveRec[rIdx] = 0;
                        changed = true;
                    }
                }
                if (changed) {
                    std::vector<uint32_t> cleaned;
                    cleaned.reserve(forwardConeRecipes.size());
                    std::fill(producible.begin(), producible.end(), 0);
                    for (uint32_t resIdx : backConeResources) {
                        if (hasExternalSupply(resIdx)) producible[resIdx] = 1;
                    }
                    for (uint32_t rIdx : forwardConeRecipes) {
                        if (!aliveRec[rIdx]) continue;
                        cleaned.push_back(rIdx);
                        recipeOutputsForCone(rIdx, tmpOuts);
                        for (uint32_t outRes : tmpOuts) producible[outRes] = 1;
                    }
                    forwardConeRecipes = std::move(cleaned);
                }
            }
        }
    }
    result.stats.strict_pruned_recipes = strictPrunedRecipes;
    result.stats.forward_cone_recipes = forwardConeRecipes.size();

    // Pre-LP Early Exit -> Tier 1 Structural Infeasibility (or widen if largeConeMode & targets reachable)
    {
        std::vector<uint32_t> unreachableTargets;
        if (fixedTargetCount > 0) {
            for (const auto& t : targets) {
                if (t.mode == GeneratorTargetMode::Fixed && !producible[t.res_idx]) {
                    unreachableTargets.push_back(t.res_idx);
                }
            }
        } else {
            bool anyCoProdProducible = false;
            for (const auto& t : targets) {
                if (producible[t.res_idx]) {
                    anyCoProdProducible = true;
                    break;
                }
            }
            if (!anyCoProdProducible) {
                for (const auto& t : targets) {
                    unreachableTargets.push_back(t.res_idx);
                }
            }
        }
        if (!unreachableTargets.empty()) {
            accumPruneMs += absl::ToDoubleMilliseconds(absl::Now() - tTierPruneStart);
            if (largeConeMode && widenTier + 1 < maxWidenTiers && fwdUnreachedTargets == 0) {
                return StageFlow::RetryNextWidenTier;
            }
            result.stats.prune_time_ms = accumPruneMs;
            result.status = GeneratorStatus::Infeasible;
            result.infeasibility = buildTier1StructuralDiagnostics(unreachableTargets, nullptr);
            finalizeTiming();
            return StageFlow::ReturnEarly;
        }
    }

    // Pass 3: Bounded Byproduct Recycling & Disposal Closure
    inConeRes.assign(numRes, 0);
    std::vector<uint8_t> inConeDemandRes(numRes, 0);
    std::vector<uint32_t> byproductResources;
    std::vector<uint8_t> isByproductRes(numRes, 0);

    for (const auto& t : targets) {
        inConeRes[t.res_idx] = 1;
        inConeDemandRes[t.res_idx] = 1;
    }
    for (uint32_t rIdx : forwardConeRecipes) {
        for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
            inConeRes[inRes] = 1;
            inConeDemandRes[inRes] = 1;
        }
        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
            if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                inConeRes[ep.res_idx] = 1;
                inConeDemandRes[ep.res_idx] = 1;
            }
        }
        const auto outs = recipeOutputsSpan(rIdx, tmpOuts);
        const bool isMultiOutput = (outs.size() > 1);
        for (uint32_t outRes : outs) {
            inConeRes[outRes] = 1;
            producible[outRes] = 1;
            // Only co-products of multi-output recipes can create unavoidable byproducts;
            // single-output primary intermediates must not seed Pass 3b raw-transmutation loops.
            if (isMultiOutput && !isTargetRes[outRes] && !isByproductRes[outRes]) {
                isByproductRes[outRes] = 1;
                byproductResources.push_back(outRes);
            }
        }
    }

    auto recipeInputsAvailableForClosure = [&](uint32_t rIdx, const std::vector<uint8_t>* extraAvail) -> bool {
        for (uint32_t inRes : index.m_recipeMandatoryInputs[rIdx]) {
            const bool ok = producible[inRes] || hasExternalSupply(inRes) ||
                            (extraAvail != nullptr && (*extraAvail)[inRes]);
            if (!ok) return false;
        }
        for (const auto& grp : index.m_recipeParamInputGroups[rIdx]) {
            if (grp.allow_none) continue;
            bool anyOk = false;
            for (uint32_t candRes : grp.candidate_res_indices) {
                if (producible[candRes] || hasExternalSupply(candRes) ||
                    (extraAvail != nullptr && (*extraAvail)[candRes])) {
                    anyOk = true;
                    break;
                }
            }
            if (!anyOk) return false;
        }
        return true;
    };

    finalConeRecipes = forwardConeRecipes;
    size_t addedRecycling = 0;
    const bool boundedByproductScan = largeConeMode || (byproductResources.size() > 64);
    const size_t recyclingBudget = boundedByproductScan ? kMaxRecyclingRecipesLarge : kMaxRecyclingRecipes;
    // Reserve half of the large-cone recycling budget for Hop 2 so 1-hop churn cannot starve
    // 2-hop byproduct recovery loops (e.g. Platinum Salt -> Sifter -> EBF -> Platinum Powder).
    const size_t hop1Budget = boundedByproductScan ? (recyclingBudget / 2) : recyclingBudget;

    // 3b: Up to 2-hop byproduct recycling loops feeding back into demanded cone resources
    {
        std::vector<uint8_t> hop1OutFlag(numRes, 0);
        std::unordered_map<uint32_t, std::vector<uint32_t>> hop1ProducersByRes;
        std::vector<uint32_t> hop1OutList;

        auto feedsBackToDemanded = [&](const std::vector<uint32_t>& outs, uint32_t srcRes) -> bool {
            for (uint32_t outRes : outs) {
                if (outRes == srcRes) continue;
                if (inConeDemandRes[outRes]) return true;
            }
            return false;
        };

        // Round-robin wave allocation: collect eligible hop-1 feedback consumers per byproduct,
        // sort simplest-first (static_input_count, net_output_count, time_seconds, rIdx), then
        // allocate hop1Budget in waves so high-degree byproducts cannot starve 1-input adapters
        // (e.g. uncanning/emptying a co-product cell) on later byproducts.
        std::vector<std::vector<uint32_t>> hop1CandsByByp;
        std::vector<uint32_t> hop1BypIdx;
        std::vector<size_t> hop1Cursor;
        std::vector<size_t> hop1AddedCount;
        std::vector<uint8_t> queuedHop1Rec(numRec, 0);

        auto hop1CandCmp = [&](uint32_t a, uint32_t b) {
            const size_t inA = index.m_recipeStaticInputs[a].size();
            const size_t inB = index.m_recipeStaticInputs[b].size();
            if (inA != inB) return inA < inB;
            const size_t outA = index.m_recipeNetStaticOutputs[a].size();
            const size_t outB = index.m_recipeNetStaticOutputs[b].size();
            if (outA != outB) return outA < outB;
            const double tA = pkg->recipes[a].time_seconds;
            const double tB = pkg->recipes[b].time_seconds;
            if (std::abs(tA - tB) > 1e-9) return tA < tB;
            return a < b;
        };

        for (size_t bi = 0; bi < byproductResources.size(); ++bi) {
            const uint32_t bypRes = byproductResources[bi];
            if (isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                finalizeTiming();
                return StageFlow::ReturnEarly;
            }
            if (boundedByproductScan &&
                !isExcessForbiddenForRes(bypRes) &&
                index.m_consumersOf[bypRes].size() > 64) {
                continue;
            }
            std::vector<uint32_t> bypCands;
            for (uint32_t rIdx : index.m_consumersOf[bypRes]) {
                if (aliveRec[rIdx] || index.m_isExtractorRecipe[rIdx] || index.m_isDisposalRecipe[rIdx] ||
                    isBlockedStrictWorldExtractor(rIdx)) {
                    continue;
                }
                if (!isRecipeAllowed(rIdx)) continue;
                if (!recipeInputsAvailableForClosure(rIdx, nullptr)) continue;

                recipeOutputsForCone(rIdx, tmpOuts);
                if (feedsBackToDemanded(tmpOuts, bypRes)) {
                    bypCands.push_back(rIdx);
                } else if (!boundedByproductScan || hop1OutList.size() < 512) {
                    for (uint32_t outRes : tmpOuts) {
                        if (outRes == bypRes || index.isRateInvariant(outRes)) continue;
                        if (!hop1OutFlag[outRes]) {
                            if (boundedByproductScan && hop1OutList.size() >= 512) break;
                            hop1OutFlag[outRes] = 1;
                            hop1OutList.push_back(outRes);
                        }
                        auto& prods = hop1ProducersByRes[outRes];
                        if (prods.size() < 4) {
                            prods.push_back(rIdx);
                        }
                    }
                }
            }
            if (!bypCands.empty()) {
                std::sort(bypCands.begin(), bypCands.end(), hop1CandCmp);
                hop1CandsByByp.push_back(std::move(bypCands));
                hop1BypIdx.push_back(bypRes);
                hop1Cursor.push_back(0);
                hop1AddedCount.push_back(0);
            }
        }

        const size_t maxPerByp = boundedByproductScan
            ? kMaxHop1PerByproductLarge
            : std::numeric_limits<size_t>::max();
        auto commitHop1Recipe = [&](uint32_t rIdx, size_t slot) -> bool {
            if (aliveRec[rIdx] || queuedHop1Rec[rIdx]) return false;
            if (addedRecycling >= hop1Budget || hop1AddedCount[slot] >= maxPerByp) return false;
            queuedHop1Rec[rIdx] = 1;
            aliveRec[rIdx] = 1;
            finalConeRecipes.push_back(rIdx);
            ++addedRecycling;
            ++hop1AddedCount[slot];
            for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
                inConeRes[inRes] = 1;
                inConeDemandRes[inRes] = 1;
            }
            const auto outs = recipeOutputsSpan(rIdx, tmpOuts);
            const bool recMultiOut = (outs.size() > 1);
            for (uint32_t outRes : outs) {
                inConeRes[outRes] = 1;
                producible[outRes] = 1;
                if (recMultiOut && !isTargetRes[outRes] && !isByproductRes[outRes] &&
                    (!boundedByproductScan || byproductResources.size() < 512)) {
                    isByproductRes[outRes] = 1;
                    byproductResources.push_back(outRes);
                }
            }
            return true;
        };

        // Wave 0: guarantee simplest 1-input adapter/uncanning recipes first across all byproducts.
        for (size_t s = 0; s < hop1CandsByByp.size() && addedRecycling < hop1Budget; ++s) {
            if (hop1AddedCount[s] >= maxPerByp) continue;
            const auto& list = hop1CandsByByp[s];
            if (!list.empty() && index.m_recipeStaticInputs[list[0]].size() <= 1) {
                commitHop1Recipe(list[0], s);
                hop1Cursor[s] = 1;
            }
        }
        // Waves 1..maxPerByp: round-robin one next-best feedback consumer per byproduct per wave.
        while (addedRecycling < hop1Budget) {
            bool anyAddedWave = false;
            for (size_t s = 0; s < hop1CandsByByp.size() && addedRecycling < hop1Budget; ++s) {
                if (hop1AddedCount[s] >= maxPerByp) continue;
                const auto& list = hop1CandsByByp[s];
                while (hop1Cursor[s] < list.size()) {
                    const uint32_t rIdx = list[hop1Cursor[s]++];
                    if (commitHop1Recipe(rIdx, s)) {
                        anyAddedWave = true;
                        break;
                    }
                }
            }
            if (!anyAddedWave) break;
        }

        // Hop 2: check if a second recipe converts a hop-1 output back into inConeDemandRes
        for (uint32_t midRes : hop1OutList) {
            if (addedRecycling >= recyclingBudget) break;
            if (boundedByproductScan && index.m_consumersOf[midRes].size() > 64) continue;
            for (uint32_t r2Idx : index.m_consumersOf[midRes]) {
                if (addedRecycling >= recyclingBudget) break;
                if (aliveRec[r2Idx] || index.m_isExtractorRecipe[r2Idx] || index.m_isDisposalRecipe[r2Idx]) {
                    continue;
                }
                if (!isRecipeAllowed(r2Idx)) continue;
                if (!recipeInputsAvailableForClosure(r2Idx, &hop1OutFlag)) continue;

                recipeOutputsForCone(r2Idx, tmpOuts);
                if (!feedsBackToDemanded(tmpOuts, midRes)) continue;

                aliveRec[r2Idx] = 1;
                finalConeRecipes.push_back(r2Idx);
                ++addedRecycling;
                for (uint32_t inRes : index.m_recipeStaticInputs[r2Idx]) {
                    inConeRes[inRes] = 1;
                    inConeDemandRes[inRes] = 1;
                }
                for (uint32_t outRes : tmpOuts) {
                    inConeRes[outRes] = 1;
                    producible[outRes] = 1;
                }
                // Bring in hop-1 producers that supply midRes (and any other hop-1 inputs of r2Idx)
                for (uint32_t inRes : index.m_recipeStaticInputs[r2Idx]) {
                    if (!hop1OutFlag[inRes]) continue;
                    auto pit = hop1ProducersByRes.find(inRes);
                    if (pit == hop1ProducersByRes.end()) continue;
                    for (uint32_t r1Idx : pit->second) {
                        if (addedRecycling >= recyclingBudget) break;
                        if (aliveRec[r1Idx]) continue;
                        aliveRec[r1Idx] = 1;
                        finalConeRecipes.push_back(r1Idx);
                        ++addedRecycling;
                        recipeOutputsForCone(r1Idx, tmpOuts);
                        for (uint32_t outRes : tmpOuts) {
                            inConeRes[outRes] = 1;
                            producible[outRes] = 1;
                        }
                    }
                }
            }
        }
    }

    // 3a: Disposal sinks for byproducts / cone resources (when allow_disposal_sinks is enabled)
    if (req.allow_disposal_sinks) {
        std::vector<uint32_t> sinkCheckRes;
        sinkCheckRes.reserve(byproductResources.size() + targets.size());
        for (uint32_t resIdx : byproductResources) {
            sinkCheckRes.push_back(resIdx);
        }
        for (const auto& t : targets) {
            sinkCheckRes.push_back(t.res_idx);
        }
        sortUnique(sinkCheckRes);

        for (uint32_t resIdx : sinkCheckRes) {
            for (uint32_t sinkIdx : index.m_disposalByRes[resIdx]) {
                if (aliveRec[sinkIdx]) continue;
                if (!isRecipeAllowed(sinkIdx)) continue;
                if (!recipeInputsAvailableForClosure(sinkIdx, nullptr)) continue;
                aliveRec[sinkIdx] = 1;
                finalConeRecipes.push_back(sinkIdx);
            }
        }
    }

    // 3c: Fixed-point extractor attachment over the complete cone (including Pass 3b recycling
    // and Pass 3a disposal sinks) so raw inputs introduced by recycling or secondary extractors
    // get extractor nodes instead of leaking as ResourceSources when include_extractor_nodes is on.
    if (req.include_extractor_nodes) {
        std::queue<uint32_t> extResQ;
        std::vector<uint8_t> queuedExtRes(numRes, 0);
        auto pushExtRes = [&](uint32_t resIdx) {
            inConeRes[resIdx] = 1;
            if (!queuedExtRes[resIdx]) {
                queuedExtRes[resIdx] = 1;
                extResQ.push(resIdx);
            }
        };
        for (uint32_t rIdx : finalConeRecipes) {
            for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
                pushExtRes(inRes);
            }
            for (const auto& ep : getRecipeExtraPorts(rIdx)) {
                if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                    pushExtRes(ep.res_idx);
                }
            }
        }
        for (size_t i = 0; i < numRes; ++i) {
            if (inConeRes[i]) {
                pushExtRes(static_cast<uint32_t>(i));
            }
        }

        size_t addedExtSupport = 0;
        constexpr size_t kMaxExtSupportRecipes = 128;
        while (!extResQ.empty()) {
            const uint32_t resIdx = extResQ.front();
            extResQ.pop();
            if (index.isNaturalRaw(resIdx)) {
                for (uint32_t extIdx : index.m_extractorsOf[resIdx]) {
                    if (aliveRec[extIdx]) continue;
                    if (!isExtractorAllowedFor(extIdx, resIdx)) continue;
                    aliveRec[extIdx] = 1;
                    finalConeRecipes.push_back(extIdx);
                    producible[resIdx] = 1;
                    for (uint32_t inR : index.m_recipeStaticInputs[extIdx]) {
                        pushExtRes(inR);
                    }
                    for (const auto& ep : getRecipeExtraPorts(extIdx)) {
                        if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                            pushExtRes(ep.res_idx);
                        }
                    }
                }
            } else if (!producible[resIdx] && !hasExternalSupply(resIdx) &&
                       index.isRateInvariant(resIdx) &&
                       addedExtSupport < kMaxExtSupportRecipes) {
                for (uint32_t pIdx : getProducersOf(resIdx)) {
                    if (addedExtSupport >= kMaxExtSupportRecipes) break;
                    if (aliveRec[pIdx] || index.m_isExtractorRecipe[pIdx] || index.m_isDisposalRecipe[pIdx]) {
                        continue;
                    }
                    if (!isRecipeAllowed(pIdx)) continue;
                    aliveRec[pIdx] = 1;
                    finalConeRecipes.push_back(pIdx);
                    producible[resIdx] = 1;
                    ++addedExtSupport;
                    for (uint32_t inR : index.m_recipeStaticInputs[pIdx]) {
                        pushExtRes(inR);
                    }
                    for (const auto& ep : getRecipeExtraPorts(pIdx)) {
                        if (ep.is_input && !blacklistedMachines[ep.machine_idx]) {
                            pushExtRes(ep.res_idx);
                        }
                    }
                }
            }
        }
    }

    sortUnique(finalConeRecipes);
    result.stats.final_cone_recipes = finalConeRecipes.size();
    accumPruneMs += absl::ToDoubleMilliseconds(absl::Now() - tTierPruneStart);
    result.stats.prune_time_ms = accumPruneMs;

    if (result.cone_trace.has_value()) {
        constexpr size_t kMaxTracedFinalRecipes = 512;
        const size_t nTrace = std::min(finalConeRecipes.size(), kMaxTracedFinalRecipes);
        result.cone_trace->final_cone_recipes.clear();
        result.cone_trace->final_cone_recipes.reserve(nTrace);
        for (size_t i = 0; i < nTrace; ++i) {
            const uint32_t rIdx = finalConeRecipes[i];
            result.cone_trace->final_cone_recipes.push_back(GeneratorConeTraceRecipe{
                rIdx,
                pkg->recipes[rIdx].id,
                0,
                index.m_recipeMandatoryInputs[rIdx].size(),
                index.m_recipeParamInputGroups[rIdx].size(),
                index.m_recipeStaticInputs[rIdx].size(),
                index.m_isExtractorRecipe[rIdx] != 0,
                index.m_isDisposalRecipe[rIdx] != 0
            });
        }
    }

    return StageFlow::Proceed;
}

// ----------------------------------------------------------------------------
// Tier 1 Structural Reachability Diagnostics
// ----------------------------------------------------------------------------
GeneratorInfeasibilityReport GenerateContext::buildTier1StructuralDiagnostics(
    const std::vector<uint32_t>& unreachableTargets,
    const std::unordered_map<uint32_t, std::string>* evalBlockMsgs) {
    GeneratorInfeasibilityReport report;
    report.tier = 1;
    report.max_achievable_saturation = 0.0;

    std::unordered_map<std::string, size_t> filterManifestOrder;
    if (pkg->recipe_picker.is_present) {
        for (size_t fi = 0; fi < pkg->recipe_picker.filters.size(); ++fi) {
            const auto& fdef = pkg->recipe_picker.filters[fi];
            const std::string lbl = fdef.label.empty() ? fdef.id : fdef.label;
            filterManifestOrder.emplace(lbl, fi);
        }
    }

    struct FilterBlockStat {
        std::string label;
        int min_depth = std::numeric_limits<int>::max();
        size_t hit_count = 0;
        size_t manifest_order = std::numeric_limits<size_t>::max();
    };

    for (uint32_t targetIdx : unreachableTargets) {
        const std::string targetName = resourceDisplayName(*pkg, pkg->resources[targetIdx].id);

        std::vector<uint32_t> blacklistedRecHits;
        std::vector<std::string> blacklistedMachHits;
        std::vector<uint32_t> disabledInputHits;
        std::vector<uint32_t> strictMissingRawHits;
        std::unordered_map<std::string, FilterBlockStat> filterBlockStats;
        std::vector<std::string> visibilityBlockHits;
        std::vector<std::string> evalBlockHits;

        std::unordered_set<uint32_t> visited;
        std::queue<std::pair<uint32_t, int>> traceQ;
        visited.insert(targetIdx);
        traceQ.push({targetIdx, 0});

        constexpr int kMaxTraceDepth = 32;
        while (!traceQ.empty()) {
            auto [curRes, depth] = traceQ.front();
            traceQ.pop();

            if (disabledInput[curRes]) {
                disabledInputHits.push_back(curRes);
            } else if (!req.auto_raw_inputs && index.isNaturalRaw(curRes) && !availInput[curRes]) {
                strictMissingRawHits.push_back(curRes);
            }

            for (uint32_t rIdx : getProducersOf(curRes)) {
                if (index.m_isExtractorRecipe[rIdx] && !req.include_extractor_nodes) {
                    continue;
                }
                const RecipeRejectReason reason = checkRecipeEligibility(rIdx);
                if (reason == RecipeRejectReason::BlacklistedRecipe) {
                    blacklistedRecHits.push_back(rIdx);
                } else if (reason == RecipeRejectReason::NoAllowedMachine) {
                    // Distinguish BlacklistedMachines vs NoVisibleMachine to match original diagnostics.
                    bool anyVisibleMachine = false;
                    for (const std::string& mid : pkg->recipes[rIdx].compatible_machine_ids) {
                        if (gamedata::isMachineVisibleForRecipe(
                                *pkg, index.m_visibility, globals, mid, pkg->recipes[rIdx].id)) {
                            anyVisibleMachine = true;
                            break;
                        }
                    }
                    if (anyVisibleMachine) {
                        for (const std::string& mid : pkg->recipes[rIdx].compatible_machine_ids) {
                            auto mit = pkg->machine_index.find(mid);
                            if (mit != pkg->machine_index.end() && blacklistedMachines[mit->second]) {
                                blacklistedMachHits.push_back(mid);
                            }
                        }
                    } else {
                        visibilityBlockHits.push_back(pkg->recipes[rIdx].name);
                    }
                } else if (reason == RecipeRejectReason::FilteredByPicker) {
                    auto fit = recipeFilterBlockLabel.find(rIdx);
                    const std::string label =
                        (fit != recipeFilterBlockLabel.end() && !fit->second.empty())
                            ? fit->second
                            : std::string("active filter");
                    auto& st = filterBlockStats[label];
                    if (st.hit_count == 0) {
                        st.label = label;
                        st.min_depth = depth;
                        auto oit = filterManifestOrder.find(label);
                        st.manifest_order = (oit != filterManifestOrder.end())
                            ? oit->second
                            : std::numeric_limits<size_t>::max();
                    } else {
                        st.min_depth = std::min(st.min_depth, depth);
                    }
                    ++st.hit_count;
                } else if (reason == RecipeRejectReason::HiddenByGlobal) {
                    visibilityBlockHits.push_back(pkg->recipes[rIdx].name);
                } else if (reason == RecipeRejectReason::Allowed) {
                    if (evalBlockMsgs != nullptr) {
                        auto eit = evalBlockMsgs->find(rIdx);
                        if (eit != evalBlockMsgs->end()) {
                            evalBlockHits.push_back(eit->second);
                        }
                    }
                    if (depth < kMaxTraceDepth) {
                        for (uint32_t inRes : index.m_recipeStaticInputs[rIdx]) {
                            if (!producible[inRes] && visited.insert(inRes).second) {
                                traceQ.push({inRes, depth + 1});
                            }
                        }
                        for (const auto& ep : getRecipeExtraPorts(rIdx)) {
                            if (ep.is_input && !producible[ep.res_idx] && visited.insert(ep.res_idx).second) {
                                traceQ.push({ep.res_idx, depth + 1});
                            }
                        }
                    }
                }
            }
        }

        sortUnique(blacklistedRecHits);
        sortUnique(disabledInputHits);
        sortUnique(strictMissingRawHits);
        std::sort(blacklistedMachHits.begin(), blacklistedMachHits.end());
        blacklistedMachHits.erase(
            std::unique(blacklistedMachHits.begin(), blacklistedMachHits.end()),
            blacklistedMachHits.end());
        std::vector<FilterBlockStat> rankedFilterBlocks;
        rankedFilterBlocks.reserve(filterBlockStats.size());
        for (auto& [_, st] : filterBlockStats) {
            rankedFilterBlocks.push_back(std::move(st));
        }
        std::sort(rankedFilterBlocks.begin(), rankedFilterBlocks.end(),
                  [](const FilterBlockStat& a, const FilterBlockStat& b) {
                      if (a.min_depth != b.min_depth) return a.min_depth < b.min_depth;
                      if (a.hit_count != b.hit_count) return a.hit_count > b.hit_count;
                      if (a.manifest_order != b.manifest_order) return a.manifest_order < b.manifest_order;
                      return a.label < b.label;
                  });
        std::sort(visibilityBlockHits.begin(), visibilityBlockHits.end());
        visibilityBlockHits.erase(
            std::unique(visibilityBlockHits.begin(), visibilityBlockHits.end()),
            visibilityBlockHits.end());
        std::sort(evalBlockHits.begin(), evalBlockHits.end());
        evalBlockHits.erase(
            std::unique(evalBlockHits.begin(), evalBlockHits.end()),
            evalBlockHits.end());

        GeneratorDiagnostic diag;
        std::vector<std::string> detailParts;

        if (!disabledInputHits.empty()) {
            const uint32_t firstRes = disabledInputHits.front();
            const std::string rName = resourceDisplayName(*pkg, pkg->resources[firstRes].id);
            diag.summary = "Target '" + targetName + "' requires '" + rName + "' (currently disabled).";
            for (size_t k = 0; k < std::min<size_t>(disabledInputHits.size(), 5); ++k) {
                const uint32_t ri = disabledInputHits[k];
                const std::string& rid = pkg->resources[ri].id;
                const std::string rn = resourceDisplayName(*pkg, rid);
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::EnableInputResource,
                    rid,
                    "Enable '" + rn + "'",
                    0.0
                });
            }
        }
        if (!strictMissingRawHits.empty()) {
            const uint32_t firstRes = strictMissingRawHits.front();
            const std::string rName = resourceDisplayName(*pkg, pkg->resources[firstRes].id);
            if (diag.summary.empty()) {
                diag.summary = "Target '" + targetName + "' requires '" + rName +
                               "' (unavailable in Strict input mode).";
            } else {
                detailParts.push_back("Unavailable raw input in Strict mode: '" + rName + "'");
            }
            for (size_t k = 0; k < std::min<size_t>(strictMissingRawHits.size(), 5); ++k) {
                const uint32_t ri = strictMissingRawHits[k];
                const std::string& rid = pkg->resources[ri].id;
                const std::string rn = resourceDisplayName(*pkg, rid);
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::EnableInputResource,
                    rid,
                    "Enable '" + rn + "'",
                    0.0
                });
            }
        }
        if (!blacklistedRecHits.empty()) {
            const gamedata::Recipe& r0 = pkg->recipes[blacklistedRecHits.front()];
            if (diag.summary.empty()) {
                diag.summary = "Target '" + targetName + "' cannot be crafted because recipe '" +
                               r0.name + "' is blacklisted.";
            } else {
                detailParts.push_back("Blacklisted recipe: '" + r0.name + "'");
            }
            for (size_t k = 0; k < std::min<size_t>(blacklistedRecHits.size(), 5); ++k) {
                const gamedata::Recipe& r = pkg->recipes[blacklistedRecHits[k]];
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::ReenableRecipe,
                    r.id,
                    "Re-enable recipe '" + r.name + "'",
                    0.0
                });
            }
        }
        if (!blacklistedMachHits.empty()) {
            const gamedata::Machine* m0 = pkg->findMachine(blacklistedMachHits.front());
            const std::string mName = (m0 && !m0->name.empty()) ? m0->name : blacklistedMachHits.front();
            if (diag.summary.empty()) {
                diag.summary = "Target '" + targetName + "' cannot be crafted because machine '" +
                               mName + "' is blacklisted.";
            } else {
                detailParts.push_back("Blacklisted machine: '" + mName + "'");
            }
            for (size_t k = 0; k < std::min<size_t>(blacklistedMachHits.size(), 5); ++k) {
                const std::string& mid = blacklistedMachHits[k];
                const gamedata::Machine* m = pkg->findMachine(mid);
                const std::string mn = (m && !m->name.empty()) ? m->name : mid;
                diag.fixes.push_back(GeneratorFixAction{
                    GeneratorFixKind::ReenableMachine,
                    mid,
                    "Re-enable machine '" + mn + "'",
                    0.0
                });
            }
        }
        if (!rankedFilterBlocks.empty()) {
            if (rankedFilterBlocks.size() == 1) {
                if (diag.summary.empty()) {
                    diag.summary = "Target '" + targetName + "' is excluded by active pack filter (" +
                                   rankedFilterBlocks[0].label + ").";
                } else {
                    detailParts.push_back("Blocked by pack filter: " + rankedFilterBlocks[0].label);
                }
            } else {
                std::string joined;
                const size_t showCount = std::min<size_t>(rankedFilterBlocks.size(), 5);
                for (size_t fi = 0; fi < showCount; ++fi) {
                    if (fi > 0) joined += ", ";
                    joined += rankedFilterBlocks[fi].label;
                }
                if (rankedFilterBlocks.size() > 5) {
                    joined += ", ...";
                }
                if (diag.summary.empty()) {
                    diag.summary = "Target '" + targetName + "' is excluded by active pack filters (" +
                                   joined + ").";
                } else {
                    detailParts.push_back("Blocked by pack filters: " + joined);
                }
            }
            diag.fixes.push_back(GeneratorFixAction{
                GeneratorFixKind::ClearPickerFilters,
                {},
                "Clear active pack filters",
                0.0
            });
        }
        if (!evalBlockHits.empty()) {
            if (diag.summary.empty()) {
                diag.summary = "Target '" + targetName + "' is blocked by machine/parameter requirements: " +
                               evalBlockHits.front();
            } else {
                detailParts.push_back("Blocked by requirement: " + evalBlockHits.front());
            }
        }
        if (!visibilityBlockHits.empty()) {
            if (diag.summary.empty()) {
                if (visibilityBlockHits.front() == targetName) {
                    diag.summary = "Target '" + targetName + "' is hidden by current Project Globals.";
                } else {
                    diag.summary = "Target '" + targetName + "' requires '" + visibilityBlockHits.front() +
                                   "' (hidden by current Project Globals).";
                }
            } else {
                detailParts.push_back("Hidden by Project Globals: '" + visibilityBlockHits.front() + "'");
            }
        }
        if (diag.summary.empty()) {
            diag.summary = "Target '" + targetName +
                           "' has no reachable producing recipe and is not an available input.";
        }
        for (size_t i = 0; i < detailParts.size(); ++i) {
            if (i > 0) diag.detail += "; ";
            diag.detail += detailParts[i];
        }
        report.diagnostics.push_back(std::move(diag));
    }

    return report;
}

} // namespace generator_detail

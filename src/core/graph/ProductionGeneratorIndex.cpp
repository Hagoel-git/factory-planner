#include "core/graph/ProductionGeneratorInternal.h"

#include "core/data/NodeEvaluator.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

using generator_detail::boolOrExprIsUnconditionallyTrue;
using generator_detail::isCancelled;
using generator_detail::kZeroEps;
using generator_detail::sortUnique;

// ============================================================================
// CatalogIncidenceIndex
// ============================================================================

CatalogIncidenceIndex CatalogIncidenceIndex::build(
    const gamedata::GamePackage& pkg,
    const gamedata::ResolvedGlobals& globals,
    uint64_t globalsRevision,
    const std::atomic<bool>* cancelFlag) {
    const absl::Time tStart = absl::Now();
    CatalogIncidenceIndex idx;
    idx.m_globalsRevision = globalsRevision;
    idx.m_resourceCount = pkg.resources.size();
    idx.m_recipeCount = pkg.recipes.size();

    if (isCancelled(cancelFlag)) {
        idx.m_cancelled = true;
        return idx;
    }

    idx.m_visibility = gamedata::evaluateEntityVisibility(pkg, globals, globalsRevision);

    // 1. Resource ID lookup
    idx.m_resourceIdToIdx.reserve(pkg.resources.size());
    for (size_t i = 0; i < pkg.resources.size(); ++i) {
        idx.m_resourceIdToIdx.emplace(pkg.resources[i].id, static_cast<uint32_t>(i));
    }

    // 2. Discover linear metrics (PerMachine or PerCraft on any profile or recipe override)
    std::unordered_set<std::string> linearIds;
    for (const auto& prof : pkg.profiles) {
        for (const auto& [mid, entry] : prof.metrics) {
            if (entry.form == gamedata::MetricFormKind::PerMachine ||
                entry.form == gamedata::MetricFormKind::PerCraft) {
                linearIds.insert(mid);
            }
        }
    }
    for (const auto& rec : pkg.recipes) {
        if (!rec.overrides.has_any) continue;
        for (const auto& [mid, entry] : rec.overrides.metrics) {
            if (entry.form == gamedata::MetricFormKind::PerMachine ||
                entry.form == gamedata::MetricFormKind::PerCraft) {
                linearIds.insert(mid);
            }
        }
    }
    for (const auto& mdef : pkg.metrics) {
        if (linearIds.count(mdef.id) > 0) {
            idx.m_linearMetrics.push_back(LinearMetricInfo{
                mdef.id,
                mdef.label.empty() ? mdef.id : mdef.label,
                mdef.unit
            });
            idx.m_linearMetricIds.insert(mdef.id);
        }
    }

    // 3. Allocate incidence tables
    const size_t numRes = pkg.resources.size();
    const size_t numRec = pkg.recipes.size();

    idx.m_producersOf.resize(numRes);
    idx.m_consumersOf.resize(numRes);
    idx.m_extractorsOf.resize(numRes);
    idx.m_disposalByRes.resize(numRes);
    idx.m_isNaturalRaw.assign(numRes, 0);
    idx.m_isExplicitRaw.assign(numRes, 0);
    idx.m_isRateInvariantRes.assign(numRes, 0);

    idx.m_isExtractorRecipe.assign(numRec, 0);
    idx.m_isStrictWorldExtractor.assign(numRec, 0);
    idx.m_extractorMachines.resize(numRec);
    idx.m_recipeCompatibleMachineIndices.resize(numRec);
    idx.m_isDisposalRecipe.assign(numRec, 0);
    idx.m_recipeStaticInputs.resize(numRec);
    idx.m_recipeMandatoryInputs.resize(numRec);
    idx.m_recipeStaticOutputs.resize(numRec);
    idx.m_recipeNetStaticOutputs.resize(numRec);
    idx.m_recipeNetSelfLoopResources.resize(numRec);
    idx.m_recipeNetPositiveSelfLoopResources.resize(numRec);
    idx.m_recipeParamInputGroups.resize(numRec);
    idx.m_recipeHasResourceParam.assign(numRec, 0);
    idx.m_recipeExtraPorts.resize(numRec);
    idx.m_recipeHasAnyExtraInput.assign(numRec, 0);
    idx.m_recipeHasAnyExtraOutput.assign(numRec, 0);
    idx.m_staticInOffset.assign(numRec + 1, 0);
    idx.m_staticOutOffset.assign(numRec + 1, 0);
    idx.m_staticInEntries.reserve(numRec * 2);
    idx.m_staticOutEntries.reserve(numRec * 2);

    // Track per-resource kind index for median port amount computation
    std::unordered_map<std::string, size_t> kindIdToIdx;
    kindIdToIdx.reserve(pkg.resource_kinds.size() + 2);
    std::vector<std::string> kindIds;
    std::vector<uint8_t> kindRateInvariant;
    kindIds.reserve(pkg.resource_kinds.size() + 2);
    kindRateInvariant.reserve(pkg.resource_kinds.size() + 2);
    for (const auto& kd : pkg.resource_kinds) {
        kindIdToIdx[kd.id] = kindIds.size();
        kindIds.push_back(kd.id);
        kindRateInvariant.push_back(kd.rate_invariant ? 1 : 0);
    }
    std::vector<size_t> resKindIdx(numRes, 0);
    for (size_t i = 0; i < numRes; ++i) {
        const std::string& kid = pkg.resources[i].kind;
        auto it = kindIdToIdx.find(kid);
        if (it == kindIdToIdx.end()) {
            size_t newIdx = kindIds.size();
            kindIdToIdx[kid] = newIdx;
            kindIds.push_back(kid);
            kindRateInvariant.push_back(0);
            resKindIdx[i] = newIdx;
        } else {
            resKindIdx[i] = it->second;
            idx.m_isRateInvariantRes[i] = kindRateInvariant[it->second];
        }
    }
    std::vector<std::vector<double>> kindAmounts(kindIds.size());
    std::vector<std::vector<double>> nonItemResAmounts(numRes);

    // Precompute which profiles can conditionally disable input ports
    std::unordered_map<std::string, bool> profileHasCondInput;
    profileHasCondInput.reserve(pkg.profiles.size());
    for (const auto& prof : pkg.profiles) {
        const bool cond = !boolOrExprIsUnconditionallyTrue(prof.port_enabled) ||
                          !boolOrExprIsUnconditionallyTrue(prof.input_enabled);
        profileHasCondInput[prof.id] = cond;
    }

    // Track machines whose profiles declare extra_ports
    std::vector<uint8_t> machineHasExtraPorts(pkg.machines.size(), 0);
    bool anyMachineHasExtraPorts = false;
    for (size_t mi = 0; mi < pkg.machines.size(); ++mi) {
        const gamedata::Profile* prof = pkg.findProfile(pkg.machines[mi].profile);
        if (prof != nullptr && !prof->extra_ports.empty()) {
            machineHasExtraPorts[mi] = 1;
            anyMachineHasExtraPorts = true;
        }
    }
    std::vector<std::vector<uint32_t>> extraPortMachineRecipes(
        anyMachineHasExtraPorts ? pkg.machines.size() : 0);

    // Track strictly net-producing self-loops for R1 natural raw classification (sparse: almost zero recipes self-loop)
    std::unordered_map<uint32_t, std::vector<uint32_t>> recipeNetPositiveSelfLoop;

    // 4. Single pass over all recipes
    std::vector<std::pair<uint32_t, double>> staticInAmt;
    std::vector<std::pair<uint32_t, double>> uncondStaticInAmt;
    std::vector<std::pair<uint32_t, double>> staticOutAmt;
    staticInAmt.reserve(16);
    uncondStaticInAmt.reserve(16);
    staticOutAmt.reserve(16);

    auto addPortAmt = [](std::vector<std::pair<uint32_t, double>>& vec, uint32_t resIdx, double amt) {
        for (auto& [k, v] : vec) {
            if (k == resIdx) {
                v += amt;
                return;
            }
        }
        vec.emplace_back(resIdx, amt);
    };
    auto findPortAmt = [](const std::vector<std::pair<uint32_t, double>>& vec, uint32_t resIdx) -> double {
        for (const auto& [k, v] : vec) {
            if (k == resIdx) return v;
        }
        return 0.0;
    };

    for (size_t r = 0; r < numRec; ++r) {
        if ((r & 1023u) == 0 && isCancelled(cancelFlag)) {
            idx.m_cancelled = true;
            return idx;
        }

        const gamedata::Recipe& rec = pkg.recipes[r];
        const uint32_t rIdx = static_cast<uint32_t>(r);

        bool recipeCondInput = !boolOrExprIsUnconditionallyTrue(rec.overrides.port_enabled) ||
                               !boolOrExprIsUnconditionallyTrue(rec.overrides.input_enabled);
        if (!recipeCondInput) {
            for (const std::string& pid : rec.compatible_profile_ids) {
                auto it = profileHasCondInput.find(pid);
                if (it != profileHasCondInput.end() && it->second) {
                    recipeCondInput = true;
                    break;
                }
            }
        }

        auto& recCompatMach = idx.m_recipeCompatibleMachineIndices[rIdx];
        recCompatMach.reserve(rec.compatible_machine_ids.size());
        for (const std::string& mid : rec.compatible_machine_ids) {
            auto mit = pkg.machine_index.find(mid);
            if (mit == pkg.machine_index.end()) continue;
            const uint32_t mIdx = static_cast<uint32_t>(mit->second);
            recCompatMach.push_back(mIdx);
            if (anyMachineHasExtraPorts && machineHasExtraPorts[mIdx]) {
                extraPortMachineRecipes[mIdx].push_back(rIdx);
            }
        }

        staticInAmt.clear();
        uncondStaticInAmt.clear();
        staticOutAmt.clear();

        auto& recIn = idx.m_recipeStaticInputs[rIdx];
        auto& recMandIn = idx.m_recipeMandatoryInputs[rIdx];
        auto& recOut = idx.m_recipeStaticOutputs[rIdx];
        auto& recNetOut = idx.m_recipeNetStaticOutputs[rIdx];

        for (const auto& p : rec.in) {
            if (p.resource_param.has_value()) {
                idx.m_recipeHasResourceParam[rIdx] = 1;
            }
            if (p.res.has_value()) {
                auto it = idx.m_resourceIdToIdx.find(*p.res);
                if (it == idx.m_resourceIdToIdx.end()) continue;
                const uint32_t resIdx = it->second;
                recIn.push_back(resIdx);
                idx.m_consumersOf[resIdx].push_back(rIdx);

                const double expectedAmt = p.amount * p.chance;
                if (p.amount > 0.0 && std::isfinite(p.amount)) {
                    kindAmounts[resKindIdx[resIdx]].push_back(p.amount);
                    if (kindIds[resKindIdx[resIdx]] != "item") {
                        nonItemResAmounts[resIdx].push_back(p.amount);
                    }
                }
                addPortAmt(staticInAmt, resIdx, expectedAmt);

                const bool portCond = recipeCondInput || !boolOrExprIsUnconditionallyTrue(p.enabled_override);
                if (!portCond && expectedAmt > kZeroEps) {
                    recMandIn.push_back(resIdx);
                    addPortAmt(uncondStaticInAmt, resIdx, expectedAmt);
                }
            } else if (p.resource_param.has_value()) {
                const gamedata::ParameterDef* pdef = pkg.findParameter(*p.resource_param);
                if (pdef != nullptr) {
                    RecipeParamInputGroup group;
                    group.allow_none = pdef->allow_none || recipeCondInput ||
                                       !boolOrExprIsUnconditionallyTrue(p.enabled_override);
                    for (const std::string& candId : pdef->candidate_resources) {
                        auto it = idx.m_resourceIdToIdx.find(candId);
                        if (it == idx.m_resourceIdToIdx.end()) continue;
                        const uint32_t resIdx = it->second;
                        recIn.push_back(resIdx);
                        idx.m_consumersOf[resIdx].push_back(rIdx);
                        group.candidate_res_indices.push_back(resIdx);
                    }
                    sortUnique(group.candidate_res_indices);
                    if (!group.candidate_res_indices.empty()) {
                        idx.m_recipeParamInputGroups[rIdx].push_back(std::move(group));
                    }
                }
            }
        }

        for (const auto& p : rec.out) {
            if (p.resource_param.has_value()) {
                idx.m_recipeHasResourceParam[rIdx] = 1;
            }
            if (p.res.has_value()) {
                auto it = idx.m_resourceIdToIdx.find(*p.res);
                if (it == idx.m_resourceIdToIdx.end()) continue;
                const uint32_t resIdx = it->second;
                recOut.push_back(resIdx);

                const double expectedAmt = p.amount * p.chance;
                if (p.amount > 0.0 && std::isfinite(p.amount)) {
                    kindAmounts[resKindIdx[resIdx]].push_back(p.amount);
                    if (kindIds[resKindIdx[resIdx]] != "item") {
                        nonItemResAmounts[resIdx].push_back(p.amount);
                    }
                }
                addPortAmt(staticOutAmt, resIdx, expectedAmt);
            } else if (p.resource_param.has_value()) {
                const gamedata::ParameterDef* pdef = pkg.findParameter(*p.resource_param);
                if (pdef != nullptr) {
                    for (const std::string& candId : pdef->candidate_resources) {
                        auto it = idx.m_resourceIdToIdx.find(candId);
                        if (it == idx.m_resourceIdToIdx.end()) continue;
                        const uint32_t resIdx = it->second;
                        recOut.push_back(resIdx);
                        recNetOut.push_back(resIdx);
                        idx.m_producersOf[resIdx].push_back(rIdx);
                    }
                }
            }
        }

        // Only index as a producer of `resIdx` if the recipe is NOT a net-non-positive unconditional
        // self-loop on `resIdx` (e.g. Uranium Cell consuming 8 Sulfuric Acid and returning 2, or
        // identity self-loops like Glass -> Glass).
        for (const auto& [resIdx, outAmt] : staticOutAmt) {
            const double uncondIn = findPortAmt(uncondStaticInAmt, resIdx);
            if (uncondIn <= kZeroEps || outAmt > uncondIn + kZeroEps) {
                idx.m_producersOf[resIdx].push_back(rIdx);
                recNetOut.push_back(resIdx);
            }
        }

        // Self-loop detection: net-producing/neutral self-loops (e.g. Kovarex)
        for (const auto& [resIdx, inAmt] : staticInAmt) {
            if (inAmt <= kZeroEps) continue;
            double outAmt = 0.0;
            for (const auto& [oRes, oVal] : staticOutAmt) {
                if (oRes == resIdx) {
                    outAmt = oVal;
                    break;
                }
            }
            if (outAmt > kZeroEps && outAmt >= inAmt - kZeroEps) {
                idx.m_recipeNetSelfLoopResources[rIdx].push_back(resIdx);
                if (outAmt > inAmt + kZeroEps) {
                    recipeNetPositiveSelfLoop[rIdx].push_back(resIdx);
                    idx.m_recipeNetPositiveSelfLoopResources[rIdx].push_back(resIdx);
                }
                // Self-sustained loop resource does not block steady-state operation
                recMandIn.erase(std::remove(recMandIn.begin(), recMandIn.end(), resIdx), recMandIn.end());
            }
        }

        for (const auto& [resIdx, amt] : staticInAmt) {
            if (amt > kZeroEps && std::isfinite(amt)) {
                idx.m_staticInEntries.push_back(StaticPortAmt{resIdx, amt});
            }
        }
        idx.m_staticInOffset[rIdx + 1] = static_cast<uint32_t>(idx.m_staticInEntries.size());
        for (const auto& [resIdx, amt] : staticOutAmt) {
            if (amt > kZeroEps && std::isfinite(amt)) {
                idx.m_staticOutEntries.push_back(StaticPortAmt{resIdx, amt});
            }
        }
        idx.m_staticOutOffset[rIdx + 1] = static_cast<uint32_t>(idx.m_staticOutEntries.size());

        sortUnique(recIn);
        sortUnique(recMandIn);
        sortUnique(recOut);
        sortUnique(recNetOut);
        sortUnique(idx.m_recipeNetSelfLoopResources[rIdx]);
        sortUnique(idx.m_recipeNetPositiveSelfLoopResources[rIdx]);
    }

    // 5. Profile extra_ports batch evaluation (only for machines with extra_ports)
    // Track per-(recipe, machine) pairs that have at least one active non-energy (non-rate_invariant)
    // extra_port input so recipes like GTNH Eye of Harmony (active H/He extra_in) or Factorio
    // Heating Tower (active fuel extra_in) are not misclassified as zero-input extractors.
    std::unordered_set<uint64_t> recMachHasNonEnergyExtraIn;
    auto packRecMachKey = [](uint32_t rIdx, uint32_t mIdx) -> uint64_t {
        return (static_cast<uint64_t>(rIdx) << 32) | static_cast<uint64_t>(mIdx);
    };

    if (anyMachineHasExtraPorts) {
        for (size_t mi = 0; mi < pkg.machines.size(); ++mi) {
            if (isCancelled(cancelFlag)) {
                idx.m_cancelled = true;
                return idx;
            }
            if (!machineHasExtraPorts[mi] || extraPortMachineRecipes[mi].empty()) {
                continue;
            }
            const gamedata::Machine& mach = pkg.machines[mi];
            const gamedata::Profile* prof = pkg.findProfile(mach.profile);
            const uint32_t mIdx = static_cast<uint32_t>(mi);

            gamedata::evaluateMachineExtraPortsBatch(
                pkg,
                mach,
                extraPortMachineRecipes[mi],
                globals,
                &idx.m_visibility,
                [&](uint32_t rIdx, const std::vector<gamedata::EvaluatedExtraPortEntry>& entries) {
                    for (const auto& ep : entries) {
                        auto it = idx.m_resourceIdToIdx.find(ep.resource_id);
                        if (it == idx.m_resourceIdToIdx.end()) continue;
                        const uint32_t resIdx = it->second;
                        idx.m_recipeExtraPorts[rIdx].push_back(
                            ExtraPortIncidence{resIdx, mIdx, ep.is_input, /*from_default_eval=*/true,
                                               ep.amount_per_craft});
                        if (ep.is_input) {
                            idx.m_consumersOf[resIdx].push_back(rIdx);
                            idx.m_recipeHasAnyExtraInput[rIdx] = 1;
                            if (!idx.m_isRateInvariantRes[resIdx]) {
                                recMachHasNonEnergyExtraIn.insert(packRecMachKey(rIdx, mIdx));
                            }
                        } else {
                            idx.m_producersOf[resIdx].push_back(rIdx);
                            idx.m_recipeHasAnyExtraOutput[rIdx] = 1;
                        }
                    }
                });

            // Also index candidate resources of any extra_port using `resource_param` (e.g. alternate fuels)
            if (prof != nullptr) {
                for (const auto& epDef : prof->extra_ports) {
                    if (!epDef.resource_param.has_value()) continue;
                    const gamedata::ParameterDef* pdef = pkg.findParameter(*epDef.resource_param);
                    if (pdef == nullptr || pdef->candidate_resources.empty()) continue;
                    const bool isInput = (epDef.dir != "out");
                    std::vector<uint32_t> candResIndices;
                    candResIndices.reserve(pdef->candidate_resources.size());
                    for (const std::string& cid : pdef->candidate_resources) {
                        auto it = idx.m_resourceIdToIdx.find(cid);
                        if (it != idx.m_resourceIdToIdx.end()) {
                            candResIndices.push_back(it->second);
                        }
                    }
                    for (uint32_t rIdx : extraPortMachineRecipes[mi]) {
                        for (uint32_t resIdx : candResIndices) {
                            idx.m_recipeExtraPorts[rIdx].push_back(
                                ExtraPortIncidence{resIdx, mIdx, isInput, /*from_default_eval=*/false, 0.0});
                            if (isInput) {
                                idx.m_consumersOf[resIdx].push_back(rIdx);
                                idx.m_recipeHasAnyExtraInput[rIdx] = 1;
                            } else {
                                idx.m_producersOf[resIdx].push_back(rIdx);
                                idx.m_recipeHasAnyExtraOutput[rIdx] = 1;
                            }
                        }
                    }
                }
            }
        }
    }

    for (size_t i = 0; i < numRes; ++i) {
        sortUnique(idx.m_producersOf[i]);
        sortUnique(idx.m_consumersOf[i]);
    }

    // 6. Classify extractor recipes (in = [], no active non-energy extra_in, non-energy out)
    //    & disposal sink recipes (out = [])
    // Track `recipeHasAnyZeroInMachine` ignoring visibility so Rule R1 never promotes a resource
    // whose only extractor is hidden by globals into an orphan raw, while `m_isExtractorRecipe`
    // checks currently visible machines so recipes whose only visible machine consumes an active
    // non-energy extra_port (e.g. Mindustry Erekir Reinforced Pump consuming Hydrogen for Slag)
    // remain normal crafting recipes instead of being skipped as extractors.
    std::vector<uint8_t> recipeHasAnyZeroInMachine(numRec, 0);
    for (size_t r = 0; r < numRec; ++r) {
        const uint32_t rIdx = static_cast<uint32_t>(r);
        const bool hasStaticIn = !idx.m_recipeStaticInputs[rIdx].empty();
        const bool hasAnyIn = hasStaticIn || (idx.m_recipeHasAnyExtraInput[rIdx] != 0);
        const bool hasAnyOut = !idx.m_recipeStaticOutputs[rIdx].empty() ||
                               (idx.m_recipeHasAnyExtraOutput[rIdx] != 0);

        if (!hasStaticIn && hasAnyOut) {
            // Pure energy generators/converters whose outputs are exclusively rate_invariant
            // (e.g. Solar Panel, Geothermal Generator, Electric Heater) are normal generator
            // recipes, NOT raw material extractors.
            bool hasNonEnergyOut = false;
            for (uint32_t outRes : idx.m_recipeStaticOutputs[rIdx]) {
                if (!idx.m_isRateInvariantRes[outRes]) {
                    hasNonEnergyOut = true;
                    break;
                }
            }
            if (!hasNonEnergyOut) {
                for (const auto& ep : idx.m_recipeExtraPorts[rIdx]) {
                    if (!ep.is_input && !idx.m_isRateInvariantRes[ep.res_idx]) {
                        hasNonEnergyOut = true;
                        break;
                    }
                }
            }

            if (hasNonEnergyOut) {
                idx.m_isStrictWorldExtractor[rIdx] = 1;
                const gamedata::Recipe& rec = pkg.recipes[rIdx];
                std::vector<uint32_t> visibleZeroInMachines;
                for (uint32_t mIdx : idx.m_recipeCompatibleMachineIndices[rIdx]) {
                    if (recMachHasNonEnergyExtraIn.find(packRecMachKey(rIdx, mIdx)) ==
                        recMachHasNonEnergyExtraIn.end()) {
                        recipeHasAnyZeroInMachine[rIdx] = 1;
                        const gamedata::Profile* prof = pkg.findProfile(pkg.machines[mIdx].profile);
                        if (gamedata::isMachineVisibleForRecipe(
                                pkg, idx.m_visibility, globals, mIdx, prof, rec)) {
                            visibleZeroInMachines.push_back(mIdx);
                        }
                    }
                }
                if (!visibleZeroInMachines.empty()) {
                    sortUnique(visibleZeroInMachines);
                    idx.m_extractorMachines[rIdx] = std::move(visibleZeroInMachines);
                    idx.m_isExtractorRecipe[rIdx] = 1;
                    if (idx.m_visibility.isRecipeVisible(rIdx)) {
                        idx.m_packHasExtractors = true;
                    }
                    for (uint32_t outRes : idx.m_recipeStaticOutputs[rIdx]) {
                        idx.m_extractorsOf[outRes].push_back(rIdx);
                    }
                    for (const auto& ep : idx.m_recipeExtraPorts[rIdx]) {
                        if (!ep.is_input) {
                            idx.m_extractorsOf[ep.res_idx].push_back(rIdx);
                        }
                    }
                }
            }
        }
        if (hasAnyIn && !hasAnyOut) {
            idx.m_isDisposalRecipe[rIdx] = 1;
            idx.m_disposalRecipes.push_back(rIdx);
            for (uint32_t inRes : idx.m_recipeStaticInputs[rIdx]) {
                idx.m_disposalByRes[inRes].push_back(rIdx);
            }
            for (const auto& ep : idx.m_recipeExtraPorts[rIdx]) {
                if (ep.is_input) {
                    idx.m_disposalByRes[ep.res_idx].push_back(rIdx);
                }
            }
        }
    }
    for (size_t i = 0; i < numRes; ++i) {
        sortUnique(idx.m_extractorsOf[i]);
        sortUnique(idx.m_disposalByRes[i]);
    }

    // 7. Natural Raw Resource Classification (Rule R1, §2.2)
    // Optional explicit resource.raw (true/false) overrides Rule R1 directly so packs can
    // mark ambient resources (e.g. Water, Air, Wood) as raw without extractors or prevent
    // uncraftable quest/non-raw items from becoming free auto-raw inputs.
    // Non-extractor producers are checked across all pack recipes (ignoring visibility) so hiding
    // an endgame recipe via Project Globals never promotes its output into a free raw resource.
    // Rate-invariant energy resources (e.g. power, heat) that have producers are never natural
    // raws, so targeting power or enabling power_mode=resource synthesizes real power plants.
    for (size_t i = 0; i < numRes; ++i) {
        const uint32_t resIdx = static_cast<uint32_t>(i);
        if (pkg.resources[resIdx].raw.has_value()) {
            if (*pkg.resources[resIdx].raw) {
                idx.m_isNaturalRaw[resIdx] = 1;
                idx.m_isExplicitRaw[resIdx] = 1;
                idx.m_naturalRawResources.push_back(resIdx);
            }
            continue;
        }
        if (idx.m_isRateInvariantRes[resIdx] && !idx.m_producersOf[resIdx].empty()) {
            continue;
        }
        bool hasVisibleExtractor = false;
        bool hasAnyExtractor = false;
        bool hasAnyNonLoopNonExtractor = false;

        for (uint32_t rIdx : idx.m_producersOf[resIdx]) {
            if (idx.m_isExtractorRecipe[rIdx]) {
                hasAnyExtractor = true;
                if (idx.m_visibility.isRecipeVisible(rIdx)) {
                    hasVisibleExtractor = true;
                    break;
                }
                continue;
            }
            if (recipeHasAnyZeroInMachine[rIdx]) {
                hasAnyExtractor = true;
                continue;
            }
            // Check whether this recipe is a non-loop (or net-positive loop) producer of resIdx
            const auto& inVec = idx.m_recipeStaticInputs[rIdx];
            const bool alsoConsumes = std::binary_search(inVec.begin(), inVec.end(), resIdx);
            bool netPosLoop = false;
            if (alsoConsumes) {
                auto loopIt = recipeNetPositiveSelfLoop.find(rIdx);
                if (loopIt != recipeNetPositiveSelfLoop.end()) {
                    netPosLoop = std::find(loopIt->second.begin(), loopIt->second.end(), resIdx) !=
                                 loopIt->second.end();
                }
            }
            if (!alsoConsumes || netPosLoop) {
                hasAnyNonLoopNonExtractor = true;
            }
        }

        if (hasVisibleExtractor || (!hasAnyExtractor && !hasAnyNonLoopNonExtractor)) {
            idx.m_isNaturalRaw[resIdx] = 1;
            idx.m_naturalRawResources.push_back(resIdx);
        }
    }

    // 8. Resource-kind median port-amount scale factors
    idx.m_kindUnitScale.reserve(kindIds.size());
    std::vector<double> kindMedians(kindIds.size(), 1.0);
    for (size_t k = 0; k < kindIds.size(); ++k) {
        auto& vals = kindAmounts[k];
        double med = 1.0;
        if (!vals.empty()) {
            const size_t mid = vals.size() / 2;
            std::nth_element(vals.begin(), vals.begin() + mid, vals.end());
            med = vals[mid];
            if ((vals.size() & 1u) == 0 && mid > 0) {
                const double lo = *std::max_element(vals.begin(), vals.begin() + mid);
                med = 0.5 * (lo + med);
            }
            if (!std::isfinite(med) || med <= 0.0) {
                med = 1.0;
            }
        }
        kindMedians[k] = med;
        idx.m_kindUnitScale[kindIds[k]] = med;
    }
    idx.m_resourceUnitScale.resize(numRes, 1.0);
    for (size_t i = 0; i < numRes; ++i) {
        double scale = kindMedians[resKindIdx[i]];
        // For non-item kinds (e.g. fluids/gases), take max(kindMedian, perResourceMedian) so
        // bulk chemical gases (e.g. 1000-2000 L O2/H2/Cl2/N2) are not distorted 5x-9x by
        // ubiquitous small-volume molten-metal recipes (e.g. 144 L ingots dragging kind median to 216 L).
        if (kindIds[resKindIdx[i]] != "item" && !nonItemResAmounts[i].empty()) {
            auto& vals = nonItemResAmounts[i];
            const size_t mid = vals.size() / 2;
            std::nth_element(vals.begin(), vals.begin() + mid, vals.end());
            double rmed = vals[mid];
            if ((vals.size() & 1u) == 0 && mid > 0) {
                const double lo = *std::max_element(vals.begin(), vals.begin() + mid);
                rmed = 0.5 * (lo + rmed);
            }
            if (std::isfinite(rmed) && rmed > 0.0) {
                scale = std::max(scale, rmed);
            }
        }
        idx.m_resourceUnitScale[i] = scale;
    }

    idx.m_extraPortMachineRecipes = std::move(extraPortMachineRecipes);
    idx.m_buildTimeMs = absl::ToDoubleMilliseconds(absl::Now() - tStart);
    return idx;
}

bool CatalogIncidenceIndex::isNaturalRaw(std::string_view resId) const {
    auto it = m_resourceIdToIdx.find(resId);
    return (it != m_resourceIdToIdx.end()) && isNaturalRaw(it->second);
}

bool CatalogIncidenceIndex::isExplicitRaw(std::string_view resId) const {
    auto it = m_resourceIdToIdx.find(resId);
    return (it != m_resourceIdToIdx.end()) && isExplicitRaw(it->second);
}

const std::vector<uint32_t>& CatalogIncidenceIndex::producersOf(uint32_t resIdx) const {
    static const std::vector<uint32_t> kEmpty;
    return (resIdx < m_producersOf.size()) ? m_producersOf[resIdx] : kEmpty;
}

const std::vector<uint32_t>& CatalogIncidenceIndex::consumersOf(uint32_t resIdx) const {
    static const std::vector<uint32_t> kEmpty;
    return (resIdx < m_consumersOf.size()) ? m_consumersOf[resIdx] : kEmpty;
}

const std::vector<uint32_t>& CatalogIncidenceIndex::extractorsOf(uint32_t resIdx) const {
    static const std::vector<uint32_t> kEmpty;
    return (resIdx < m_extractorsOf.size()) ? m_extractorsOf[resIdx] : kEmpty;
}

const std::vector<uint32_t>& CatalogIncidenceIndex::disposalRecipesFor(uint32_t resIdx) const {
    static const std::vector<uint32_t> kEmpty;
    return (resIdx < m_disposalByRes.size()) ? m_disposalByRes[resIdx] : kEmpty;
}

double CatalogIncidenceIndex::kindUnitScale(std::string_view kindId) const {
    auto it = m_kindUnitScale.find(std::string(kindId));
    return (it != m_kindUnitScale.end()) ? it->second : 1.0;
}

double CatalogIncidenceIndex::resourceUnitScale(uint32_t resIdx) const {
    return (resIdx < m_resourceUnitScale.size()) ? m_resourceUnitScale[resIdx] : 1.0;
}

bool CatalogIncidenceIndex::isLinearMetric(std::string_view metricId) const {
    return m_linearMetricIds.count(std::string(metricId)) > 0;
}

std::optional<std::string> CatalogIncidenceIndex::primaryPowerMetricId() const {
    if (m_linearMetricIds.count("power") > 0) {
        return std::string("power");
    }
    return std::nullopt;
}

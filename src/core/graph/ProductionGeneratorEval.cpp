#include "core/graph/ProductionGeneratorInternal.h"

#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <limits>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "core/data/NodeEvaluator.h"
#include "core/expr/UserMathExpr.h"

namespace {

std::string toAsciiLower(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (unsigned char c : s) {
        out.push_back(static_cast<char>(std::tolower(c)));
    }
    return out;
}

bool startsWithAsciiLower(std::string_view s, std::string_view prefix) {
    if (s.size() < prefix.size()) return false;
    for (size_t i = 0; i < prefix.size(); ++i) {
        if (std::tolower(static_cast<unsigned char>(s[i])) != prefix[i]) {
            return false;
        }
    }
    return true;
}

bool isAlternateRecipe(const gamedata::Recipe& r) {
    if (auto it = r.attrs.find("alternate");
        it != r.attrs.end() && it->second.isBool() && it->second.asBool()) {
        return true;
    }
    if (auto it = r.attrs.find("is_alternate");
        it != r.attrs.end() && it->second.isBool() && it->second.asBool()) {
        return true;
    }
    if (startsWithAsciiLower(r.id, "alt-") ||
        startsWithAsciiLower(r.id, "alt_") ||
        startsWithAsciiLower(r.id, "alternate-") ||
        startsWithAsciiLower(r.id, "alternate_") ||
        startsWithAsciiLower(r.name, "alternate:") ||
        startsWithAsciiLower(r.name, "alternate ")) {
        return true;
    }
    return false;
}

bool candidateDominates(
    const generator_detail::EvaluatedCandidate& a,
    const generator_detail::EvaluatedCandidate& b,
    const std::vector<uint32_t>& objectiveMetricIndices,
    const std::vector<uint32_t>& allLinearMetricIndices) {
    if (a.recipe_idx != b.recipe_idx) return false;
    double alpha = 1.0;
    if (!generator_detail::checkProportionalCandidateStoich(a, b, alpha)) return false;
    if (!a.is_preferred_machine && b.is_preferred_machine) return false;

    const double timeA = a.craft_time_s / alpha;
    const double timeB = b.craft_time_s;
    const double timeTol = 1e-9 * std::max(1.0, std::max(timeA, timeB));
    if (timeA > timeB + timeTol) return false;

    bool strictlyBetter = (timeA < timeB - timeTol) ||
                          (a.is_preferred_machine && !b.is_preferred_machine);

    auto getNormMetric = [](const generator_detail::EvaluatedCandidate& c,
                            uint32_t mIdx,
                            double div) -> double {
        auto it = c.metric_per_craft.find(mIdx);
        return (it != c.metric_per_craft.end() && std::isfinite(it->second))
            ? (std::max(0.0, it->second) / div)
            : 0.0;
    };

    for (uint32_t mIdx : objectiveMetricIndices) {
        const double valA = getNormMetric(a, mIdx, alpha);
        const double valB = getNormMetric(b, mIdx, 1.0);
        const double mTol = 1e-9 * std::max(1.0, std::max(valA, valB));
        if (valA > valB + mTol) {
            return false;
        }
        if (valA < valB - mTol) {
            strictlyBetter = true;
        }
    }

    const double wTol = 1e-9 * std::max(1.0, std::max(a.complexity_weight, b.complexity_weight));
    if (a.complexity_weight > b.complexity_weight + wTol) {
        return false;
    }
    if (a.complexity_weight < b.complexity_weight - wTol) {
        strictlyBetter = true;
    }

    if (strictlyBetter) {
        return true;
    }

    // Identical proportional stoichiometry, speed, preference, and active objective metrics:
    // break ties by preferring lower values across all pack linear metrics (e.g. lower power
    // on a 1-tick overclock plateau), then lower machine_idx, then lower variant_order.
    bool anyMetricBetter = false;
    for (uint32_t lmIdx : allLinearMetricIndices) {
        const double valA = getNormMetric(a, lmIdx, alpha);
        const double valB = getNormMetric(b, lmIdx, 1.0);
        const double mTol = 1e-9 * std::max(1.0, std::max(valA, valB));
        if (valA > valB + mTol) {
            return false;
        }
        if (valA < valB - mTol) {
            anyMetricBetter = true;
        }
    }
    if (anyMetricBetter) {
        return true;
    }
    if (a.machine_idx != b.machine_idx) {
        return a.machine_idx < b.machine_idx;
    }
    return a.variant_order < b.variant_order;
}

std::optional<std::string> findNumericTierAttr(const gamedata::OptionSet& oset) {
    auto isValidNumericAttr = [&](const std::string& name) -> bool {
        auto it = oset.attrs.find(name);
        if (it == oset.attrs.end() || it->second.type != expr::AttrType::Number) {
            return false;
        }
        bool hasFirst = false;
        double firstVal = 0.0;
        for (const auto& opt : oset.options) {
            auto ait = opt.attrs.find(name);
            double v = it->second.default_value.isNumber() ? it->second.default_value.asNumber() : 0.0;
            if (ait != opt.attrs.end() && ait->second.isNumber()) {
                v = ait->second.asNumber();
            }
            if (!std::isfinite(v)) continue;
            if (!hasFirst) {
                hasFirst = true;
                firstVal = v;
            } else if (std::abs(v - firstVal) > 1e-9) {
                return true;
            }
        }
        return false;
    };

    if (isValidNumericAttr("t")) return std::string("t");
    if (isValidNumericAttr("tier")) return std::string("tier");
    if (isValidNumericAttr("level")) return std::string("level");
    return std::nullopt;
}

} // namespace

namespace generator_detail {

void materializeCandidateParams(
    const gamedata::GamePackage& pkg,
    EvaluatedCandidate& cand) {
    if (cand.params_materialized) {
        return;
    }
    const expr::PackEvalIndex* packIdx = pkg.base_eval_env.pack_index;
    cand.params.reserve(cand.fast_params.size());
    for (const auto& [pIdx, fv] : cand.fast_params) {
        if (pIdx >= pkg.parameters.size()) continue;
        const std::string& pid = pkg.parameters[pIdx].id;
        switch (fv.kind) {
            case expr::FastValKind::Number:
                cand.params[pid] = gamedata::ParamValue::number(fv.d);
                break;
            case expr::FastValKind::Bool:
                cand.params[pid] = gamedata::ParamValue::boolean(fv.b);
                break;
            case expr::FastValKind::IndexedOption:
                if (packIdx != nullptr && fv.opt.set_idx >= 0 && fv.opt.opt_idx >= 0) {
                    cand.params[pid] = gamedata::ParamValue::string(
                        packIdx->option_sets[static_cast<size_t>(fv.opt.set_idx)]
                            .option_keys[static_cast<size_t>(fv.opt.opt_idx)]);
                } else {
                    cand.params[pid] = gamedata::ParamValue::null();
                }
                break;
            case expr::FastValKind::IndexedResource:
                if (packIdx != nullptr && fv.res_idx >= 0) {
                    cand.params[pid] = gamedata::ParamValue::string(
                        packIdx->resource_ids[static_cast<size_t>(fv.res_idx)]);
                } else {
                    cand.params[pid] = gamedata::ParamValue::null();
                }
                break;
            case expr::FastValKind::StringPtr:
                cand.params[pid] = fv.str_ptr
                    ? gamedata::ParamValue::string(*fv.str_ptr)
                    : gamedata::ParamValue::null();
                break;
            default:
                cand.params[pid] = gamedata::ParamValue::null();
                break;
        }
    }
    cand.params_materialized = true;
}

bool checkProportionalCandidateStoich(
    const EvaluatedCandidate& a,
    const EvaluatedCandidate& b,
    double& outAlpha) {
    // Returns true iff a's stoichiometry equals alpha * b's stoichiometry for some alpha > 0
    // (a_amt == alpha * b_amt for every input and output port).
    if (a.is_extractor != b.is_extractor || a.is_disposal != b.is_disposal) return false;
    if (a.in_amounts.size() != b.in_amounts.size() ||
        a.out_amounts.size() != b.out_amounts.size()) {
        return false;
    }
    double alpha = -1.0;
    auto matchMap = [&](const FlatResAmountMap& mapA,
                        const FlatResAmountMap& mapB) -> bool {
        auto itA = mapA.begin();
        auto itB = mapB.begin();
        while (itA != mapA.end()) {
            if (itA->first != itB->first) return false;
            if (itA->second <= kZeroEps || itB->second <= kZeroEps) return false;
            const double ratio = itA->second / itB->second;
            if (!std::isfinite(ratio) || ratio <= kZeroEps) return false;
            if (alpha < 0.0) {
                alpha = ratio;
            } else if (std::abs(itB->second * alpha - itA->second) > 1e-6 * std::max(1.0, itA->second)) {
                return false;
            }
            ++itA;
            ++itB;
        }
        return true;
    };
    if (!matchMap(a.out_amounts, b.out_amounts)) return false;
    if (!matchMap(a.in_amounts, b.in_amounts)) return false;
    if (alpha <= 0.0) return false;
    outAlpha = alpha;
    return true;
}

std::optional<double> optionNumericAttr(
    const gamedata::OptionSet& oset,
    const gamedata::OptionDef& opt,
    const std::string& attrName) {
    if (auto ait = opt.attrs.find(attrName); ait != opt.attrs.end() && ait->second.isNumber()) {
        const double v = ait->second.asNumber();
        return std::isfinite(v) ? std::optional<double>(v) : std::nullopt;
    }
    if (auto dit = oset.attrs.find(attrName);
        dit != oset.attrs.end() && dit->second.default_value.isNumber()) {
        const double v = dit->second.default_value.asNumber();
        return std::isfinite(v) ? std::optional<double>(v) : std::nullopt;
    }
    return std::nullopt;
}

std::vector<ProgressionTierCap> detectProgressionTierCaps(
    const gamedata::GamePackage& pkg,
    const gamedata::ResolvedGlobals& globals) {
    std::vector<ProgressionTierCap> caps;
    if (pkg.globals.empty()) return caps;

    std::unordered_set<std::string> visGlobals;
    auto collectRefs = [&](const gamedata::BoolOrExpr& be) {
        if (!be.is_present || be.is_literal) return;
        for (const std::string& g : be.compiled_expr.referenced_globals) {
            visGlobals.insert(g);
        }
    };
    for (const auto& prof : pkg.profiles) {
        collectRefs(prof.visible_if);
        collectRefs(prof.recipe_visible_if);
    }
    for (const auto& mach : pkg.machines) {
        collectRefs(mach.visible_if);
    }

    for (const auto& gdef : pkg.globals) {
        if (visGlobals.count(gdef.id) == 0) continue;
        auto rvIt = globals.resolved_values.find(gdef.id);
        if (rvIt == globals.resolved_values.end()) continue;

        if (gdef.type == gamedata::ParameterType::Enum && rvIt->second.isString()) {
            const gamedata::OptionSet* oset = pkg.findOptionSet(gdef.option_set);
            if (oset == nullptr || oset->options.size() < 2) continue;
            const auto tierAttr = findNumericTierAttr(*oset);
            if (!tierAttr.has_value()) continue;
            const gamedata::OptionDef* selOpt = oset->findOption(rvIt->second.asString());
            if (selOpt == nullptr) continue;
            const auto capVal = optionNumericAttr(*oset, *selOpt, *tierAttr);
            if (!capVal.has_value()) continue;

            ProgressionTierCap cap;
            cap.global_id = gdef.id;
            cap.attr_name = *tierAttr;
            cap.cap_value = *capVal;
            cap.is_enum_global = true;
            cap.option_keys.reserve(oset->options.size());
            for (const auto& opt : oset->options) {
                cap.option_keys.insert(opt.key);
            }
            caps.push_back(std::move(cap));
        } else if ((gdef.type == gamedata::ParameterType::Int ||
                    gdef.type == gamedata::ParameterType::Number) &&
                   rvIt->second.isNumber() && std::isfinite(rvIt->second.asNumber())) {
            const std::string lowId = toAsciiLower(gdef.id);
            if (lowId.find("tier") == std::string::npos &&
                lowId.find("level") == std::string::npos &&
                lowId.find("max_") == std::string::npos) {
                continue;
            }
            ProgressionTierCap cap;
            cap.global_id = gdef.id;
            cap.cap_value = rvIt->second.asNumber();
            cap.is_enum_global = false;
            caps.push_back(std::move(cap));
        }
    }
    return caps;
}

std::optional<ParamTierCap> matchParamTierCap(
    const gamedata::ParameterDef& pdef,
    const gamedata::OptionSet* oset,
    const std::vector<ProgressionTierCap>& caps) {
    if (pdef.type != gamedata::ParameterType::Enum || oset == nullptr || oset->options.size() < 2) {
        return std::nullopt;
    }
    for (const auto& cap : caps) {
        if (cap.is_enum_global) {
            std::string matchedAttr;
            if (auto it = oset->attrs.find(cap.attr_name);
                it != oset->attrs.end() && it->second.type == expr::AttrType::Number) {
                matchedAttr = cap.attr_name;
            } else if (auto fallback = findNumericTierAttr(*oset); fallback.has_value()) {
                matchedAttr = *fallback;
            } else {
                continue;
            }
            size_t keyOverlap = 0;
            for (const auto& opt : oset->options) {
                if (cap.option_keys.count(opt.key) > 0) {
                    ++keyOverlap;
                }
            }
            if (keyOverlap >= 2) {
                return ParamTierCap{matchedAttr, cap.cap_value};
            }
        } else {
            if (!pdef.allowed_if.is_present) continue;
            if (auto tierAttr = findNumericTierAttr(*oset); tierAttr.has_value()) {
                return ParamTierCap{*tierAttr, cap.cap_value};
            }
        }
    }
    return std::nullopt;
}

bool isAutoTierEnumParamWithCaps(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const std::vector<ProgressionTierCap>& caps) {
    if (pdef.type != gamedata::ParameterType::Enum) return false;
    if (pdef.has_default || !pdef.allowed_if.is_present) return false;
    const gamedata::OptionSet* oset = pkg.findOptionSet(pdef.option_set);
    if (oset == nullptr || oset->options.size() < 2) return false;
    if (!caps.empty()) {
        return matchParamTierCap(pdef, oset, caps).has_value();
    }
    return findNumericTierAttr(*oset).has_value();
}

void GenerateContext::buildExtraPortOverlay() {
    // Per-request extra_port incidence overlay when `req.default_param_overrides` toggles
    // conditional extra_ports (e.g. Eye of Harmony `eoh_time_dilation_tier=t1` enabling
    // `eoh_failure_spacetime` or `astral_arrays > 0` swapping H/He for Raw Star Matter).
    // Zero cost when `req.default_param_overrides` is empty.
    const absl::Time tOverlayStart = absl::Now();

    overrideRecipeExtraPorts.clear();
    overrideProducersOf.clear();
    hasOverrideExtraPorts.clear();
    hasOverrideProducers.clear();
    overrideRecHasExtraIn.clear();
    overrideRecHasExtraOut.clear();
    overrideMachOverridden.clear();

    if (!req.default_param_overrides.empty()) {
        std::vector<uint32_t> affectedMachines;
        for (size_t mi = 0; mi < numMach; ++mi) {
            if (blacklistedMachines[mi]) continue;
            const gamedata::Profile* prof = machineProfilePtr[mi];
            if (prof == nullptr || prof->extra_ports.empty()) continue;
            bool touchesParam = false;
            for (const std::string& pid : prof->params) {
                if (req.default_param_overrides.find(pid) != req.default_param_overrides.end()) {
                    touchesParam = true;
                    break;
                }
            }
            if (touchesParam) {
                affectedMachines.push_back(static_cast<uint32_t>(mi));
            }
        }
        if (!affectedMachines.empty()) {
            overrideMachOverridden.assign(numMach, 0);
            for (uint32_t mIdx : affectedMachines) overrideMachOverridden[mIdx] = 1;

            std::unordered_map<uint32_t, std::vector<CatalogIncidenceIndex::ExtraPortIncidence>> newMachEntriesByRec;
            std::unordered_map<uint32_t, std::vector<uint32_t>> addedProducersByRes;
            std::unordered_set<uint32_t> touchedRecs;
            std::vector<uint32_t> machRecBatch;

            for (uint32_t mIdx : affectedMachines) {
                if (mIdx >= index.m_extraPortMachineRecipes.size()) continue;
                const auto& preRecs = index.m_extraPortMachineRecipes[mIdx];
                if (preRecs.empty()) continue;
                machRecBatch.clear();
                machRecBatch.reserve(preRecs.size());
                for (uint32_t rIdx : preRecs) {
                    if (!blacklistedRecipes[rIdx] && index.m_visibility.isRecipeVisible(rIdx)) {
                        machRecBatch.push_back(rIdx);
                        touchedRecs.insert(rIdx);
                    }
                }
                if (machRecBatch.empty()) continue;
                gamedata::evaluateMachineExtraPortsBatch(
                    *pkg,
                    pkg->machines[mIdx],
                    machRecBatch,
                    globals,
                    &index.m_visibility,
                    [&](uint32_t rIdx, const std::vector<gamedata::EvaluatedExtraPortEntry>& entries) {
                        auto& dest = newMachEntriesByRec[rIdx];
                        for (const auto& ep : entries) {
                            auto rit = index.m_resourceIdToIdx.find(ep.resource_id);
                            if (rit == index.m_resourceIdToIdx.end()) continue;
                            const uint32_t resIdx = rit->second;
                            dest.push_back(CatalogIncidenceIndex::ExtraPortIncidence{
                                resIdx, mIdx, ep.is_input, /*from_default_eval=*/true, ep.amount_per_craft
                            });
                            if (!ep.is_input) {
                                addedProducersByRes[resIdx].push_back(rIdx);
                            }
                        }
                    },
                    &req.default_param_overrides);
            }

            if (!touchedRecs.empty()) {
                hasOverrideExtraPorts.assign(numRec, 0);
                overrideRecHasExtraIn.assign(numRec, 0);
                overrideRecHasExtraOut.assign(numRec, 0);
                for (uint32_t rIdx : touchedRecs) {
                    std::vector<CatalogIncidenceIndex::ExtraPortIncidence> merged;
                    for (const auto& ep : index.m_recipeExtraPorts[rIdx]) {
                        if (ep.machine_idx < overrideMachOverridden.size() &&
                            overrideMachOverridden[ep.machine_idx] &&
                            ep.from_default_eval) {
                            continue;
                        }
                        merged.push_back(ep);
                    }
                    if (auto nit = newMachEntriesByRec.find(rIdx); nit != newMachEntriesByRec.end()) {
                        for (const auto& ep : nit->second) merged.push_back(ep);
                    }
                    for (const auto& ep : merged) {
                        if (ep.is_input) overrideRecHasExtraIn[rIdx] = 1;
                        else overrideRecHasExtraOut[rIdx] = 1;
                    }
                    hasOverrideExtraPorts[rIdx] = 1;
                    overrideRecipeExtraPorts[rIdx] = std::move(merged);
                }
                if (!addedProducersByRes.empty()) {
                    hasOverrideProducers.assign(numRes, 0);
                }
                for (auto& [resIdx, extraProds] : addedProducersByRes) {
                    std::vector<uint32_t> merged = index.m_producersOf[resIdx];
                    merged.insert(merged.end(), extraProds.begin(), extraProds.end());
                    sortUnique(merged);
                    hasOverrideProducers[resIdx] = 1;
                    overrideProducersOf[resIdx] = std::move(merged);
                }
            }
        }
    }

    accumPruneMs += absl::ToDoubleMilliseconds(absl::Now() - tOverlayStart);
}

void GenerateContext::initEvalMetadata() {
    const absl::Time tInitStart = absl::Now();

    // Precompute which machines declare resource_param on extra_ports (for Stage C collectUi fast path)
    machineHasExtraResourceParam.assign(numMach, 0);
    for (size_t mi = 0; mi < numMach; ++mi) {
        const gamedata::Profile* prof = pkg->findProfile(pkg->machines[mi].profile);
        if (prof == nullptr) continue;
        for (const auto& ep : prof->extra_ports) {
            if (ep.resource_param.has_value()) {
                machineHasExtraResourceParam[mi] = 1;
                break;
            }
        }
    }

    // Precompute progression tier caps, objective-active linear metrics, and per-profile
    // Pareto (Auto) enum expansion descriptors once per generate() call.
    progressionTierCaps = detectProgressionTierCaps(*pkg, globals);

    balancedPowerMetricId =
        (req.objective == GeneratorObjectiveKind::Balanced)
            ? index.primaryPowerMetricId()
            : std::nullopt;

    objectiveMetrics.clear();
    if (!req.objective_metric_id.empty() &&
        (req.objective == GeneratorObjectiveKind::MinimizeMetric ||
         (req.objective == GeneratorObjectiveKind::CustomWeighted && req.weights.metric_weight > 0.0))) {
        objectiveMetrics.push_back(req.objective_metric_id);
    } else if (balancedPowerMetricId.has_value()) {
        // Keep the full (craft_time, power) Pareto frontier alive during Stage C pruning so
        // lower-power machine tiers (e.g. LV/MV/HV) are not dominated away by faster overclocked tiers.
        objectiveMetrics.push_back(*balancedPowerMetricId);
    }

    objectiveMetricIndices.clear();
    for (const std::string& mid : objectiveMetrics) {
        if (auto mit = pkg->metric_index.find(mid); mit != pkg->metric_index.end()) {
            objectiveMetricIndices.push_back(static_cast<uint32_t>(mit->second));
        }
    }
    allLinearMetricIndices.clear();
    allLinearMetricIndices.reserve(index.m_linearMetrics.size());
    for (const auto& lm : index.m_linearMetrics) {
        if (auto mit = pkg->metric_index.find(lm.metric_id); mit != pkg->metric_index.end()) {
            allLinearMetricIndices.push_back(static_cast<uint32_t>(mit->second));
        }
    }

    profAutoEnumParams.clear();
    profHasCondPorts.clear();
    profAutoEnumParams.reserve(pkg->profiles.size());
    profHasCondPorts.reserve(pkg->profiles.size());
    for (const auto& prof : pkg->profiles) {
        const bool condPorts =
            !boolOrExprIsUnconditionallyTrue(prof.port_enabled) ||
            !boolOrExprIsUnconditionallyTrue(prof.input_enabled) ||
            !boolOrExprIsUnconditionallyTrue(prof.output_enabled);
        profHasCondPorts.emplace(prof.id, condPorts);

        std::vector<ProfileAutoEnumParam> list;
        for (size_t profSlot = 0; profSlot < prof.params.size(); ++profSlot) {
            const std::string& pid = prof.params[profSlot];
            if (req.default_param_overrides.count(pid) > 0) continue;
            if (req.fixed_default_enum_params.count(pid) > 0) continue;
            const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
            if (pdef == nullptr || pdef->type != gamedata::ParameterType::Enum) continue;
            const gamedata::OptionSet* oset = pkg->findOptionSet(pdef->option_set);
            if (oset == nullptr || oset->options.size() < 2) continue;

            const bool explicitAuto = (req.auto_enum_params.count(pid) > 0);
            const bool tierAuto =
                req.auto_expand_tier_enums &&
                isAutoTierEnumParamWithCaps(*pkg, *pdef, progressionTierCaps);
            if (!explicitAuto && !tierAuto) continue;

            ProfileAutoEnumParam aep;
            aep.param_id = pid;
            if (auto pit = pkg->parameter_index.find(pid); pit != pkg->parameter_index.end()) {
                aep.param_idx = static_cast<uint32_t>(pit->second);
            }
            aep.profile_param_slot = static_cast<int32_t>(profSlot);
            aep.option_set_idx = pdef->option_set_idx;
            aep.pdef = pdef;
            aep.oset = oset;
            aep.tier_cap = matchParamTierCap(*pdef, oset, progressionTierCaps);
            aep.base_probe_keys.reserve(oset->options.size());
            aep.base_probe_opt_indices.reserve(oset->options.size());
            for (size_t oi = 0; oi < oset->options.size(); ++oi) {
                const auto& opt = oset->options[oi];
                if (aep.tier_cap.has_value()) {
                    const auto val = optionNumericAttr(*oset, opt, aep.tier_cap->attr_name);
                    if (val.has_value() && *val > aep.tier_cap->cap_value + 1e-9) {
                        continue;
                    }
                }
                aep.base_probe_keys.emplace_back(oi, opt.key);
                aep.base_probe_opt_indices.emplace_back(oi, static_cast<int32_t>(oi));
            }
            list.push_back(std::move(aep));
        }
        if (!list.empty()) {
            profAutoEnumParams.emplace(prof.id, std::move(list));
        }
    }

    machineAutoEnumPtr.assign(numMach, nullptr);
    machineHasCondPorts.assign(numMach, 0);
    machineNeedsOverrideUi.assign(numMach, 0);
    machineFilteredAutoEnumKeys.clear();
    machineFilteredAutoEnumOptIndices.clear();
    for (size_t mi = 0; mi < numMach; ++mi) {
        const gamedata::Profile* prof = machineProfilePtr[mi];
        if (prof == nullptr) continue;
        if (auto it = profAutoEnumParams.find(prof->id); it != profAutoEnumParams.end()) {
            machineAutoEnumPtr[mi] = &it->second;
        }
        if (auto it = profHasCondPorts.find(prof->id); it != profHasCondPorts.end() && it->second) {
            machineHasCondPorts[mi] = 1;
        }
        if (!req.default_param_overrides.empty()) {
            for (const std::string& pid : prof->params) {
                if (req.default_param_overrides.find(pid) != req.default_param_overrides.end()) {
                    machineNeedsOverrideUi[mi] = 1;
                    break;
                }
            }
        }
    }

    accumPruneMs += absl::ToDoubleMilliseconds(absl::Now() - tInitStart);
}

void GenerateContext::stashStableEvalCacheForRetry() {
    if (!largeConeMode || recipeCacheable.empty()) return;
    std::unordered_map<uint32_t, std::vector<EvaluatedCandidate>> grouped;
    for (auto& cand : candidates) {
        const uint32_t rIdx = cand.recipe_idx;
        if (rIdx < recipeCacheable.size() && recipeCacheable[rIdx] &&
            stableEvalCache.find(rIdx) == stableEvalCache.end()) {
            grouped[rIdx].push_back(std::move(cand));
        }
    }
    for (auto& [rIdx, list] : grouped) {
        stableEvalCache.emplace(rIdx, std::move(list));
    }
    for (uint32_t blockedR : evalBlockedRecipesThisTier) {
        if (blockedR < recipeCacheable.size() && recipeCacheable[blockedR] &&
            stableEvalCache.find(blockedR) == stableEvalCache.end()) {
            stableEvalCache.emplace(blockedR, std::vector<EvaluatedCandidate>{});
        }
    }
}

void GenerateContext::evaluateRecipesBatch(const std::vector<uint32_t>& batch) {
    if (recipeCacheable.size() != numRec) {
        recipeCacheable.assign(numRec, 0);
    }

    auto getMachineFilteredProbeKeys = [&](uint32_t mIdx,
                                           size_t aepIdx,
                                           const ProfileAutoEnumParam& aep)
        -> const std::vector<std::pair<size_t, std::string>>& {
        const uint64_t cacheKey = (static_cast<uint64_t>(mIdx) << 32) | static_cast<uint64_t>(aepIdx);
        if (auto it = machineFilteredAutoEnumKeys.find(cacheKey);
            it != machineFilteredAutoEnumKeys.end()) {
            return it->second;
        }
        std::vector<std::string> rawKeys;
        rawKeys.reserve(aep.base_probe_keys.size());
        for (const auto& [_, key] : aep.base_probe_keys) {
            rawKeys.push_back(key);
        }
        const gamedata::Profile* prof = machineProfilePtr[mIdx];
        std::vector<std::string> kept = (prof != nullptr)
            ? gamedata::filterAllowedOptionKeysForMachine(
                  *pkg, pkg->machines[mIdx], *prof, *aep.pdef, globals, rawKeys)
            : rawKeys;
        std::vector<std::pair<size_t, std::string>> filtered;
        std::vector<std::pair<size_t, int32_t>> filteredOpts;
        filtered.reserve(kept.size());
        filteredOpts.reserve(kept.size());
        size_t ki = 0;
        for (const auto& [origIdx, key] : aep.base_probe_keys) {
            if (ki < kept.size() && kept[ki] == key) {
                filtered.emplace_back(origIdx, key);
                filteredOpts.emplace_back(origIdx, static_cast<int32_t>(origIdx));
                ++ki;
            }
        }
        machineFilteredAutoEnumOptIndices.emplace(cacheKey, std::move(filteredOpts));
        return machineFilteredAutoEnumKeys.emplace(cacheKey, std::move(filtered)).first->second;
    };

    auto getMachineFilteredProbeOptIndices = [&](uint32_t mIdx,
                                                 size_t aepIdx,
                                                 const ProfileAutoEnumParam& aep)
        -> const std::vector<std::pair<size_t, int32_t>>& {
        const uint64_t cacheKey = (static_cast<uint64_t>(mIdx) << 32) | static_cast<uint64_t>(aepIdx);
        if (auto it = machineFilteredAutoEnumOptIndices.find(cacheKey);
            it != machineFilteredAutoEnumOptIndices.end()) {
            return it->second;
        }
        (void)getMachineFilteredProbeKeys(mIdx, aepIdx, aep);
        return machineFilteredAutoEnumOptIndices.at(cacheKey);
    };

    auto extractCandidate = [&](uint32_t rIdx,
                                uint32_t mIdx,
                                const std::string& machId,
                                const std::unordered_map<std::string, gamedata::ParamValue>& params,
                                const gamedata::NodeEval& eval,
                                bool isPreferred,
                                bool isAlt,
                                std::vector<EvaluatedCandidate>& outList) {
        if (eval.status == gamedata::EvalStatus::BLOCKED ||
            eval.status == gamedata::EvalStatus::ERROR ||
            !std::isfinite(eval.craft_time_s) ||
            eval.craft_time_s <= kZeroEps) {
            if (!eval.messages.empty() && evalBlockMsgs.find(rIdx) == evalBlockMsgs.end()) {
                evalBlockMsgs[rIdx] = pkg->recipes[rIdx].name + ": " + eval.messages.front().text;
            }
            return;
        }

        EvaluatedCandidate cand;
        cand.recipe_idx = rIdx;
        cand.machine_idx = mIdx;
        cand.machine_id = machId;
        cand.params = eval.resolved_params;
        cand.params_materialized = true;
        for (const auto& [k, v] : params) {
            if (cand.params.find(k) == cand.params.end()) {
                cand.params[k] = v;
            }
        }
        cand.craft_time_s = eval.craft_time_s;
        cand.is_preferred_machine = isPreferred;
        cand.is_alternate = isAlt;
        cand.complexity_weight = pkg->effectiveMachineComplexityWeight(pkg->machines[mIdx]);
        cand.ports.reserve(eval.ports.size());
        cand.in_amounts.reserve(eval.ports.size());
        cand.out_amounts.reserve(eval.ports.size());

        bool hasActiveStaticIn = false;
        bool hasActiveNonEnergyExtraIn = false;
        bool hasActiveAnyIn = false;
        bool hasActiveAnyOut = false;
        bool hasActiveNonEnergyOut = false;

        for (const auto& ep : eval.ports) {
            if (!ep.active || ep.resource.empty() || !std::isfinite(ep.amount_per_craft) ||
                ep.amount_per_craft <= kZeroEps) {
                continue;
            }
            auto rit = index.m_resourceIdToIdx.find(ep.resource);
            if (rit == index.m_resourceIdToIdx.end()) continue;
            const uint32_t resIdx = rit->second;
            const bool isInput = (ep.dir != "out");

            cand.ports.push_back(EvaluatedCandidate::PortEntry{
                ep.slot_key, resIdx, isInput, ep.amount_per_craft
            });
            if (isInput) {
                cand.in_amounts[resIdx] += ep.amount_per_craft;
                hasActiveAnyIn = true;
                if (ep.slot_key.rfind("xin:", 0) != 0) {
                    hasActiveStaticIn = true;
                } else if (!index.isRateInvariant(resIdx)) {
                    hasActiveNonEnergyExtraIn = true;
                }
            } else {
                cand.out_amounts[resIdx] += ep.amount_per_craft;
                hasActiveAnyOut = true;
                if (!index.isRateInvariant(resIdx)) {
                    hasActiveNonEnergyOut = true;
                }
            }
        }

        if (cand.ports.empty()) {
            return;
        }

        cand.is_extractor = (!hasActiveStaticIn && !hasActiveNonEnergyExtraIn &&
                             hasActiveAnyOut && hasActiveNonEnergyOut);
        cand.is_disposal = (hasActiveAnyIn && !hasActiveAnyOut);

        if (cand.is_extractor && !req.include_extractor_nodes) {
            return;
        }
        if (cand.is_disposal && !req.allow_disposal_sinks) {
            return;
        }
        if (cand.is_disposal && hasCoProductTargets) {
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                if (amt > kZeroEps && isFixedTargetRes[resIdx]) {
                    return;
                }
            }
        }

        // Compute linear metric coefficients per craft/s
        for (const auto& mc : eval.metric_coeffs) {
            if (!mc.enabled) continue;
            auto gmit = pkg->metric_index.find(mc.metric_id);
            if (gmit == pkg->metric_index.end()) continue;
            const uint32_t mIdx = static_cast<uint32_t>(gmit->second);
            if (mc.form == gamedata::MetricFormKind::PerMachine && std::isfinite(mc.coeff)) {
                cand.metric_per_craft[mIdx] = mc.coeff * cand.craft_time_s;
            } else if (mc.form == gamedata::MetricFormKind::PerCraft && std::isfinite(mc.coeff)) {
                cand.metric_per_craft[mIdx] = mc.coeff;
            }
        }

        cand.variant_order = static_cast<uint32_t>(outList.size());
        outList.push_back(std::move(cand));
    };

    auto extractCandidateFast = [&](uint32_t rIdx,
                                    uint32_t mIdx,
                                    const std::string& machId,
                                    const gamedata::Profile& prof,
                                    const gamedata::NodeEvalScratch& scratch,
                                    bool isPreferred,
                                    bool isAlt,
                                    std::vector<EvaluatedCandidate>& outList) {
        if (scratch.used_fallback) {
            static const std::unordered_map<std::string, gamedata::ParamValue> kEmptyFallback;
            extractCandidate(rIdx, mIdx, machId, kEmptyFallback, scratch.fallback_eval,
                             isPreferred, isAlt, outList);
            return;
        }
        if (scratch.status == gamedata::EvalStatus::BLOCKED ||
            scratch.status == gamedata::EvalStatus::ERROR ||
            !std::isfinite(scratch.craft_time_s) ||
            scratch.craft_time_s <= kZeroEps) {
            if (!scratch.first_error_msg.empty() && evalBlockMsgs.find(rIdx) == evalBlockMsgs.end()) {
                evalBlockMsgs[rIdx] = pkg->recipes[rIdx].name + ": " + scratch.first_error_msg;
            }
            return;
        }

        EvaluatedCandidate cand;
        cand.recipe_idx = rIdx;
        cand.machine_idx = mIdx;
        cand.machine_id = machId;
        cand.craft_time_s = scratch.craft_time_s;
        cand.is_preferred_machine = isPreferred;
        cand.is_alternate = isAlt;
        cand.complexity_weight = pkg->effectiveMachineComplexityWeight(pkg->machines[mIdx]);
        cand.ports.reserve(scratch.active_ports.size());
        cand.in_amounts.reserve(scratch.active_ports.size());
        cand.out_amounts.reserve(scratch.active_ports.size());

        bool hasActiveStaticIn = false;
        bool hasActiveNonEnergyExtraIn = false;
        bool hasActiveAnyIn = false;
        bool hasActiveAnyOut = false;
        bool hasActiveNonEnergyOut = false;

        for (const auto& ep : scratch.active_ports) {
            if (!std::isfinite(ep.amount_per_craft) || ep.amount_per_craft <= kZeroEps) {
                continue;
            }
            cand.ports.push_back(EvaluatedCandidate::PortEntry{
                *ep.slot_key, ep.res_idx, ep.is_input, ep.amount_per_craft
            });
            if (ep.is_input) {
                cand.in_amounts[ep.res_idx] += ep.amount_per_craft;
                hasActiveAnyIn = true;
                if (!ep.is_extra) {
                    hasActiveStaticIn = true;
                } else if (!index.isRateInvariant(ep.res_idx)) {
                    hasActiveNonEnergyExtraIn = true;
                }
            } else {
                cand.out_amounts[ep.res_idx] += ep.amount_per_craft;
                hasActiveAnyOut = true;
                if (!index.isRateInvariant(ep.res_idx)) {
                    hasActiveNonEnergyOut = true;
                }
            }
        }

        if (cand.ports.empty()) {
            return;
        }

        cand.is_extractor = (!hasActiveStaticIn && !hasActiveNonEnergyExtraIn &&
                             hasActiveAnyOut && hasActiveNonEnergyOut);
        cand.is_disposal = (hasActiveAnyIn && !hasActiveAnyOut);

        if (cand.is_extractor && !req.include_extractor_nodes) {
            return;
        }
        if (cand.is_disposal && !req.allow_disposal_sinks) {
            return;
        }
        if (cand.is_disposal && hasCoProductTargets) {
            for (const auto& [resIdx, amt] : cand.in_amounts) {
                if (amt > kZeroEps && isFixedTargetRes[resIdx]) {
                    return;
                }
            }
        }

        cand.metric_per_craft.reserve(scratch.linear_metrics.size());
        for (const auto& mc : scratch.linear_metrics) {
            if (mc.metric_idx == UINT32_MAX || !std::isfinite(mc.coeff)) continue;
            if (mc.form == gamedata::MetricFormKind::PerMachine) {
                cand.metric_per_craft[mc.metric_idx] = mc.coeff * cand.craft_time_s;
            } else if (mc.form == gamedata::MetricFormKind::PerCraft) {
                cand.metric_per_craft[mc.metric_idx] = mc.coeff;
            }
        }

        cand.fast_params.reserve(prof.resolved_param_indices.size());
        for (uint32_t gpi : prof.resolved_param_indices) {
            if (gpi < scratch.param_fast.size() &&
                scratch.param_fast_gen[gpi] == scratch.param_gen) {
                cand.fast_params.emplace_back(gpi, scratch.param_fast[gpi]);
            }
        }
        cand.params_materialized = false;

        cand.variant_order = static_cast<uint32_t>(outList.size());
        outList.push_back(std::move(cand));
    };

    auto pruneParetoCandidates = [&](std::vector<EvaluatedCandidate>& list) {
        if (list.size() <= 1) return;
        std::vector<EvaluatedCandidate> kept;
        kept.reserve(list.size());
        for (size_t i = 0; i < list.size(); ++i) {
            bool dominated = false;
            for (size_t j = 0; j < list.size(); ++j) {
                if (i == j) continue;
                if (candidateDominates(list[j], list[i], objectiveMetricIndices, allLinearMetricIndices)) {
                    dominated = true;
                    break;
                }
            }
            if (!dominated) {
                kept.push_back(std::move(list[i]));
            }
        }
        list = std::move(kept);
    };

    gamedata::NodeEvalScratch evalScratch;

    auto expandAutoEnumForSeedFast = [&](uint32_t rIdx,
                                         uint32_t mIdx,
                                         const gamedata::Machine& mach,
                                         const gamedata::Recipe& rec,
                                         const gamedata::Profile& prof,
                                         const std::vector<ProfileAutoEnumParam>& aepList,
                                         bool isPreferred,
                                         bool isAlt,
                                         std::vector<EvaluatedCandidate>& outList) {
        const size_t beforeCount = outList.size();
        const bool seedUsedFallback = evalScratch.used_fallback;
        const bool seedOk = (evalScratch.status != gamedata::EvalStatus::BLOCKED &&
                             evalScratch.status != gamedata::EvalStatus::ERROR);

        // Capture seed visibility & base option indices BEFORE extractCandidateFast/next eval
        const size_t aepCount = aepList.size();
        const bool canUseFastLoop =
            !seedUsedFallback &&
            (pkg->base_eval_env.pack_index != nullptr) &&
            std::all_of(aepList.begin(), aepList.end(), [](const ProfileAutoEnumParam& a) {
                return a.param_idx != UINT32_MAX && a.profile_param_slot >= 0 && a.option_set_idx >= 0;
            });

        if (!canUseFastLoop) {
            // Rare fallback for hand-built packs without pack_index or Slots profiles
            extractCandidateFast(rIdx, mIdx, mach.id, prof, evalScratch, isPreferred, isAlt, outList);
            return;
        }

        const bool recipeHasCondPorts =
            (machineHasCondPorts[mIdx] != 0) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.port_enabled) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.input_enabled) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.output_enabled);

        if (aepCount == 1) {
            // Single auto-enum param fast path (99.5% of GTNH): ZERO frontier/nextFrontier allocs!
            const auto& aep = aepList.front();
            const bool seedVis =
                (seedOk &&
                 static_cast<size_t>(aep.profile_param_slot) < evalScratch.param_visible.size())
                    ? (evalScratch.param_visible[static_cast<size_t>(aep.profile_param_slot)] != 0)
                    : true;
            int32_t seedBaseOptIdx = -1;
            if (seedOk &&
                aep.param_idx < evalScratch.param_fast.size() &&
                evalScratch.param_fast_gen[aep.param_idx] == evalScratch.param_gen &&
                evalScratch.param_fast[aep.param_idx].kind == expr::FastValKind::IndexedOption) {
                seedBaseOptIdx = evalScratch.param_fast[aep.param_idx].opt.opt_idx;
            }

            extractCandidateFast(rIdx, mIdx, mach.id, prof, evalScratch, isPreferred, isAlt, outList);
            if (outList.size() > beforeCount &&
                (index.m_recipeStaticInputs[rIdx].size() + index.m_recipeStaticOutputs[rIdx].size()) > 32) {
                return;
            }
            if (!seedVis) {
                return;
            }

            std::vector<EvaluatedCandidate> machCands;
            if (outList.size() > beforeCount) {
                machCands.push_back(std::move(outList.back()));
                outList.pop_back();
            }

            const auto& filteredOpts = getMachineFilteredProbeOptIndices(mIdx, 0, aep);
            size_t startIdx = 0;
            if (!aep.pdef->has_default && seedBaseOptIdx >= 0) {
                startIdx = static_cast<size_t>(seedBaseOptIdx) + 1;
            }

            std::vector<int32_t> probeOptIndices;
            probeOptIndices.reserve(std::min(
                filteredOpts.size(), ProductionGenerator::kMaxAutoEnumOptionsPerParam));
            for (const auto& [origIdx, optIdx] : filteredOpts) {
                if (origIdx < startIdx) continue;
                if (optIdx == seedBaseOptIdx) continue;
                if (probeOptIndices.size() >= ProductionGenerator::kMaxAutoEnumOptionsPerParam) break;
                probeOptIndices.push_back(optIdx);
            }

            if (!probeOptIndices.empty()) {
                double prevTimePerUnit = std::numeric_limits<double>::infinity();
                if (!machCands.empty()) {
                    const auto& ref = machCands.back();
                    double maxOut = 0.0;
                    for (const auto& [_, amt] : ref.out_amounts) maxOut = std::max(maxOut, amt);
                    if (maxOut > kZeroEps) {
                        prevTimePerUnit = ref.craft_time_s / maxOut;
                    }
                }
                size_t plateauStreak = 0;
                size_t nextFrontierCount = 1;

                std::array<std::pair<uint32_t, expr::FastVal>, 1> ovArr;
                ovArr[0].first = aep.param_idx;

                for (int32_t optIdx : probeOptIndices) {
                    if (machCands.size() >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine &&
                        nextFrontierCount >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                        break;
                    }
                    if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                        return;
                    }
                    ovArr[0].second = expr::FastVal::indexedOption(aep.option_set_idx, optIdx);
                    gamedata::evaluateNodeFast(*pkg, mach, rec, prof, ovArr, globals, evalScratch);
                    if (evalScratch.used_fallback ||
                        evalScratch.status == gamedata::EvalStatus::BLOCKED ||
                        evalScratch.status == gamedata::EvalStatus::ERROR) {
                        continue;
                    }
                    if (evalScratch.param_fast_gen[aep.param_idx] != evalScratch.param_gen ||
                        evalScratch.param_fast[aep.param_idx].kind != expr::FastValKind::IndexedOption ||
                        evalScratch.param_fast[aep.param_idx].opt.opt_idx != optIdx) {
                        continue;
                    }

                    const size_t prevSz = machCands.size();
                    extractCandidateFast(rIdx, mIdx, mach.id, prof, evalScratch, isPreferred, isAlt, machCands);
                    if (machCands.size() > prevSz) {
                        if (nextFrontierCount < ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                            ++nextFrontierCount;
                        }
                        if (!recipeHasCondPorts && machCands.size() >= 2) {
                            const auto& curC = machCands.back();
                            const auto& prevC = machCands[machCands.size() - 2];
                            double alpha = 1.0;
                            double curMaxOut = 0.0;
                            for (const auto& [_, amt] : curC.out_amounts) curMaxOut = std::max(curMaxOut, amt);
                            const double curTpu = (curMaxOut > kZeroEps) ? (curC.craft_time_s / curMaxOut) : prevTimePerUnit;
                            if (checkProportionalCandidateStoich(curC, prevC, alpha) &&
                                curTpu >= prevTimePerUnit * (1.0 - 1e-6)) {
                                ++plateauStreak;
                                if (plateauStreak >= 2) {
                                    break;
                                }
                            } else {
                                plateauStreak = 0;
                                prevTimePerUnit = std::min(prevTimePerUnit, curTpu);
                            }
                        }
                    }
                }
            }

            pruneParetoCandidates(machCands);
            for (auto& c : machCands) {
                c.variant_order = static_cast<uint32_t>(outList.size());
                outList.push_back(std::move(c));
            }
            return;
        }

        // Multi auto-enum param fast path (e.g. gt_bacterial_vat / gt_coal): compact flat states
        struct FastSeedState {
            std::vector<std::pair<uint32_t, expr::FastVal>> overrides;
            std::vector<uint8_t> aep_visible;
            std::vector<int32_t> aep_opt_idx;
        };
        auto captureState = [&](std::vector<std::pair<uint32_t, expr::FastVal>> ovs) -> FastSeedState {
            FastSeedState st;
            st.overrides = std::move(ovs);
            st.aep_visible.assign(aepCount, 1);
            st.aep_opt_idx.assign(aepCount, -1);
            for (size_t i = 0; i < aepCount; ++i) {
                const auto& a = aepList[i];
                if (static_cast<size_t>(a.profile_param_slot) < evalScratch.param_visible.size()) {
                    st.aep_visible[i] = evalScratch.param_visible[static_cast<size_t>(a.profile_param_slot)];
                }
                if (a.param_idx < evalScratch.param_fast.size() &&
                    evalScratch.param_fast_gen[a.param_idx] == evalScratch.param_gen &&
                    evalScratch.param_fast[a.param_idx].kind == expr::FastValKind::IndexedOption) {
                    st.aep_opt_idx[i] = evalScratch.param_fast[a.param_idx].opt.opt_idx;
                }
            }
            return st;
        };

        FastSeedState initialState = captureState({});
        extractCandidateFast(rIdx, mIdx, mach.id, prof, evalScratch, isPreferred, isAlt, outList);
        if (outList.size() > beforeCount &&
            (index.m_recipeStaticInputs[rIdx].size() + index.m_recipeStaticOutputs[rIdx].size()) > 32) {
            return;
        }

        std::vector<EvaluatedCandidate> machCands;
        if (outList.size() > beforeCount) {
            machCands.push_back(std::move(outList.back()));
            outList.pop_back();
        }

        std::vector<FastSeedState> frontier;
        frontier.push_back(std::move(initialState));
        std::vector<std::pair<uint32_t, expr::FastVal>> trialOv;

        for (size_t aepIdx = 0; aepIdx < aepCount; ++aepIdx) {
            const bool isLastAep = (aepIdx + 1 == aepCount);
            const auto& aep = aepList[aepIdx];
            const auto& filteredOpts = getMachineFilteredProbeOptIndices(mIdx, aepIdx, aep);
            std::vector<FastSeedState> nextFrontier;
            size_t nextFrontierCount = 0;
            for (const auto& state : frontier) {
                if (!state.aep_visible[aepIdx]) {
                    if (!isLastAep) nextFrontier.push_back(state);
                    ++nextFrontierCount;
                    continue;
                }
                const int32_t baseOptIdx = state.aep_opt_idx[aepIdx];
                size_t startIdx = 0;
                if (!aep.pdef->has_default && baseOptIdx >= 0) {
                    startIdx = static_cast<size_t>(baseOptIdx) + 1;
                }
                std::vector<int32_t> probeOptIndices;
                probeOptIndices.reserve(std::min(
                    filteredOpts.size(), ProductionGenerator::kMaxAutoEnumOptionsPerParam));
                for (const auto& [origIdx, optIdx] : filteredOpts) {
                    if (origIdx < startIdx) continue;
                    if (optIdx == baseOptIdx) continue;
                    if (probeOptIndices.size() >= ProductionGenerator::kMaxAutoEnumOptionsPerParam) break;
                    probeOptIndices.push_back(optIdx);
                }

                if (!isLastAep) nextFrontier.push_back(state);
                ++nextFrontierCount;
                if (probeOptIndices.empty()) continue;

                double prevTimePerUnit = std::numeric_limits<double>::infinity();
                if (!machCands.empty()) {
                    const auto& ref = machCands.back();
                    double maxOut = 0.0;
                    for (const auto& [_, amt] : ref.out_amounts) maxOut = std::max(maxOut, amt);
                    if (maxOut > kZeroEps) {
                        prevTimePerUnit = ref.craft_time_s / maxOut;
                    }
                }
                size_t plateauStreak = 0;

                trialOv = state.overrides;
                size_t ovSlot = trialOv.size();
                bool foundExisting = false;
                for (size_t oi = 0; oi < trialOv.size(); ++oi) {
                    if (trialOv[oi].first == aep.param_idx) {
                        ovSlot = oi;
                        foundExisting = true;
                        break;
                    }
                }
                if (!foundExisting) {
                    trialOv.emplace_back(aep.param_idx, expr::FastVal::unset());
                }

                for (int32_t optIdx : probeOptIndices) {
                    if (machCands.size() >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine &&
                        nextFrontierCount >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                        break;
                    }
                    if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                        return;
                    }
                    trialOv[ovSlot].second = expr::FastVal::indexedOption(aep.option_set_idx, optIdx);
                    gamedata::evaluateNodeFast(*pkg, mach, rec, prof, trialOv, globals, evalScratch);
                    if (evalScratch.used_fallback ||
                        evalScratch.status == gamedata::EvalStatus::BLOCKED ||
                        evalScratch.status == gamedata::EvalStatus::ERROR) {
                        continue;
                    }
                    if (evalScratch.param_fast_gen[aep.param_idx] != evalScratch.param_gen ||
                        evalScratch.param_fast[aep.param_idx].kind != expr::FastValKind::IndexedOption ||
                        evalScratch.param_fast[aep.param_idx].opt.opt_idx != optIdx) {
                        continue;
                    }
                    const size_t prevSz = machCands.size();
                    extractCandidateFast(rIdx, mIdx, mach.id, prof, evalScratch, isPreferred, isAlt, machCands);
                    if (machCands.size() > prevSz) {
                        if (nextFrontierCount < ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                            if (!isLastAep) {
                                nextFrontier.push_back(captureState(trialOv));
                            }
                            ++nextFrontierCount;
                        }
                        if (!recipeHasCondPorts && machCands.size() >= 2) {
                            const auto& curC = machCands.back();
                            const auto& prevC = machCands[machCands.size() - 2];
                            double alpha = 1.0;
                            double curMaxOut = 0.0;
                            for (const auto& [_, amt] : curC.out_amounts) curMaxOut = std::max(curMaxOut, amt);
                            const double curTpu = (curMaxOut > kZeroEps) ? (curC.craft_time_s / curMaxOut) : prevTimePerUnit;
                            if (checkProportionalCandidateStoich(curC, prevC, alpha) &&
                                curTpu >= prevTimePerUnit * (1.0 - 1e-6)) {
                                ++plateauStreak;
                                if (plateauStreak >= 2) {
                                    break;
                                }
                            } else {
                                plateauStreak = 0;
                                prevTimePerUnit = std::min(prevTimePerUnit, curTpu);
                            }
                        }
                    }
                }
            }
            pruneParetoCandidates(machCands);
            if (!isLastAep) {
                if (nextFrontier.size() > ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                    nextFrontier.resize(ProductionGenerator::kMaxAutoEnumVariantsPerMachine);
                }
                frontier = std::move(nextFrontier);
            }
        }

        for (auto& c : machCands) {
            c.variant_order = static_cast<uint32_t>(outList.size());
            outList.push_back(std::move(c));
        }
    };

    auto expandAutoEnumForSeed = [&](uint32_t rIdx,
                                     uint32_t mIdx,
                                     const gamedata::Machine& mach,
                                     const gamedata::Profile* prof,
                                     const std::vector<ProfileAutoEnumParam>* aepList,
                                     const std::unordered_map<std::string, gamedata::ParamValue>& seedParams,
                                     const gamedata::NodeEval& seedEval,
                                     bool isPreferred,
                                     bool isAlt,
                                     std::vector<EvaluatedCandidate>& outList) {
        const size_t beforeCount = outList.size();
        extractCandidate(rIdx, mIdx, mach.id, seedParams, seedEval, isPreferred, isAlt, outList);
        if (prof == nullptr || aepList == nullptr || aepList->empty()) return;

        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        if (outList.size() > beforeCount &&
            (index.m_recipeStaticInputs[rIdx].size() + index.m_recipeStaticOutputs[rIdx].size()) > 32) {
            return;
        }
        const bool recipeHasCondPorts =
            (machineHasCondPorts[mIdx] != 0) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.port_enabled) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.input_enabled) ||
            !boolOrExprIsUnconditionallyTrue(rec.overrides.output_enabled);

        struct SeedState {
            std::unordered_map<std::string, gamedata::ParamValue> explicit_params;
            std::unordered_map<std::string, gamedata::ParamValue> resolved_params;
            std::unordered_map<std::string, bool> param_visible;
        };
        std::vector<SeedState> frontier;
        frontier.push_back(SeedState{seedParams, seedEval.resolved_params, seedEval.param_visible});

        std::vector<EvaluatedCandidate> machCands;
        if (outList.size() > beforeCount) {
            machCands.push_back(std::move(outList.back()));
            outList.pop_back();
        }

        for (size_t aepIdx = 0; aepIdx < aepList->size(); ++aepIdx) {
            const bool isLastAep = (aepIdx + 1 == aepList->size());
            const auto& aep = (*aepList)[aepIdx];
            const auto& filteredKeys = getMachineFilteredProbeKeys(mIdx, aepIdx, aep);
            std::vector<SeedState> nextFrontier;
            size_t nextFrontierCount = 0;
            for (const auto& state : frontier) {
                auto visIt = state.param_visible.find(aep.param_id);
                if (visIt != state.param_visible.end() && !visIt->second) {
                    if (!isLastAep) nextFrontier.push_back(state);
                    ++nextFrontierCount;
                    continue;
                }
                std::string baseKey;
                if (auto rkIt = state.resolved_params.find(aep.param_id);
                    rkIt != state.resolved_params.end() && rkIt->second.isString()) {
                    baseKey = rkIt->second.asString();
                }

                std::vector<std::string_view> probeKeys;
                probeKeys.reserve(std::min(
                    filteredKeys.size(), ProductionGenerator::kMaxAutoEnumOptionsPerParam));

                size_t startIdx = 0;
                if (!aep.pdef->has_default && !baseKey.empty()) {
                    if (auto bIdxIt = aep.oset->option_index_by_key.find(baseKey);
                        bIdxIt != aep.oset->option_index_by_key.end()) {
                        startIdx = bIdxIt->second + 1;
                    }
                }
                for (const auto& [origIdx, key] : filteredKeys) {
                    if (origIdx < startIdx) continue;
                    if (key == baseKey) continue;
                    if (probeKeys.size() >= ProductionGenerator::kMaxAutoEnumOptionsPerParam) break;
                    probeKeys.push_back(key);
                }

                if (!isLastAep) nextFrontier.push_back(state);
                ++nextFrontierCount;
                if (probeKeys.empty()) continue;

                // Track plateau on speed-per-unit-output to skip redundant higher tiers on 1-tick caps
                double prevTimePerUnit = std::numeric_limits<double>::infinity();
                if (!machCands.empty()) {
                    const auto& ref = machCands.back();
                    double maxOut = 0.0;
                    for (const auto& [_, amt] : ref.out_amounts) maxOut = std::max(maxOut, amt);
                    if (maxOut > kZeroEps) {
                        prevTimePerUnit = ref.craft_time_s / maxOut;
                    }
                }
                size_t plateauStreak = 0;

                auto trialParams = state.explicit_params;
                for (std::string_view optKey : probeKeys) {
                    if (machCands.size() >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine &&
                        nextFrontierCount >= ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                        break;
                    }
                    if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                        return;
                    }
                    trialParams[aep.param_id] = gamedata::ParamValue::string(std::string(optKey));

                    const gamedata::NodeEval trialEval = gamedata::evaluateNode(
                        *pkg, mach, rec, *prof, trialParams, globals, {},
                        /*collectUi=*/false, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
                    if (trialEval.status == gamedata::EvalStatus::BLOCKED ||
                        trialEval.status == gamedata::EvalStatus::ERROR) {
                        continue;
                    }
                    auto rkIt = trialEval.resolved_params.find(aep.param_id);
                    if (rkIt == trialEval.resolved_params.end() ||
                        !rkIt->second.isString() ||
                        rkIt->second.asString() != optKey) {
                        continue;
                    }

                    const size_t prevSz = machCands.size();
                    extractCandidate(rIdx, mIdx, mach.id, trialParams, trialEval, isPreferred, isAlt, machCands);
                    if (machCands.size() > prevSz) {
                        if (nextFrontierCount < ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                            if (!isLastAep) {
                                nextFrontier.push_back(SeedState{
                                    trialParams,
                                    trialEval.resolved_params,
                                    trialEval.param_visible
                                });
                            }
                            ++nextFrontierCount;
                        }
                        if (!recipeHasCondPorts && machCands.size() >= 2) {
                            const auto& curC = machCands.back();
                            const auto& prevC = machCands[machCands.size() - 2];
                            double alpha = 1.0;
                            double curMaxOut = 0.0;
                            for (const auto& [_, amt] : curC.out_amounts) curMaxOut = std::max(curMaxOut, amt);
                            const double curTpu = (curMaxOut > kZeroEps) ? (curC.craft_time_s / curMaxOut) : prevTimePerUnit;
                            if (checkProportionalCandidateStoich(curC, prevC, alpha) &&
                                curTpu >= prevTimePerUnit * (1.0 - 1e-6)) {
                                ++plateauStreak;
                                if (plateauStreak >= 2) {
                                    break;
                                }
                            } else {
                                plateauStreak = 0;
                                prevTimePerUnit = std::min(prevTimePerUnit, curTpu);
                            }
                        }
                    }
                }
            }

            pruneParetoCandidates(machCands);
            if (!isLastAep) {
                if (nextFrontier.size() > ProductionGenerator::kMaxAutoEnumVariantsPerMachine) {
                    nextFrontier.resize(ProductionGenerator::kMaxAutoEnumVariantsPerMachine);
                }
                frontier = std::move(nextFrontier);
            }
        }

        for (auto& c : machCands) {
            c.variant_order = static_cast<uint32_t>(outList.size());
            outList.push_back(std::move(c));
        }
    };

    static const std::unordered_map<std::string, gamedata::ParamValue> kEmptyParams;
    std::vector<uint32_t> candidateMachines;
    for (uint32_t rIdx : batch) {
        const gamedata::Recipe& rec = pkg->recipes[rIdx];
        const bool isAlt = isAlternateRecipe(rec);

        candidateMachines.clear();
        candidateMachines.reserve(index.m_recipeCompatibleMachineIndices[rIdx].size());
        for (uint32_t mIdx : index.m_recipeCompatibleMachineIndices[rIdx]) {
            if (isMachineAllowedAndVisible(mIdx, rIdx)) {
                candidateMachines.push_back(mIdx);
            }
        }
        if (candidateMachines.empty()) {
            continue;
        }

        // Apply preferred_machines_only when at least one preferred machine matches
        if (req.preferred_machines_only && !preferredMachineRank.empty()) {
            uint32_t bestPrefIdx = std::numeric_limits<uint32_t>::max();
            size_t bestRank = std::numeric_limits<size_t>::max();
            for (uint32_t mIdx : candidateMachines) {
                const size_t rank = machinePrefRank[mIdx];
                if (rank < bestRank) {
                    bestRank = rank;
                    bestPrefIdx = mIdx;
                }
            }
            if (bestPrefIdx != std::numeric_limits<uint32_t>::max()) {
                candidateMachines.assign(1, bestPrefIdx);
            }
        }

        // Check if this recipe's candidates are invariant across widening tiers and already cached
        bool canCacheRecipeEval = largeConeMode && !index.m_recipeHasResourceParam[rIdx];
        if (canCacheRecipeEval) {
            for (uint32_t mIdx : candidateMachines) {
                if (machineHasExtraResourceParam[mIdx]) {
                    canCacheRecipeEval = false;
                    break;
                }
            }
        }
        recipeCacheable[rIdx] = canCacheRecipeEval ? 1 : 0;
        if (canCacheRecipeEval && !stableEvalCache.empty()) {
            if (auto cit = stableEvalCache.find(rIdx); cit != stableEvalCache.end()) {
                if (cit->second.empty()) {
                    evalBlockedRecipesThisTier.push_back(rIdx);
                } else {
                    for (const auto& cachedCand : cit->second) {
                        candidates.push_back(cachedCand);
                    }
                }
                continue;
            }
        }

        std::vector<EvaluatedCandidate> recipeCands;
        recipeCands.reserve(candidateMachines.size());
        size_t baseMachineCandSlots = 0;

        for (uint32_t mIdx : candidateMachines) {
            if ((++evalCounter & 63u) == 0 && isCancelled(cancelFlag)) {
                result.status = GeneratorStatus::Cancelled;
                return;
            }

            const gamedata::Machine& mach = pkg->machines[mIdx];
            const std::string& machId = mach.id;
            const gamedata::Profile* prof = machineProfilePtr[mIdx];
            const bool isPreferred = (machinePrefRank[mIdx] != std::numeric_limits<size_t>::max());
            const auto* aepList = machineAutoEnumPtr[mIdx];
            const bool hasAutoEnum = (aepList != nullptr && !aepList->empty());

            const bool hasResourceChoice =
                (index.m_recipeHasResourceParam[rIdx] != 0) ||
                (machineHasExtraResourceParam[mIdx] != 0);
            const bool needsUi = (machineNeedsOverrideUi[mIdx] != 0) || hasResourceChoice;

            if (!needsUi) {
                const size_t beforeMach = recipeCands.size();
                if (prof != nullptr) {
                    static constexpr std::span<const std::pair<uint32_t, expr::FastVal>> kEmptyOv;
                    gamedata::evaluateNodeFast(*pkg, mach, rec, *prof, kEmptyOv, globals, evalScratch);
                    if (hasAutoEnum) {
                        expandAutoEnumForSeedFast(rIdx, mIdx, mach, rec, *prof, *aepList,
                                                  isPreferred, isAlt, recipeCands);
                    } else {
                        extractCandidateFast(rIdx, mIdx, machId, *prof, evalScratch,
                                             isPreferred, isAlt, recipeCands);
                    }
                } else {
                    const gamedata::NodeEval fastEval = gamedata::evaluateNode(
                        *pkg, machId, rec.id, kEmptyParams, globals, {},
                        /*collectUi=*/false, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
                    extractCandidate(rIdx, mIdx, machId, kEmptyParams, fastEval, isPreferred, isAlt, recipeCands);
                }
                if (recipeCands.size() > beforeMach) ++baseMachineCandSlots;
                continue;
            }

            gamedata::NodeEval baseEval = (prof != nullptr)
                ? gamedata::evaluateNode(
                      *pkg, mach, rec, *prof, kEmptyParams, globals, {},
                      /*collectUi=*/true, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false)
                : gamedata::evaluateNode(
                      *pkg, machId, rec.id, kEmptyParams, globals, {},
                      /*collectUi=*/true, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
            std::unordered_map<std::string, gamedata::ParamValue> params;
            if (prof != nullptr &&
                (baseEval.status == gamedata::EvalStatus::BLOCKED ||
                 baseEval.status == gamedata::EvalStatus::ERROR) &&
                baseEval.resolved_params.size() < prof->params.size()) {
                params = gamedata::resolveInitialNodeParams(*pkg, machId, rec.id, &globals);
                baseEval = gamedata::evaluateNode(
                    *pkg, mach, rec, *prof, params, globals, {},
                    /*collectUi=*/true, /*linearMetricsOnly=*/true, /*collectPostSolveCache=*/false);
            } else {
                params = baseEval.resolved_params;
            }
            std::unordered_map<std::string, gamedata::ParamValue> explicitOverrides;

            // Overlay matching default_param_overrides safely using EvaluatedParamUi
            if (!req.default_param_overrides.empty() && prof != nullptr) {
                bool anyChanged = false;
                for (const std::string& pid : prof->params) {
                    auto ovIt = req.default_param_overrides.find(pid);
                    if (ovIt == req.default_param_overrides.end()) continue;
                    const gamedata::ParameterDef* pdef = pkg->findParameter(pid);
                    if (pdef == nullptr) continue;
                    auto uiIt = baseEval.param_ui.find(pid);
                    if (uiIt != baseEval.param_ui.end() && !uiIt->second.visible) {
                        continue;
                    }
                    const gamedata::ParamValue& ov = ovIt->second;

                    switch (pdef->type) {
                        case gamedata::ParameterType::Number:
                        case gamedata::ParameterType::Int: {
                            if (!ov.isNumber() || !std::isfinite(ov.asNumber())) break;
                            double v = ov.asNumber();
                            if (uiIt != baseEval.param_ui.end()) {
                                if (uiIt->second.has_min && v < uiIt->second.min_val) v = uiIt->second.min_val;
                                if (uiIt->second.has_max && v > uiIt->second.max_val) v = uiIt->second.max_val;
                            }
                            if (pdef->type == gamedata::ParameterType::Int) {
                                v = std::round(v);
                                if (uiIt != baseEval.param_ui.end()) {
                                    if (uiIt->second.has_min && v < uiIt->second.min_val) v = uiIt->second.min_val;
                                    if (uiIt->second.has_max && v > uiIt->second.max_val) v = uiIt->second.max_val;
                                }
                            }
                            params[pid] = gamedata::ParamValue::number(v);
                            explicitOverrides[pid] = params[pid];
                            anyChanged = true;
                            break;
                        }
                        case gamedata::ParameterType::Bool: {
                            if (!ov.isBool()) break;
                            params[pid] = ov;
                            explicitOverrides[pid] = ov;
                            anyChanged = true;
                            break;
                        }
                        case gamedata::ParameterType::Enum: {
                            if (ov.isNull() && pdef->allow_none) {
                                params[pid] = gamedata::ParamValue::null();
                                explicitOverrides[pid] = params[pid];
                                anyChanged = true;
                            } else if (ov.isString() && uiIt != baseEval.param_ui.end()) {
                                const auto& allowed = uiIt->second.allowed_options;
                                if (std::find(allowed.begin(), allowed.end(), ov.asString()) != allowed.end()) {
                                    params[pid] = ov;
                                    explicitOverrides[pid] = ov;
                                    anyChanged = true;
                                }
                            }
                            break;
                        }
                        case gamedata::ParameterType::ResourceChoice: {
                            if (ov.isNull() && pdef->allow_none) {
                                params[pid] = gamedata::ParamValue::null();
                                explicitOverrides[pid] = params[pid];
                                anyChanged = true;
                            } else if (ov.isString() && uiIt != baseEval.param_ui.end()) {
                                const auto& allowed = uiIt->second.allowed_resources;
                                if (std::find(allowed.begin(), allowed.end(), ov.asString()) != allowed.end()) {
                                    params[pid] = ov;
                                    explicitOverrides[pid] = ov;
                                    anyChanged = true;
                                }
                            }
                            break;
                        }
                        case gamedata::ParameterType::Slots: {
                            if (ov.isSlots() && uiIt != baseEval.param_ui.end()) {
                                const auto& allowed = uiIt->second.allowed_options;
                                gamedata::ParamValue::SlotsArray sanitized;
                                const size_t n = std::min(ov.asSlots().size(), uiIt->second.slot_count);
                                sanitized.reserve(n);
                                for (size_t si = 0; si < n; ++si) {
                                    const auto& s = ov.asSlots()[si];
                                    if (!s.has_value()) {
                                        if (pdef->allow_empty) sanitized.push_back(std::nullopt);
                                    } else if (std::find(allowed.begin(), allowed.end(), *s) != allowed.end()) {
                                        sanitized.push_back(*s);
                                    } else if (pdef->allow_empty) {
                                        sanitized.push_back(std::nullopt);
                                    }
                                }
                                params[pid] = gamedata::ParamValue::slots(std::move(sanitized));
                                explicitOverrides[pid] = params[pid];
                                anyChanged = true;
                            }
                            break;
                        }
                    }
                }
                if (anyChanged) {
                    baseEval = gamedata::evaluateNode(
                        *pkg, mach, rec, *prof, params, globals, {},
                        /*collectUi=*/hasResourceChoice, /*linearMetricsOnly=*/true,
                        /*collectPostSolveCache=*/false);
                }
            }

            // Detect dynamic resource_choice parameters used by recipe ports or active extra_ports
            // that were not overridden by the user and have > 1 allowed resource
            std::vector<std::pair<std::string, bool>> choiceParams; // (param_id, is_output_only)
            if (hasResourceChoice) {
                auto addChoiceParam = [&](const std::string& pid, bool isOut) {
                    if (req.default_param_overrides.count(pid) > 0) return;
                    for (auto& [existingId, existingOut] : choiceParams) {
                        if (existingId == pid) {
                            existingOut = existingOut && isOut;
                            return;
                        }
                    }
                    auto uiIt = baseEval.param_ui.find(pid);
                    if (uiIt != baseEval.param_ui.end() && uiIt->second.visible &&
                        uiIt->second.allowed_resources.size() > 1) {
                        choiceParams.emplace_back(pid, isOut);
                    }
                };

                for (const auto& p : rec.in) {
                    if (p.resource_param.has_value()) addChoiceParam(*p.resource_param, false);
                }
                for (const auto& p : rec.out) {
                    if (p.resource_param.has_value()) addChoiceParam(*p.resource_param, true);
                }
                if (prof != nullptr) {
                    for (const auto& ep : prof->extra_ports) {
                        if (ep.resource_param.has_value()) {
                            addChoiceParam(*ep.resource_param, ep.dir == "out");
                        }
                    }
                }
            }

            if (choiceParams.empty()) {
                const size_t beforeMach = recipeCands.size();
                if (hasAutoEnum) {
                    expandAutoEnumForSeed(rIdx, mIdx, mach, prof, aepList, explicitOverrides, baseEval,
                                          isPreferred, isAlt, recipeCands);
                } else {
                    extractCandidate(rIdx, mIdx, machId, params, baseEval, isPreferred, isAlt, recipeCands);
                }
                if (recipeCands.size() > beforeMach) ++baseMachineCandSlots;
            } else {
                // Build bounded list of valid resource_choice parameter assignments (<= kMaxResourceChoiceVariants)
                std::vector<std::unordered_map<std::string, gamedata::ParamValue>> paramVariants;
                std::vector<std::unordered_map<std::string, gamedata::ParamValue>> explicitVariants;
                paramVariants.push_back(params);
                explicitVariants.push_back(explicitOverrides);

                for (const auto& [pid, isOutOnly] : choiceParams) {
                    const auto& allowed = baseEval.param_ui.at(pid).allowed_resources;
                    std::vector<std::string> filtered;
                    filtered.reserve(std::min(
                        allowed.size(), ProductionGenerator::kMaxResourceChoiceVariants));

                    std::string currentChoice;
                    if (auto curIt = baseEval.resolved_params.find(pid);
                        curIt != baseEval.resolved_params.end() && curIt->second.isString()) {
                        currentChoice = curIt->second.asString();
                    }

                    auto isUsableChoice = [&](const std::string& rid) -> bool {
                        auto rit = index.m_resourceIdToIdx.find(rid);
                        if (rit == index.m_resourceIdToIdx.end()) return false;
                        const uint32_t resIdx = rit->second;
                        if (isOutOnly) {
                            return inConeRes[resIdx] != 0;
                        }
                        return producible[resIdx] != 0 || hasExternalSupply(resIdx);
                    };

                    if (!currentChoice.empty() && isUsableChoice(currentChoice)) {
                        filtered.push_back(currentChoice);
                    }
                    for (const std::string& rid : allowed) {
                        if (filtered.size() >= ProductionGenerator::kMaxResourceChoiceVariants) break;
                        if (rid == currentChoice) continue;
                        if (isUsableChoice(rid)) {
                            filtered.push_back(rid);
                        }
                    }
                    if (filtered.empty()) {
                        continue;
                    }

                    std::vector<std::unordered_map<std::string, gamedata::ParamValue>> nextVariants;
                    std::vector<std::unordered_map<std::string, gamedata::ParamValue>> nextExplicit;
                    for (size_t bi = 0; bi < paramVariants.size(); ++bi) {
                        for (const std::string& rid : filtered) {
                            if (nextVariants.size() >= ProductionGenerator::kMaxResourceChoiceVariants) break;
                            auto copy = paramVariants[bi];
                            copy[pid] = gamedata::ParamValue::string(rid);
                            nextVariants.push_back(std::move(copy));
                            auto expCopy = explicitVariants[bi];
                            expCopy[pid] = gamedata::ParamValue::string(rid);
                            nextExplicit.push_back(std::move(expCopy));
                        }
                        if (nextVariants.size() >= ProductionGenerator::kMaxResourceChoiceVariants) break;
                    }
                    if (!nextVariants.empty()) {
                        paramVariants = std::move(nextVariants);
                        explicitVariants = std::move(nextExplicit);
                    }
                }

                for (size_t vi = 0; vi < paramVariants.size(); ++vi) {
                    const gamedata::NodeEval variantEval = (vi == 0 && paramVariants[vi] == params)
                        ? baseEval
                        : (prof != nullptr
                               ? gamedata::evaluateNode(
                                     *pkg, mach, rec, *prof, paramVariants[vi], globals, {},
                                     /*collectUi=*/false, /*linearMetricsOnly=*/true,
                                     /*collectPostSolveCache=*/false)
                               : gamedata::evaluateNode(
                                     *pkg, machId, rec.id, paramVariants[vi], globals, {},
                                     /*collectUi=*/false, /*linearMetricsOnly=*/true,
                                     /*collectPostSolveCache=*/false));
                    const size_t beforeMach = recipeCands.size();
                    if (hasAutoEnum) {
                        expandAutoEnumForSeed(rIdx, mIdx, mach, prof, aepList, explicitVariants[vi], variantEval,
                                              isPreferred, isAlt, recipeCands);
                    } else {
                        extractCandidate(rIdx, mIdx, machId, paramVariants[vi], variantEval, isPreferred, isAlt, recipeCands);
                    }
                    if (recipeCands.size() > beforeMach) ++baseMachineCandSlots;
                }
            }
        }

        // Safe objective-aware proportional Pareto dominance pruning within the same recipe
        pruneParetoCandidates(recipeCands);
        if (recipeCands.size() > baseMachineCandSlots) {
            result.stats.enum_expanded_candidates += (recipeCands.size() - baseMachineCandSlots);
        }
        if (recipeCands.empty()) {
            evalBlockedRecipesThisTier.push_back(rIdx);
        }
        for (auto& c : recipeCands) {
            candidates.push_back(std::move(c));
        }
    }
}

StageFlow GenerateContext::runStageCEvaluation() {
    // ------------------------------------------------------------------------
    // 2. Stage C — Candidate (recipe, machine, params) Pre-Solve Evaluation
    // ------------------------------------------------------------------------
    const absl::Time tEvalStart = absl::Now();

    candidates.clear();
    candidates.reserve(finalConeRecipes.size() * 2);
    evalBlockMsgs.clear();
    evalBlockedRecipesThisTier.clear();
    evalCounter = 0;
    result.stats.enum_expanded_candidates = 0;

    evaluateRecipesBatch(finalConeRecipes);
    if (result.status == GeneratorStatus::Cancelled) {
        finalizeTiming();
        return StageFlow::ReturnEarly;
    }

    result.stats.evaluated_candidates = candidates.size();
    accumEvalMs += absl::ToDoubleMilliseconds(absl::Now() - tEvalStart);
    result.stats.eval_time_ms = accumEvalMs;

    // Post-Stage-C reachability check (catches recipes where all candidates returned BLOCKED/ERROR)
    {
        std::vector<uint8_t> candProd(numRes, 0);
        for (size_t i = 0; i < numRes; ++i) {
            if (hasExternalSupply(static_cast<uint32_t>(i))) {
                candProd[i] = 1;
            }
        }
        for (const auto& cand : candidates) {
            for (const auto& [outRes, amt] : cand.out_amounts) {
                if (amt > kZeroEps) {
                    candProd[outRes] = 1;
                }
            }
        }
        std::vector<uint32_t> unreachableAfterEval;
        for (const auto& t : targets) {
            if (!candProd[t.res_idx]) {
                unreachableAfterEval.push_back(t.res_idx);
            }
        }
        if (!unreachableAfterEval.empty()) {
            if (largeConeMode && widenTier + 1 < maxWidenTiers && fwdUnreachedTargets == 0) {
                for (uint32_t blockedR : evalBlockedRecipesThisTier) {
                    if (!excludedLargeConeRecipes[blockedR]) {
                        excludedLargeConeRecipes[blockedR] = 1;
                        ++totalBlockedEvalPruned;
                    }
                }
                return StageFlow::RetryNextWidenTier;
            }
            result.status = GeneratorStatus::Infeasible;
            result.infeasibility = buildTier1StructuralDiagnostics(unreachableAfterEval, &evalBlockMsgs);
            finalizeTiming();
            return StageFlow::ReturnEarly;
        }
    }

    if (isCancelled(cancelFlag)) {
        result.status = GeneratorStatus::Cancelled;
        finalizeTiming();
        return StageFlow::ReturnEarly;
    }

    return StageFlow::Proceed;
}

} // namespace generator_detail

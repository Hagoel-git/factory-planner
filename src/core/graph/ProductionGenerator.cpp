#include "core/graph/ProductionGeneratorInternal.h"

#include <absl/log/log.h>
#include <absl/time/clock.h>
#include <absl/time/time.h>

#include <algorithm>
#include <cmath>
#include <iomanip>
#include <sstream>

#include "core/expr/UserMathExpr.h"
#include "core/graph/FactoryGraph.h"
#include "core/graph/FactorySolver.h"
#include "core/graph/NodeLayout.h"
#include "core/graph/SubgraphView.h"

GeneratorResult::~GeneratorResult() = default;

namespace generator_detail {

std::string resourceDisplayName(const gamedata::GamePackage& pkg, std::string_view resId) {
    if (const gamedata::Resource* res = pkg.findResource(resId)) {
        if (!res->name.empty()) return res->name;
    }
    return std::string(resId);
}

double toResourceDisplayRate(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    double canonicalPerS,
    gamedata::RateUnit unit) {
    const double base = pkg.isResourceRateInvariant(resId)
        ? canonicalPerS
        : pkg.toDisplayRate(canonicalPerS, unit);
    return base * pkg.resourceDisplayScale(resId);
}

namespace {

double fromResourceDisplayRate(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    double displayVal,
    gamedata::RateUnit unit) {
    const double scale = pkg.resourceDisplayScale(resId);
    const double unscaled = (scale > 0.0) ? (displayVal / scale) : displayVal;
    return pkg.isResourceRateInvariant(resId)
        ? unscaled
        : pkg.fromDisplayRate(unscaled, unit);
}

const char* objectiveLabel(GeneratorObjectiveKind kind) {
    switch (kind) {
        case GeneratorObjectiveKind::Balanced:           return "balanced";
        case GeneratorObjectiveKind::MinimizeRawInputs:  return "raw";
        case GeneratorObjectiveKind::MinimizeMachines:   return "machines";
        case GeneratorObjectiveKind::MinimizeNodes:      return "nodes";
        case GeneratorObjectiveKind::MinimizeMetric:     return "metric";
        case GeneratorObjectiveKind::MinimizeByproducts: return "byproducts";
        case GeneratorObjectiveKind::CustomWeighted:     return "custom";
    }
    return "unknown";
}

const char* byproductLabel(GeneratorByproductPolicy policy) {
    switch (policy) {
        case GeneratorByproductPolicy::AllowWithPenalty: return "allow";
        case GeneratorByproductPolicy::MinimizeStrict:   return "strict";
        case GeneratorByproductPolicy::ForbidExcess:     return "forbid";
    }
    return "unknown";
}

} // namespace

std::optional<double> evaluateRateExprToCanonical(
    const gamedata::GamePackage& pkg,
    std::string_view resId,
    std::string_view exprStr,
    gamedata::RateUnit unit) {
    const std::string trimmed = expr::trimMathExpr(exprStr);
    if (trimmed.empty()) {
        return std::nullopt;
    }
    expr::UserMathOptions opts;
    opts.allow_negative = false;
    if (pkg.isResourceRateInvariant(resId)) {
        opts.si_unit = numfmt::parseSiUnit(pkg.resourceDisplayUnit(resId));
    }
    const expr::UserMathEvalResult res = expr::evalUserMathExpr(trimmed, opts);
    if (!res.ok || !std::isfinite(res.value)) {
        return std::nullopt;
    }
    const double canonical = fromResourceDisplayRate(pkg, resId, res.value, unit);
    return std::isfinite(canonical) ? std::optional<double>(canonical) : std::nullopt;
}

void GenerateContext::finalizeTiming() {
    result.stats.total_time_ms = absl::ToDoubleMilliseconds(absl::Now() - tTotalStart);

    std::ostringstream targetsOss;
    targetsOss << "[";
    const gamedata::RateUnit logUnit =
        pkg ? req.display_rate_unit.value_or(pkg->units.default_rate) : gamedata::RateUnit::PerMinute;
    const size_t maxShown = 4;
    for (size_t i = 0; i < req.targets.size() && i < maxShown; ++i) {
        if (i > 0) targetsOss << ", ";
        const auto& t = req.targets[i];
        targetsOss << t.resource_id << "=";
        if (t.mode == GeneratorTargetMode::CoProduct) {
            targetsOss << "auto";
        } else if (!t.rate_expr.empty()) {
            targetsOss << t.rate_expr << gamedata::rateUnitSuffix(t.rate_unit);
        } else if (pkg) {
            const double disp = pkg->isResourceRateInvariant(t.resource_id)
                ? t.canonical_rate_per_s * pkg->resourceDisplayScale(t.resource_id)
                : pkg->toDisplayRate(t.canonical_rate_per_s, logUnit) * pkg->resourceDisplayScale(t.resource_id);
            targetsOss << std::fixed << std::setprecision(2) << disp
                       << (pkg->isResourceRateInvariant(t.resource_id) ? "" : gamedata::rateUnitSuffix(logUnit));
        } else {
            targetsOss << t.canonical_rate_per_s << "/s";
        }
    }
    if (req.targets.size() > maxShown) {
        targetsOss << ", +" << (req.targets.size() - maxShown) << " more";
    }
    targetsOss << "]";

    std::string objStr = objectiveLabel(req.objective);
    if (req.objective == GeneratorObjectiveKind::MinimizeMetric) {
        objStr += ":" + req.objective_metric_id;
    }

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2);
    oss << "ProductionGenerator: status=" << generatorStatusToString(result.status)
        << " pack=" << (pkg ? (pkg->game.id + "@" + pkg->game.data_version) : "<null>")
        << " mode=" << (req.auto_raw_inputs ? "auto_raw" : "strict")
        << " obj=" << objStr
        << " byp=" << byproductLabel(req.byproduct_policy)
        << " targets=" << targetsOss.str()
        << " cone=" << result.stats.backward_cone_recipes
        << "/" << result.stats.forward_cone_recipes
        << "/" << result.stats.final_cone_recipes
        << (result.stats.recycling_enrichment_recipes > 0
                ? ("(+" + std::to_string(result.stats.recycling_enrichment_recipes) + ")")
                : "")
        << " cand=" << result.stats.evaluated_candidates
        << " large_cone=" << (result.stats.large_cone_mode ? 1 : 0)
        << " active=" << result.stats.active_recipes
        << " machines=" << result.total_machines
        << " (built=" << static_cast<int64_t>(std::llround(result.total_built_machines)) << ")"
        << " milp=" << (result.stats.milp_solver_name.empty() ? "NONE" : result.stats.milp_solver_name)
        << ":" << generatorMilpStatusToString(result.stats.milp_status)
        << " overhead=" << result.primary_overhead_pct << "%"
        << " ms[idx=" << result.stats.index_time_ms
        << " prune=" << result.stats.prune_time_ms
        << " eval=" << result.stats.eval_time_ms
        << " lp=" << result.stats.lp_time_ms
        << " milp=" << result.stats.milp_time_ms
        << " synth=" << result.stats.synthesize_time_ms
        << " layout=" << result.stats.layout_time_ms
        << " total=" << result.stats.total_time_ms << "]";

    if (result.status == GeneratorStatus::Infeasible) {
        oss << " infeas_tier=" << result.infeasibility.tier;
        if (!result.infeasibility.diagnostics.empty()) {
            oss << " summary=\"" << result.infeasibility.diagnostics.front().summary << "\"";
        }
    } else if (!result.error_message.empty()) {
        oss << " error=\"" << result.error_message << "\"";
    }

    LOG(INFO) << oss.str();
}

} // namespace generator_detail

// ============================================================================
// ProductionGenerator Public Entry Points
// ============================================================================

bool isPackAutoTierEnumParam(
    const gamedata::GamePackage& pkg,
    const gamedata::ParameterDef& pdef,
    const gamedata::ResolvedGlobals& globals) {
    const auto caps = generator_detail::detectProgressionTierCaps(pkg, globals);
    return generator_detail::isAutoTierEnumParamWithCaps(pkg, pdef, caps);
}

GeneratorResult ProductionGenerator::generate(
    std::shared_ptr<const gamedata::GamePackage> pkg,
    const GeneratorRequest& req,
    const gamedata::ResolvedGlobals& globals,
    const std::vector<std::string>& preferredMachines,
    const std::unordered_map<std::string, gamedata::ParamValue>* storedGlobals,
    const std::atomic<bool>* cancelFlag) {
    if (!pkg) {
        GeneratorResult err;
        err.status = GeneratorStatus::InvalidRequest;
        err.error_message = "No game data package provided.";
        return err;
    }
    const CatalogIncidenceIndex idx = CatalogIncidenceIndex::build(*pkg, globals, 1, cancelFlag);
    if (idx.cancelled()) {
        GeneratorResult res;
        res.status = GeneratorStatus::Cancelled;
        return res;
    }
    return generate(std::move(pkg), req, idx, globals, preferredMachines, storedGlobals, cancelFlag);
}

GeneratorResult ProductionGenerator::generate(
    std::shared_ptr<const gamedata::GamePackage> pkg,
    const GeneratorRequest& req,
    const CatalogIncidenceIndex& index,
    const gamedata::ResolvedGlobals& globals,
    const std::vector<std::string>& preferredMachines,
    const std::unordered_map<std::string, gamedata::ParamValue>* storedGlobals,
    const std::atomic<bool>* cancelFlag) {
    using generator_detail::GenerateContext;
    using generator_detail::StageFlow;

    GenerateContext ctx(std::move(pkg), req, index, globals, preferredMachines, storedGlobals, cancelFlag);

    if (!ctx.validateAndResolveRequest()) {
        return std::move(ctx.result);
    }

    ctx.buildExtraPortOverlay();
    ctx.initEvalMetadata();

    if (!ctx.runInitialBackwardBfs()) {
        return std::move(ctx.result);
    }

    for (ctx.widenTier = 0; ctx.widenTier < ctx.maxWidenTiers; ++ctx.widenTier) {
        StageFlow flow = ctx.runWideningConePass();
        if (flow == StageFlow::RetryNextWidenTier) continue;
        if (flow == StageFlow::ReturnEarly) {
            return std::move(ctx.result);
        }

        flow = ctx.runStageCEvaluation();
        if (flow == StageFlow::RetryNextWidenTier) {
            ctx.stashStableEvalCacheForRetry();
            continue;
        }
        if (flow == StageFlow::ReturnEarly) {
            return std::move(ctx.result);
        }

        flow = ctx.runStageD1AndEnrichment();
        if (flow == StageFlow::RetryNextWidenTier) {
            ctx.stashStableEvalCacheForRetry();
            continue;
        }
        if (flow == StageFlow::ReturnEarly) {
            return std::move(ctx.result);
        }
        break;
    }

    if (!ctx.runStageD23AndInfeasibility()) {
        return std::move(ctx.result);
    }

    if (!ctx.runStage3bMilpAndPolish()) {
        return std::move(ctx.result);
    }

    ctx.runStage3cRightSizingAndCleanups();

    ctx.runStageFSynthesizeAndLayout();
    return std::move(ctx.result);
}

// ============================================================================
// Headless Blacklist, Fix-Action & Free-Placement Helpers
// ============================================================================

bool hasValidGeneratorTargetsAndAnchors(const GeneratorRequest& req) {
    if (req.targets.empty()) {
        return false;
    }
    size_t fixedCount = 0;
    size_t coProdCount = 0;
    for (const auto& t : req.targets) {
        if (t.resource_id.empty()) {
            return false;
        }
        if (t.mode == GeneratorTargetMode::Fixed) {
            if (!std::isfinite(t.canonical_rate_per_s) || t.canonical_rate_per_s <= 0.0) {
                return false;
            }
            ++fixedCount;
        } else {
            ++coProdCount;
        }
    }
    if (fixedCount > 0) {
        return true;
    }
    if (coProdCount == 0) {
        return false;
    }
    for (const auto& inp : req.inputs) {
        if (!inp.resource_id.empty() && inp.enabled && !inp.unlimited &&
            std::isfinite(inp.canonical_limit_per_s) && inp.canonical_limit_per_s > 0.0) {
            return true;
        }
    }
    return false;
}

bool addBlacklistEntry(
    GeneratorRequest& req,
    GeneratorBlacklistKind kind,
    const std::string& id,
    const std::string& displayName) {
    if (id.empty()) return false;

    const uint64_t seq = req.next_blacklist_seq++;
    bool found = false;
    for (auto& entry : req.blacklist) {
        if (entry.kind == kind && entry.id == id) {
            entry.seq = seq;
            if (!displayName.empty()) {
                entry.display_name = displayName;
            }
            found = true;
            break;
        }
    }
    if (!found) {
        req.blacklist.push_back(GeneratorBlacklistEntry{
            kind, id, displayName.empty() ? id : displayName, seq
        });
    }

    // Bidirectional sync for ResourceInput -> req.inputs (enabled = false)
    if (kind == GeneratorBlacklistKind::ResourceInput) {
        bool updatedInput = false;
        for (auto& inp : req.inputs) {
            if (inp.resource_id == id) {
                inp.enabled = false;
                updatedInput = true;
                break;
            }
        }
        if (!updatedInput) {
            GeneratorInputSpec spec;
            spec.resource_id = id;
            spec.enabled = false;
            spec.unlimited = false;
            spec.canonical_limit_per_s = 0.0;
            req.inputs.push_back(std::move(spec));
        }
    }

    return true;
}

bool removeBlacklistEntry(
    GeneratorRequest& req,
    GeneratorBlacklistKind kind,
    const std::string& id) {
    auto it = std::remove_if(req.blacklist.begin(), req.blacklist.end(),
                             [&](const GeneratorBlacklistEntry& e) {
                                 return e.kind == kind && e.id == id;
                             });
    const bool removed = (it != req.blacklist.end());
    req.blacklist.erase(it, req.blacklist.end());

    if (kind == GeneratorBlacklistKind::ResourceInput) {
        for (auto& inp : req.inputs) {
            if (inp.resource_id == id) {
                inp.enabled = true;
                if (!inp.unlimited && inp.canonical_limit_per_s <= generator_detail::kZeroEps) {
                    inp.unlimited = true;
                    inp.limit_expr.clear();
                }
                return true;
            }
        }
    }
    return removed;
}

std::optional<GeneratorBlacklistEntry> undoLastBlacklistEntry(GeneratorRequest& req) {
    if (req.blacklist.empty()) {
        return std::nullopt;
    }
    auto bestIt = std::max_element(req.blacklist.begin(), req.blacklist.end(),
                                   [](const GeneratorBlacklistEntry& a, const GeneratorBlacklistEntry& b) {
                                       return a.seq < b.seq;
                                   });
    GeneratorBlacklistEntry removed = *bestIt;
    removeBlacklistEntry(req, removed.kind, removed.id);
    return removed;
}

void clearBlacklist(GeneratorRequest& req) {
    req.blacklist.clear();
    for (auto& inp : req.inputs) {
        if (!inp.enabled) {
            inp.enabled = true;
            if (!inp.unlimited && inp.canonical_limit_per_s <= generator_detail::kZeroEps) {
                inp.unlimited = true;
                inp.limit_expr.clear();
            }
        }
    }
}

std::vector<GeneratorBlacklistEntry> orderedBlacklistNewestFirst(const GeneratorRequest& req) {
    std::vector<GeneratorBlacklistEntry> out = req.blacklist;
    std::sort(out.begin(), out.end(), [](const GeneratorBlacklistEntry& a, const GeneratorBlacklistEntry& b) {
        if (a.seq != b.seq) return a.seq > b.seq;
        if (a.kind != b.kind) return static_cast<uint8_t>(a.kind) < static_cast<uint8_t>(b.kind);
        return a.id < b.id;
    });
    return out;
}

bool applyGeneratorFixAction(
    GeneratorRequest& req,
    const GeneratorFixAction& fix,
    const gamedata::GamePackage& pkg) {
    using generator_detail::evaluateRateExprToCanonical;
    using generator_detail::toResourceDisplayRate;

    switch (fix.kind) {
        case GeneratorFixKind::ReenableRecipe:
            return removeBlacklistEntry(req, GeneratorBlacklistKind::Recipe, fix.target_id);

        case GeneratorFixKind::ReenableMachine:
            return removeBlacklistEntry(req, GeneratorBlacklistKind::Machine, fix.target_id);

        case GeneratorFixKind::EnableInputResource: {
            removeBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, fix.target_id);
            for (auto& inp : req.inputs) {
                if (inp.resource_id == fix.target_id) {
                    inp.enabled = true;
                    inp.unlimited = true;
                    inp.limit_expr.clear();
                    inp.canonical_limit_per_s = 0.0;
                    return true;
                }
            }
            GeneratorInputSpec spec;
            spec.resource_id = fix.target_id;
            spec.enabled = true;
            spec.unlimited = true;
            req.inputs.push_back(std::move(spec));
            return true;
        }

        case GeneratorFixKind::RaiseInputLimit: {
            if (!std::isfinite(fix.suggested_value) || fix.suggested_value <= 0.0) {
                return false;
            }
            removeBlacklistEntry(req, GeneratorBlacklistKind::ResourceInput, fix.target_id);
            const gamedata::RateUnit unit = req.display_rate_unit.value_or(pkg.units.default_rate);
            const double dispVal = toResourceDisplayRate(pkg, fix.target_id, fix.suggested_value, unit);
            for (auto& inp : req.inputs) {
                if (inp.resource_id == fix.target_id) {
                    inp.enabled = true;
                    inp.unlimited = false;
                    inp.canonical_limit_per_s = fix.suggested_value;
                    inp.limit_unit = unit;
                    inp.limit_expr = expr::formatNumberAsFormula(dispVal);
                    return true;
                }
            }
            GeneratorInputSpec spec;
            spec.resource_id = fix.target_id;
            spec.enabled = true;
            spec.unlimited = false;
            spec.canonical_limit_per_s = fix.suggested_value;
            spec.limit_unit = unit;
            spec.limit_expr = expr::formatNumberAsFormula(dispVal);
            req.inputs.push_back(std::move(spec));
            return true;
        }

        case GeneratorFixKind::ScaleTargetsToMax: {
            if (!std::isfinite(fix.suggested_value) || fix.suggested_value <= 0.0 || fix.suggested_value >= 1.0) {
                return false;
            }
            const gamedata::RateUnit defaultUnit = req.display_rate_unit.value_or(pkg.units.default_rate);
            for (auto& t : req.targets) {
                double rate = t.canonical_rate_per_s;
                if (rate <= 0.0 && !t.rate_expr.empty()) {
                    if (auto parsed = evaluateRateExprToCanonical(pkg, t.resource_id, t.rate_expr, t.rate_unit)) {
                        rate = *parsed;
                    }
                }
                if (rate > 0.0) {
                    const double scaled = rate * fix.suggested_value;
                    t.canonical_rate_per_s = scaled;
                    const gamedata::RateUnit u = (t.rate_expr.empty()) ? defaultUnit : t.rate_unit;
                    t.rate_unit = u;
                    t.rate_expr = expr::formatNumberAsFormula(
                        toResourceDisplayRate(pkg, t.resource_id, scaled, u));
                }
            }
            return !req.targets.empty();
        }

        case GeneratorFixKind::AllowByproductExcess:
            req.byproduct_policy = GeneratorByproductPolicy::AllowWithPenalty;
            req.forbid_excess_resources.clear();
            return true;

        case GeneratorFixKind::EnableDisposalSinks:
            req.allow_disposal_sinks = true;
            return true;

        case GeneratorFixKind::ClearPickerFilters:
            req.picker_filters.clear();
            return true;
    }
    return false;
}

Vec2 computeFreePlacementAnchor(
    const FactoryGraph& targetGraph,
    uint64_t targetSubgraphId,
    const Rect& previewBounds,
    NodeDensity density,
    float gapX) {
    (void)previewBounds;
    const SubgraphCanvasView view = buildSubgraphCanvasView(targetGraph, nullptr, targetSubgraphId);
    const auto& pkg = targetGraph.getGameData();

    bool hasAny = false;
    Rect occupied{};

    auto includeRect = [&](const Vec2& pos, const Vec2& sz) {
        if (!pos.isFinite() || !sz.isFinite()) return;
        const Rect r{pos, Vec2{pos.x + std::max(0.0f, sz.x), pos.y + std::max(0.0f, sz.y)}};
        if (!hasAny) {
            occupied = r;
            hasAny = true;
        } else {
            occupied.min.x = std::min(occupied.min.x, r.min.x);
            occupied.min.y = std::min(occupied.min.y, r.min.y);
            occupied.max.x = std::max(occupied.max.x, r.max.x);
            occupied.max.y = std::max(occupied.max.y, r.max.y);
        }
    };

    for (uint64_t nid : view.direct_node_ids) {
        const Node* n = targetGraph.getNode(nid);
        if (!n) continue;
        const Vec2 sz = computeNodeLayout(*n, pkg, density, targetGraph.getNodeEval(nid)).size;
        includeRect(n->position, sz);
    }
    for (const auto& card : view.subgraph_cards) {
        const Subgraph* sg = targetGraph.getSubgraph(card.subgraph_id);
        if (!sg) continue;
        const Vec2 sz = computeSubgraphCardLayout(card, density).size;
        includeRect(sg->position, sz);
    }
    for (const auto& portal : view.portals) {
        const Vec2 sz = computePortalCardLayout(portal, density).size;
        includeRect(portal.position, sz);
    }

    if (!hasAny) {
        return Vec2{0.0f, 0.0f};
    }
    return Vec2{occupied.max.x + gapX, occupied.min.y};
}